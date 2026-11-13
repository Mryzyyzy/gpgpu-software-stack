#!/usr/bin/env python3
"""启动三设备 guest，记录原始串口日志，同时检查 guest 结果和 QEMU 退出码。"""
import argparse
import codecs
import pathlib
import re
import selectors
import subprocess
import sys
import time


class GuestOutput:
    """串口一次 read 不一定包含完整 UTF-8 字符，必须跨块保留解码状态。"""

    def __init__(self, phase="3b"):
        self.phase = phase
        self.decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self.tail = ""
        self.success = False
        self.result_zero = False
        self.failed = False
        self.userptr_cases = set()
        self.userptr_total = False
        self.userptr_lifetimes = set()

    def feed(self, chunk):
        self.tail = (self.tail + self.decoder.decode(chunk))[-131072:]
        if self.phase == "4a3":
            self.userptr_cases.update(re.findall(r"4A3 ([0-9]{2}) PASS ", self.tail))
            self.userptr_total |= "4A3_TOTAL=11 PASS" in self.tail
            self.userptr_lifetimes.update(re.findall(r"4A3_LIFETIME_(reset|unbind)=PASS", self.tail))
        self.success |= f"阶段 {self.phase.upper()} guest 自动验收通过" in self.tail
        # 回显的 shell 命令含 $rc，不能误当成真正执行结果。
        self.result_zero |= f"\nGPGPU_{self.phase.upper()}_RESULT=0\r\n" in self.tail
        self.failed |= any(mark in self.tail for mark in
                           ("Kernel panic", "BUG:", "WARNING:", "KASAN:",
                            "possible circular locking", "inconsistent lock state",
                            "held lock freed", "DEBUG_LOCKS_WARN_ON"))

    def passed(self, code):
        complete = True
        if self.phase == "4a3":
            complete = (self.userptr_cases == {f"{n:02d}" for n in range(1, 12)} and
                        self.userptr_total and self.userptr_lifetimes == {"reset", "unbind"})
        return complete and self.success and self.result_zero and not self.failed and code == 0


def main():
    accel = pathlib.Path(__file__).resolve().parents[1]
    workspace = accel.parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", choices=("2", "3b", "3c", "3e", "3f", "3p", "4a3"), default="3b")
    parser.add_argument("--gpuvm", action="store_true",
                        help="显式启用研究线设备 ABI 1.1，验证新旧 descriptor 共存")
    parser.add_argument("--qemu", type=pathlib.Path,
                        default=workspace / "qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64")
    parser.add_argument("--kernel", type=pathlib.Path,
                        default=workspace / "linux-7.2/build/arch/x86/boot/bzImage")
    parser.add_argument("--image", type=pathlib.Path,
                        default=None)
    parser.add_argument("--log", type=pathlib.Path,
                        default=None)
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    if args.phase in ("3e", "3f", "3p", "4a3") and not args.gpuvm:
        parser.error("3E 正式 GPUVA 必须显式 --gpuvm，不自动降级到 legacy")
    args.image = args.image or accel / f"build/rootfs-stage{args.phase}.ext2"
    args.log = args.log or accel / f"build/stage{args.phase}-guest.log"
    for path in (args.qemu, args.kernel, args.image):
        if not path.is_file():
            parser.error(f"缺少文件: {path}")
    args.log.parent.mkdir(parents=True, exist_ok=True)
    command = [str(args.qemu), "-M", "q35,hpet=off", "-m", "2G", "-smp", "2",
               "-nographic", "-monitor", "none", "-serial", "stdio", "-no-reboot",
               "-snapshot", "-kernel", str(args.kernel), "-append",
               "console=ttyS0 root=/dev/vda rw nokaslr",
               "-drive", f"file={args.image},format=raw,if=none,id=rootfs",
               "-device", "virtio-blk-pci,drive=rootfs",
               "-device", "gpgpu,addr=04.0", "-device", "gpgpu,addr=05.0",
               "-device", "gpgpu,addr=06.0"]
    if args.gpuvm:
        command = [arg + ",experimental-gpuvm=on" if arg.startswith("gpgpu,addr=")
                   else arg for arg in command]
    if args.phase in ("2", "3p", "4a3"):
        # 旧cdev回归使用独立单设备，避免额外设备改变其计数基线。
        command = command[:-4]
    # snapshot 只写临时覆盖层；不能通过关闭镜像锁绕过并发写入保护。
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0)
    output = GuestOutput(args.phase)
    login_sent = test_sent = False
    deadline = time.monotonic() + args.timeout
    try:
        with selectors.DefaultSelector() as selector, args.log.open("wb") as log:
            selector.register(process.stdout, selectors.EVENT_READ)
            while selector.get_map():
                if time.monotonic() >= deadline:
                    raise TimeoutError("guest 验收超过有界等待时间")
                for key, _ in selector.select(timeout=1):
                    chunk = key.fileobj.read(16384)
                    if not chunk:
                        selector.unregister(key.fileobj)
                        continue
                    log.write(chunk)
                    log.flush()
                    sys.stdout.buffer.write(chunk)
                    sys.stdout.buffer.flush()
                    output.feed(chunk)
                    if not login_sent and "buildroot login:" in output.tail:
                        process.stdin.write(b"root\n")
                        login_sent = True
                    elif login_sent and not test_sent and "# " in output.tail:
                        # 不用 set -e 提前离开 shell：即使验收失败也必须返回明确状态并关机。
                        guest = ("GPGPU_NO_POWEROFF=1 sh /gpgpu-stage2-accept.sh" if args.phase == "2"
                                 else f"sh /usr/bin/gpgpu-stage{args.phase}-guest")
                        process.stdin.write((
                            f"{guest}; rc=$?; "
                            f"echo GPGPU_{args.phase.upper()}_RESULT=$rc; poweroff -f\n"
                        ).encode())
                        test_sent = True
            code = process.wait(timeout=max(1, deadline - time.monotonic()))
    except (TimeoutError, subprocess.TimeoutExpired) as exc:
        print(f"\n{exc}，日志: {args.log}", file=sys.stderr)
        return 1
    finally:
        # 只终止本脚本启动的 QEMU，不对用户的其他虚拟机发送信号。
        if process.poll() is None:
            process.terminate()
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                process.kill()
                process.wait()
        process.stdin.close()
        process.stdout.close()
    passed = output.passed(code)
    print(f"\nguest={'通过' if passed else '失败'}，QEMU退出码={code}，原始日志={args.log}")
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
