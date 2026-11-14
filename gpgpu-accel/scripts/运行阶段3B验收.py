#!/usr/bin/env python3
"""按阶段启动 guest，记录原始串口日志，严格检查用例、内核告警与退出码。"""
import argparse
import codecs
from collections import Counter
import os
import pathlib
import re
import selectors
import subprocess
import sys
import time


# 4A4 每次完整运行只有一组缺页测试、一组主动 COPY 测试和四次算子回归。
SMOKE_SUCCESS = "阶段 3E accel smoke 通过：乱序 wait、vector-add 97、ReLU 67、8x8 GEMM"
PHASE4A4_MARKERS = (
    "4A4_ABI=1.2 PASS", "4A4_MSIX=4 PASS", "4A4_TOTAL=21 PASS",
    "阶段4A-4缺页验收通过", "4A3_TOTAL=11 PASS",
    "4A3_LIFETIME_reset=PASS", "4A3_LIFETIME_unbind=PASS",
    "阶段 4A4 guest 自动验收通过", "GPGPU_4A4_RESULT=0",
)


class GuestOutput:
    """串口一次 read 不一定包含完整 UTF-8 字符，必须跨块保留解码状态。"""

    def __init__(self, phase="3b", diagnostic=False):
        self.phase = phase
        self.diagnostic = diagnostic
        self.race_cases = Counter()
        self.race_markers = Counter()
        self.decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self.tail = ""
        self.success = False
        self.result_zero = False
        self.failed = False
        self.userptr_cases = set()
        self.userptr_total = False
        self.userptr_lifetimes = set()
        self.fault_cases = Counter()
        self.active_cases = Counter()
        self.phase4a4_markers = Counter()
        self.smoke_count = 0
        self.line_tail = ""
        self.discard_line = False

    def feed(self, chunk):
        # 先扫描完整新块再截断历史，避免大块串口数据把块首告警或结果裁掉。
        decoded = self.decoder.decode(chunk)
        text = self.tail + decoded
        if self.phase == "4a3":
            self.userptr_cases.update(re.findall(r"4A3 ([0-9]{2}) PASS ", text))
            self.userptr_total |= "4A3_TOTAL=11 PASS" in text
            self.userptr_lifetimes.update(re.findall(r"4A3_LIFETIME_(reset|unbind)=PASS", text))
        if self.phase in ("4a4", "4a5"):
            self.feed_phase4a4(decoded)
        if self.phase != "4a4":
            self.success |= f"阶段 {self.phase.upper()} guest 自动验收通过" in text
        # 回显的 shell 命令含 $rc，不能误当成真正执行结果。
        result = f"GPGPU_{self.phase.upper()}_RESULT="
        self.result_zero |= self.has_line(text, result + "0")
        # 任意明确的非零 guest 结果永久置失败，后续零结果不能覆盖它。
        self.failed |= any(int(value) != 0 for value in
                           re.findall(r"(?:^|\n)" + re.escape(result) + r"(-?[0-9]+)\r?\n", text))
        self.failed |= any(mark in text for mark in
                           ("Kernel panic", "BUG:", "WARNING:", "KASAN:",
                            "possible circular locking", "inconsistent lock state",
                            "held lock freed", "DEBUG_LOCKS_WARN_ON"))
        self.tail = text[-131072:]

    def feed_phase4a4(self, decoded):
        """完整行只消费一次；重扫历史 tail 会虚增 smoke 和用例次数。"""
        lines = (self.line_tail + decoded).split("\n")
        self.line_tail = lines.pop()
        if self.discard_line:
            # 超长未结束行只扫描内核告警，不允许截断后的后缀伪装成成功行。
            if lines:
                lines.pop(0)
                self.discard_line = False
            else:
                self.line_tail = ""
        if len(self.line_tail) > 131072:
            self.line_tail = ""
            self.discard_line = True
        for raw in lines:
            line = raw.removesuffix("\r")
            fault = re.fullmatch(r"4A4 ([0-9]{2}) PASS .+", line)
            active = re.fullmatch(r"4A3 ([0-9]{2}) PASS .+", line)
            if fault:
                self.fault_cases[fault[1]] += 1
            if active:
                self.active_cases[active[1]] += 1
            if line in PHASE4A4_MARKERS:
                self.phase4a4_markers[line] += 1
            if line == SMOKE_SUCCESS:
                self.smoke_count += 1
            if self.phase == "4a5":
                race = re.fullmatch(r"4A5 ([0-9]{2}) PASS .+", line)
                if race: self.race_cases[race[1]] += 1
                if line.startswith("4A5_CONFIG=") or line in (
                        "4A5_TOTAL=20 PASS", "阶段4A-5并发撤销验收通过"):
                    self.race_markers[line] += 1
                nested = re.fullmatch(r"GPGPU_4A4_RESULT=(-?[0-9]+)", line)
                if nested and int(nested[1]) != 0: self.failed = True
        if self.phase == "4a4":
            self.success = self.phase4a4_markers["阶段 4A4 guest 自动验收通过"] > 0

    @staticmethod
    def has_line(text, marker):
        """接受串口 CRLF 和原始 LF，始终要求行结束后才记录成功。"""
        return re.search(r"(?:^|\n)" + re.escape(marker) + r"\r?\n", text) is not None

    def passed(self, code):
        complete = True
        if self.phase == "4a3":
            complete = (self.userptr_cases == {f"{n:02d}" for n in range(1, 12)} and
                        self.userptr_total and self.userptr_lifetimes == {"reset", "unbind"})
        if self.phase in ("4a4", "4a5"):
            complete = (self.fault_cases == Counter({f"{n:02d}": 1 for n in range(1, 22)}) and
                        self.active_cases == Counter({f"{n:02d}": 1 for n in range(1, 12)}) and
                        self.smoke_count == 4 and
                        all(self.phase4a4_markers[mark] == 1 for mark in PHASE4A4_MARKERS))
        if self.phase == "4a5":
            # 20项竞争、完整旧门禁、真实内核模式均必须齐全，不能只看总成功。
            expected_config = "4A5_CONFIG=" + ("KASAN_LOCKDEP" if self.diagnostic else "normal") + " PASS"
            complete &= (self.race_cases == Counter({f"{n:02d}": 1 for n in range(1, 21)}) and
                         self.race_markers == Counter({expected_config: 1,
                             "4A5_TOTAL=20 PASS": 1, "阶段4A-5并发撤销验收通过": 1}))
        return complete and self.success and self.result_zero and not self.failed and code == 0

    def phase4a4_errors(self):
        """失败时报告缺项、重复项和 smoke 实际次数，便于按串口日志定位。"""
        errors = []
        for name, counts, total in (("缺页", self.fault_cases, 21),
                                    ("主动 COPY", self.active_cases, 11)):
            expected = {f"{n:02d}" for n in range(1, total + 1)}
            missing = sorted(expected - counts.keys())
            extra = [f"{key}({value}次)" for key, value in sorted(counts.items())
                     if key not in expected or value != 1]
            if missing:
                errors.append(f"{name}缺少用例: {','.join(missing)}")
            if extra:
                errors.append(f"{name}编号或次数异常: {','.join(extra)}")
        if self.smoke_count != 4:
            errors.append(f"smoke 成功次数应为 4，实际为 {self.smoke_count}")
        for mark in PHASE4A4_MARKERS:
            count = self.phase4a4_markers[mark]
            if count != 1:
                errors.append(f"标记应出现 1 次，实际 {count} 次: {mark}")
        return errors


def qemu_command(args):
    """集中选择设备属性；4A4 独立开启 replay，旧阶段保持原有设备数量和属性。"""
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
    if args.phase in ("4a4", "4a5"):
        command = [arg + ",experimental-replay=on" if arg.startswith("gpgpu,addr=")
                   else arg for arg in command]
    if args.phase in ("2", "3p", "4a3", "4a4", "4a5"):
        # 单设备阶段保持固定 BDF，不让额外设备改变计数或缺页测试基线。
        command = command[:-4]
    return command


def main():
    accel = pathlib.Path(__file__).resolve().parents[1]
    workspace = accel.parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", choices=("2", "3b", "3c", "3e", "3f", "3p", "4a3", "4a4", "4a5"), default="3b")
    parser.add_argument("--gpuvm", action="store_true",
                        help="显式启用研究线 GPUVM；4A4 同时启用 ABI 1.2 replay")
    parser.add_argument("--diagnostic", action="store_true", help="4A5要求真实KASAN/lockdep内核标记")
    parser.add_argument("--qemu", type=pathlib.Path,
                        default=workspace / "qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64")
    parser.add_argument("--kernel", type=pathlib.Path, default=None)
    parser.add_argument("--image", type=pathlib.Path,
                        default=None)
    parser.add_argument("--log", type=pathlib.Path,
                        default=None)
    parser.add_argument("--timeout", type=int, default=240)
    args = parser.parse_args()
    if args.phase in ("3e", "3f", "3p", "4a3", "4a4", "4a5") and not args.gpuvm:
        parser.error("3E 正式 GPUVA 必须显式 --gpuvm，不自动降级到 legacy")
    # 直接使用共享入口的 4A4 调用也默认复用已有 HMM 内核。
    kernel_build = "build-gpgpu-4a3" if args.phase in ("4a4", "4a5") else "build"
    args.kernel = args.kernel or workspace / f"linux-7.2/{kernel_build}/arch/x86/boot/bzImage"
    args.image = args.image or accel / f"build/rootfs-stage{args.phase}.ext2"
    args.log = args.log or accel / f"build/stage{args.phase}-guest.log"
    for path in (args.qemu, args.kernel, args.image):
        if not path.is_file():
            parser.error(f"缺少文件: {path}")
    args.log.parent.mkdir(parents=True, exist_ok=True)
    command = qemu_command(args)
    # snapshot 只写临时覆盖层；不能通过关闭镜像锁绕过并发写入保护。
    process = subprocess.Popen(command, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT, bufsize=0,
                               # 此 QEMU 对字面 /tmp 强制改用 /var/tmp；尾斜线保留同一目录，
                               # 让 snapshot 仍写入 /tmp，不绕过镜像锁或关闭 snapshot。
                               env={**os.environ, "TMPDIR": "/tmp/"} if args.phase in ("4a4", "4a5") else None)
    output = GuestOutput(args.phase, args.diagnostic)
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
    if not passed and args.phase in ("4a4", "4a5"):
        if args.phase == "4a5":
            print(f"4A5竞争用例={dict(output.race_cases)}, 内核/总标记={dict(output.race_markers)}", file=sys.stderr)
        for reason in output.phase4a4_errors():
            print(f"4A4 验收失败: {reason}", file=sys.stderr)
        if output.failed:
            print("4A4 验收失败: 检测到内核告警或非零 guest 结果", file=sys.stderr)
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
