#!/usr/bin/env python3
"""按阶段启动 guest，记录原始串口日志，严格检查用例、内核告警与退出码。"""
import argparse
import codecs
from collections import Counter
import os
import pathlib
import re
import runpy
import selectors
import subprocess
import sys
import time


PERF_PARSE = runpy.run_path(str(pathlib.Path(__file__).with_name("汇总阶段4A6性能.py")))["parse"]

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
        self.managed_life = Counter()
        self.managed_cases = Counter()
        self.managed_markers = Counter()
        self.perf_rows = 0
        self.perf_lines = []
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
        if self.phase in ("4a4", "4a5", "4a6", "4b0"):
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
            if self.phase == "4a6":
                case = re.fullmatch(r"4A6 ([0-9]{2}) PASS .+", line)
                if case: self.managed_cases[case[1]] += 1
                life = re.fullmatch(r"4A6_LIFE ([0-9]{2}) PASS .+", line)
                if life: self.managed_life[life[1]] += 1
                if line == "4A6_LIFE_TOTAL=17 PASS": self.managed_life["total"] += 1
                if line.startswith(("4A6_COW_BEGIN=", "4A6_COW_END=", "4A6_PERF ")):
                    # 保存有界性能行供完整矩阵校验；不能只数216行而接受重复样本。
                    if len(self.perf_lines) < 222: self.perf_lines.append(line)
                    else: self.failed = True
                if line.startswith("4A6_PERF "): self.perf_rows += 1
                if line.startswith(("4A6_PERF_MODE=", "4A6_COW_BEGIN=", "4A6_COW_END=")) or line == "4A6_RUNTIME=PASS":
                    self.managed_markers[line] += 1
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
            if self.phase in ("4a5", "4a6"):
                race = re.fullmatch(r"4A5 ([0-9]{2}) PASS .+", line)
                if race: self.race_cases[race[1]] += 1
                if line.startswith("4A5_CONFIG=") or line in (
                        "4A5_TOTAL=20 PASS", "阶段4A-5并发撤销验收通过"):
                    self.race_markers[line] += 1
                nested = re.fullmatch(r"GPGPU_4A(?:4|5)_RESULT=(-?[0-9]+)", line)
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
        if self.phase in ("4a4", "4a5", "4a6", "4b0"):
            complete = (self.fault_cases == Counter({f"{n:02d}": 1 for n in range(1, 22)}) and
                        self.active_cases == Counter({f"{n:02d}": 1 for n in range(1, 12)}) and
                        self.smoke_count == 4 and
                        all(self.phase4a4_markers[mark] == 1 for mark in PHASE4A4_MARKERS))
        if self.phase in ("4a5", "4a6"):
            # 20项竞争、完整旧门禁、真实内核模式均必须齐全，不能只看总成功。
            expected_config = "4A5_CONFIG=" + ("KASAN_LOCKDEP" if self.diagnostic else "normal") + " PASS"
            complete &= (self.race_cases == Counter({f"{n:02d}": 1 for n in range(1, 21)}) and
                         self.race_markers == Counter({expected_config: 1,
                             "4A5_TOTAL=20 PASS": 1, "阶段4A-5并发撤销验收通过": 1}))
        if self.phase == "4a6":
            cases = {"01": 1, "02": 1, "03": 1, "05": 1}
            marks = {"4A6_RUNTIME=PASS": 1, "4A6_PERF_MODE=diagnostic-skip": 1}
            if not self.diagnostic:
                cases["04"] = 2
                marks = {"4A6_RUNTIME=PASS": 3, "4A6_PERF_MODE=normal": 1,
                         "4A6_COW_BEGIN=0": 1, "4A6_COW_END=0": 1,
                         "4A6_COW_BEGIN=1": 1, "4A6_COW_END=1": 1}
            complete &= (self.managed_life == Counter({**{f"{n:02d}": 1 for n in range(1,18)}, "total": 1}) and
                         self.managed_cases == Counter(cases) and
                         self.managed_markers == Counter(marks) and
                         self.perf_rows == (0 if self.diagnostic else 216))
            if not self.diagnostic:
                try:
                    PERF_PARSE("\n".join(self.perf_lines))
                except (ValueError, KeyError, IndexError):
                    complete = False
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


class PrivateOutput(GuestOutput):
    """新单页门禁必须先完成，再检查完整4A；单个总PASS不能掩盖缺题/skip。"""
    def __init__(self, diagnostic=False):
        super().__init__("4a6", diagnostic)
        self.private_cases = Counter()
        self.private_marks = Counter()
        self.hmm_cases = Counter()
        self.private_tail = ""
        self.private_success = False
        self.private_result = False

    def feed(self, chunk):
        # 基类自己维护UTF-8状态；新增解析器使用独立增量解码以处理中文分块。
        super().feed(chunk)
        if not hasattr(self, "private_decoder"):
            self.private_decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        lines = (self.private_tail + self.private_decoder.decode(chunk)).split("\n")
        self.private_tail = lines.pop()
        if len(self.private_tail) > 131072:
            self.failed = True
            self.private_tail = ""
        for raw in lines:
            line = raw.rstrip("\r")
            case = re.fullmatch(r"4B0 ([0-9]{2}) PASS .+", line)
            if case: self.private_cases[case[1]] += 1
            hmm = re.fullmatch(r"ok [0-9]+ hmm\.hmm_device_private\.(migrate|migrate_fault|migrate_release)", line)
            if hmm: self.hmm_cases[hmm[1]] += 1
            if line in ("4B0_TOTAL=14 PASS", "4B0_PGMAP_UNLOAD=PASS", "4B0_HMM_SELFTEST=3 PASS"):
                self.private_marks[line] += 1
            if line == "阶段 4B0 guest 自动验收通过": self.private_success = True
            result = re.fullmatch(r"GPGPU_4B0_RESULT=(-?[0-9]+)", line)
            if result:
                self.private_result |= int(result[1]) == 0
                self.failed |= int(result[1]) != 0
            if re.match(r"(?:not ok|Bail out!|ok .+# SKIP)", line): self.failed = True

    def passed(self, code):
        return (super().passed(code) and self.private_success and self.private_result and
                self.hmm_cases == Counter({"migrate": 1, "migrate_fault": 1, "migrate_release": 1}) and
                self.private_cases == Counter({f"{i:02d}": 1 for i in range(1,15)}) and
                self.private_marks == Counter({"4B0_TOTAL=14 PASS": 1,
                    "4B0_PGMAP_UNLOAD=PASS": 1, "4B0_HMM_SELFTEST=3 PASS": 1}))


class MigrationOutput(PrivateOutput):
    """批量26题与旧4B0/4A必须同时完整；UTF-8分块、重复/漏题均严格检查。"""
    def __init__(self, diagnostic=False):
        super().__init__(diagnostic)
        self.batch_cases = Counter()
        self.batch_totals = 0
        self.batch_success = False
        self.batch_result = False
        self.batch_tail = ""
        self.batch_decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")

    def feed(self, chunk):
        super().feed(chunk)
        lines = (self.batch_tail + self.batch_decoder.decode(chunk)).split("\n")
        self.batch_tail = lines.pop()
        if len(self.batch_tail) > 131072:
            self.failed = True
            self.batch_tail = ""
        for raw in lines:
            line = raw.rstrip("\r")
            match = re.fullmatch(r"4B12 ([0-9]{2}) PASS .+", line)
            if match: self.batch_cases[match[1]] += 1
            if line == "4B12_TOTAL=26 PASS": self.batch_totals += 1
            if line == "阶段 4B12 guest 自动验收通过": self.batch_success = True
            match = re.fullmatch(r"GPGPU_4B12_RESULT=(-?[0-9]+)", line)
            if match:
                self.batch_result |= int(match[1]) == 0
                self.failed |= int(match[1]) != 0

    def passed(self, code):
        return (super().passed(code) and self.batch_success and self.batch_result and
                self.batch_totals == 1 and
                self.batch_cases == Counter({f"{i:02d}": 1 for i in range(1,27)}))


class PolicyOutput(MigrationOutput):
    """18项压力+三次真实重载，必须叠加完整26/14/HMM/4A旧门禁。"""
    def __init__(self, diagnostic=False):
        super().__init__(diagnostic)
        self.policy_cases = Counter()
        self.policy_marks = Counter()
        self.policy_tail = ""
        self.policy_decoder = codecs.getincrementaldecoder("utf-8")(errors="replace")
        self.policy_success = self.policy_result = False

    def feed(self, chunk):
        super().feed(chunk)
        lines = (self.policy_tail + self.policy_decoder.decode(chunk)).split("\n")
        self.policy_tail = lines.pop()
        if len(self.policy_tail) > 131072: self.failed = True; self.policy_tail = ""
        for raw in lines:
            line = raw.rstrip("\r")
            case = re.fullmatch(r"4B34 ([0-9]{2}) PASS .+", line)
            if case: self.policy_cases[case[1]] += 1
            if line in ("4B34_TOTAL=18 PASS", "4B34_RELOAD=3 PASS", "4B34_RELOAD_CHECK=PASS"):
                self.policy_marks[line] += 1
            if line == "阶段 4B34 guest 自动验收通过": self.policy_success = True
            result = re.fullmatch(r"GPGPU_4B34_RESULT=(-?[0-9]+)", line)
            if result:
                self.policy_result |= int(result[1]) == 0
                self.failed |= int(result[1]) != 0

    def passed(self, code):
        return (super().passed(code) and self.policy_success and self.policy_result and
            self.policy_cases == Counter({f"{i:02d}": 1 for i in range(1,19)}) and
            self.policy_marks == Counter({"4B34_TOTAL=18 PASS": 1,
                "4B34_RELOAD=3 PASS": 1, "4B34_RELOAD_CHECK=PASS": 3}))


class ApplicationsOutput(PolicyOutput):
    """新应用标记必须与全部旧门禁同时出现；不能只凭关机/退出0判通过。"""
    def __init__(self, diagnostic=False):
        super().__init__(diagnostic)
        self.app_bytes = bytearray()
    def feed(self, chunk):
        super().feed(chunk)
        self.app_bytes.extend(chunk)
        if len(self.app_bytes)>8*1024*1024: self.failed=True
    def passed(self, code):
        data = bytes(self.app_bytes)
        text=data.decode("utf-8",errors="replace").replace("\r","")
        if re.search(r"(?:^|\n)GPGPU_4B56_RESULT=(?!0(?:\n|$))-?[0-9]+",text): return False
        cases=Counter(re.findall(r"^4B56_LIFE ([0-9]{2}) PASS .+$",text,re.M))
        if cases!=Counter({f"{i:02d}":1 for i in range(1,8)}): return False
        if self.diagnostic:
            performance=text.splitlines().count("4B56_PERF_MODE=diagnostic-skip")==1 and "4B56_PERF " not in text
        else:
            import runpy
            try:
                parser=runpy.run_path(str(pathlib.Path(__file__).with_name("汇总阶段4B56性能.py")))
                parser["parse"](text); parser["parse_extra"](text)
                performance=True
            except ValueError: performance=False
        return (super().passed(code) and performance and
                text.splitlines().count("4B56_LIFE_TOTAL=7 PASS")==1 and
                text.splitlines().count("4B56_OPERATORS mode=1 PASS")==1 and
                text.splitlines().count("4B56_OPERATORS mode=2 PASS")==1 and
                text.splitlines().count("GPGPU_4B56_RESULT=0")==1 and
                "阶段 4B56 guest 自动验收通过" in text)

class ReviewOutput(ApplicationsOutput):
    """复审要求新增真实MM竞争/接口题与受控A/B，旧Apps门禁仍须全部通过。"""
    def passed(self,code):
        text=bytes(self.app_bytes).decode('utf-8',errors='replace').replace('\r','')
        if re.search(r'(?:^|\n)GPGPU_4REVIEW_RESULT=(?!0(?:\n|$))-?[0-9]+',text): return False
        if text.splitlines().count('GPGPU_4REVIEW_RESULT=0')!=1: return False
        import runpy
        try:
            runpy.run_path(str(pathlib.Path(__file__).with_name('汇总阶段4AB复审.py')))['parse'](text,self.diagnostic)
        except ValueError: return False
        return super().passed(code)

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
    if args.phase in ("4a4", "4a5", "4a6", "4b0", "4b12", "4b34", "4b56", "4review"):
        command = [arg + ",experimental-replay=on" if arg.startswith("gpgpu,addr=")
                   else arg for arg in command]
    if args.phase in ("4b34", "4b56", "4review"):
        command = [arg + ",experimental-access=on" if arg.startswith("gpgpu,addr=") else arg for arg in command]
    if args.phase in ("4b0", "4b12", "4b34", "4b56", "4review"):
        command = [arg + ",experimental-maintenance=on" if arg.startswith("gpgpu,addr=") else arg for arg in command]
    if args.phase in ("2", "3p", "4a3", "4a4", "4a5", "4a6", "4b0", "4b12", "4b34", "4b56", "4review"):
        # 单设备阶段保持固定 BDF，不让额外设备改变计数或缺页测试基线。
        command = command[:-4]
    return command


def main():
    accel = pathlib.Path(__file__).resolve().parents[1]
    workspace = accel.parent.parent
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--phase", choices=("2", "3b", "3c", "3e", "3f", "3p", "4a3", "4a4", "4a5", "4a6", "4b0", "4b12", "4b34", "4b56", "4review"), default="3b")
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
    if args.phase in ("3e", "3f", "3p", "4a3", "4a4", "4a5", "4a6", "4b0", "4b12", "4b34", "4b56", "4review") and not args.gpuvm:
        parser.error("3E 正式 GPUVA 必须显式 --gpuvm，不自动降级到 legacy")
    # 直接使用共享入口的 4A4 调用也默认复用已有 HMM 内核。
    kernel_build = "build-gpgpu-4a3" if args.phase in ("4a4", "4a5", "4a6", "4b0") else "build"
    if args.phase in ("4b0", "4b12", "4b34", "4b56", "4review"):
        kernel_build = "build-gpgpu-4b0" + ("-debug" if args.diagnostic else "")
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
                               env={**os.environ, "TMPDIR": "/tmp/"})
    output = (ReviewOutput(args.diagnostic) if args.phase == "4review" else
              ApplicationsOutput(args.diagnostic) if args.phase == "4b56" else
              PolicyOutput(args.diagnostic) if args.phase == "4b34" else
              MigrationOutput(args.diagnostic) if args.phase == "4b12" else
              PrivateOutput(args.diagnostic) if args.phase == "4b0" else GuestOutput(args.phase, args.diagnostic))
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
                                 else f"sh /usr/bin/gpgpu-stage{'4b56' if args.phase == '4review' else args.phase}-guest")
                        process.stdin.write((
                            f"{guest}; rc=$?; " +
                            (f"echo GPGPU_4B56_RESULT=$rc; " if args.phase == "4review" else "") +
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
    if not passed and args.phase in ("4a4", "4a5", "4a6", "4b0"):
        if args.phase == "4a6":
            print(f"4A6用例={dict(output.managed_cases)}, 生命周期={dict(output.managed_life)}, 标记={dict(output.managed_markers)}, 性能样本={output.perf_rows}", file=sys.stderr)
        if args.phase in ("4a5", "4a6"):
            print(f"4A5竞争用例={dict(output.race_cases)}, 内核/总标记={dict(output.race_markers)}", file=sys.stderr)
        for reason in output.phase4a4_errors():
            print(f"4A4 验收失败: {reason}", file=sys.stderr)
        if output.failed:
            print("4A4 验收失败: 检测到内核告警或非零 guest 结果", file=sys.stderr)
    return 0 if passed else 1


if __name__ == "__main__":
    sys.exit(main())
