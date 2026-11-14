#!/usr/bin/env python3
"""宿主端纯逻辑测试：不需要 QEMU，避免日志解析错误掩盖 guest 的真正结果。"""
import json
import os
import pathlib
import runpy
import subprocess
import sys
import tempfile
from types import SimpleNamespace
import unittest

RUNNER = pathlib.Path(__file__).resolve().parents[1] / "scripts/运行阶段3B验收.py"
RUNNER_MODULE = runpy.run_path(str(RUNNER))
GuestOutput = RUNNER_MODULE["GuestOutput"]
qemu_command = RUNNER_MODULE["qemu_command"]
SMOKE_SUCCESS = "阶段 3E accel smoke 通过：乱序 wait、vector-add 97、ReLU 67、8x8 GEMM"


def phase4a4_output():
    """缺页新门禁与 4A3 兼容门禁均齐全，guest 最后返回零。"""
    return ("4A4_ABI=1.2 PASS\r\n4A4_MSIX=4 PASS\r\n" +
            "".join(f"4A4 {n:02d} PASS 用例\r\n" for n in range(1, 22)) +
            "4A4_TOTAL=21 PASS\r\n阶段4A-4缺页验收通过\r\n" +
            "".join(f"4A3 {n:02d} PASS 用例\r\n" for n in range(1, 12)) +
            "4A3_TOTAL=11 PASS\r\n4A3_LIFETIME_reset=PASS\r\n"
            "4A3_LIFETIME_unbind=PASS\r\n" + (SMOKE_SUCCESS + "\r\n") * 4 +
            "阶段 4A4 guest 自动验收通过\r\n"
            "GPGPU_4A4_RESULT=0\r\n")


class GuestOutputTest(unittest.TestCase):
    def success_output(self):
        output = GuestOutput()
        # 故意每次只给一个字节，覆盖中文 UTF-8 与结果标记跨 read 的情况。
        for byte in "\r\n阶段 3B guest 自动验收通过\r\nGPGPU_3B_RESULT=0\r\n".encode():
            output.feed(bytes([byte]))
        return output

    def test_split_utf8(self):
        self.assertTrue(self.success_output().passed(0))

    def test_phase3c_marker(self):
        output = GuestOutput("3c")
        output.feed("\r\n阶段 3C guest 自动验收通过\r\nGPGPU_3C_RESULT=0\r\n".encode())
        self.assertTrue(output.passed(0))

    def test_phase4a3_requires_every_case_and_lifetime(self):
        # 拒绝只打印总成功、遗漏某组、总数错误或QEMU异常退出的半集成结果。
        cases = "".join(f"4A3 {n:02d} PASS case\r\n" for n in range(1, 12))
        summary = ("4A3_TOTAL=11 PASS\r\n4A3_LIFETIME_reset=PASS\r\n"
                   "4A3_LIFETIME_unbind=PASS\r\n阶段 4A3 guest 自动验收通过\r\n"
                   "GPGPU_4A3_RESULT=0\r\n")
        for text, expected in ((cases+summary, True), (summary, False),
                               (cases.replace("4A3 07", "4A3 06")+summary, False),
                               (cases+summary.replace("TOTAL=11", "TOTAL=10"), False),
                               (cases+summary.replace("LIFETIME_unbind=PASS", "skip"), False)):
            output = GuestOutput("4a3")
            output.feed(text.encode())
            self.assertEqual(output.passed(0), expected)
            self.assertFalse(output.passed(1))

    def test_phase4a3_split_result_and_bug(self):
        cases = "".join(f"4A3 {n:02d} PASS 用例\r\n" for n in range(1, 12))
        complete = (cases + "4A3_TOTAL=11 PASS\r\n4A3_LIFETIME_reset=PASS\r\n"
                    "4A3_LIFETIME_unbind=PASS\r\n阶段 4A3 guest 自动验收通过\r\n"
                    "GPGPU_4A3_RESULT=0\r\n")
        output = GuestOutput("4a3")
        # 每字节输入，记录行、中文UTF8及RESULT标志均跨read边界。
        for byte in complete.encode():
            output.feed(bytes([byte]))
        self.assertTrue(output.passed(0))
        self.assertFalse(output.passed(1))
        bad_result = GuestOutput("4a3")
        bad_result.feed(complete.replace("RESULT=0", "RESULT=1").encode())
        self.assertFalse(bad_result.passed(0))
        output.feed(b"BUG: simulated failure\r\n")
        output.feed(b"x" * 140000)
        self.assertFalse(output.passed(0))

    def test_wrong_phase_is_not_success(self):
        output = GuestOutput("3c")
        output.feed("\r\n阶段 3B guest 自动验收通过\r\nGPGPU_3B_RESULT=0\r\n".encode())
        self.assertFalse(output.passed(0))

    def test_echo_is_not_result(self):
        output = GuestOutput()
        output.feed(b"# echo GPGPU_3B_RESULT=$rc\r\n")
        self.assertFalse(output.passed(0))

    def test_qemu_failure_is_not_gpu_success(self):
        self.assertFalse(self.success_output().passed(-6))

    def test_warning_survives_tail_truncation(self):
        output = self.success_output()
        output.feed(b"WARNING: test\n")
        output.feed(b"x" * 140000)
        self.assertFalse(output.passed(0))

    def test_sanitizer_lockdep_and_new_phases(self):
        for phase in ("2", "3f", "3p"):
            output = GuestOutput(phase)
            output.feed(f"\r\n阶段 {phase.upper()} guest 自动验收通过\r\nGPGPU_{phase.upper()}_RESULT=0\r\n".encode())
            self.assertTrue(output.passed(0))
        for marker in ("KASAN:", "possible circular locking", "inconsistent lock state"):
            output = self.success_output()
            output.feed(marker.encode())
            self.assertFalse(output.passed(0))

    def test_phase4a4_requires_fault_abi_msix_and_compatibility(self):
        complete = phase4a4_output()
        output = GuestOutput("4a4")
        output.feed(complete.encode())
        self.assertTrue(output.passed(0))
        # 分别遗漏每道门禁，不得依靠 guest 总成功或旧阶段结果蒙混过关。
        for missing in ("4A4_ABI=1.2 PASS", "4A4_MSIX=4 PASS", "阶段4A-4缺页验收通过",
                        "4A4 09 PASS 用例", "4A4_TOTAL=21 PASS",
                        "4A3 07 PASS 用例", "4A3_TOTAL=11 PASS", "4A3_LIFETIME_reset=PASS",
                        "4A3_LIFETIME_unbind=PASS", "阶段 4A4 guest 自动验收通过",
                        "GPGPU_4A4_RESULT=0"):
            with self.subTest(missing=missing):
                output = GuestOutput("4a4")
                output.feed(complete.replace(missing + "\r\n", "").encode())
                self.assertFalse(output.passed(0))

    def test_phase4a4_split_utf8_and_wrong_phase(self):
        output = GuestOutput("4a4")
        for byte in phase4a4_output().encode():
            output.feed(bytes([byte]))
        self.assertTrue(output.passed(0))
        for code in (1, 7, -6, -15):
            self.assertFalse(output.passed(code))
        wrong = GuestOutput("4a3")
        wrong.feed(phase4a4_output().encode())
        self.assertFalse(wrong.passed(0))

    def test_phase4a4_every_case_occurs_exactly_once(self):
        # 逐个遗漏或重复编号；集合相同也不能放过重复执行或日志拼接。
        complete = phase4a4_output()
        for prefix, total in (("4A4", 21), ("4A3", 11)):
            for number in range(1, total + 1):
                line = f"{prefix} {number:02d} PASS 用例\r\n"
                for payload in (complete.replace(line, ""), complete + line):
                    with self.subTest(prefix=prefix, number=number, duplicated=payload.endswith(line)):
                        output = GuestOutput("4a4")
                        output.feed(payload.encode())
                        self.assertFalse(output.passed(0))
                        self.assertTrue(output.phase4a4_errors())
        for extra in ("4A4 00 PASS 意外编号\r\n", "4A4 22 PASS 意外编号\r\n",
                      "4A3 12 PASS 意外编号\r\n"):
            output = GuestOutput("4a4")
            output.feed((complete + extra).encode())
            self.assertFalse(output.passed(0))

    def test_phase4a4_smoke_must_succeed_exactly_four_times(self):
        without_smoke = phase4a4_output().replace(SMOKE_SUCCESS + "\r\n", "")
        for count in (0, 1, 2, 3, 4, 5):
            with self.subTest(count=count):
                output = GuestOutput("4a4")
                payload = without_smoke + (SMOKE_SUCCESS + "\r\n") * count
                # 跨行、跨 UTF-8 字节输入，不能把反复扫描的历史行计为新一次。
                for byte in payload.encode():
                    output.feed(bytes([byte]))
                self.assertEqual(output.smoke_count, count)
                self.assertEqual(output.passed(0), count == 4)
                if count != 4:
                    self.assertIn(f"smoke 成功次数应为 4，实际为 {count}", output.phase4a4_errors())
        for fake in ("# echo '" + SMOKE_SUCCESS + "'\r\n", SMOKE_SUCCESS + " FAIL\r\n"):
            output = GuestOutput("4a4")
            output.feed((without_smoke + fake * 4).encode())
            self.assertFalse(output.passed(0))

    def test_phase4a4_summary_and_case_lines_are_strict(self):
        complete = phase4a4_output()
        for marker in RUNNER_MODULE["PHASE4A4_MARKERS"]:
            output = GuestOutput("4a4")
            output.feed((complete + marker + "\r\n").encode())
            self.assertFalse(output.passed(0))
        for marker in ("4A4 09 PASS 用例", "4A3 07 PASS 用例", "4A4_TOTAL=21 PASS",
                       "4A3_TOTAL=11 PASS", "4A3_LIFETIME_unbind=PASS"):
            for replacement in ("# echo '" + marker + "'", marker + " FAIL" if "TOTAL" in marker else
                                "echo " + marker):
                output = GuestOutput("4a4")
                output.feed(complete.replace(marker, replacement).encode())
                self.assertFalse(output.passed(0))

    def test_phase4a4_history_truncation_does_not_change_counts(self):
        output = GuestOutput("4a4")
        output.feed(phase4a4_output().encode())
        # 后续无关输出不能重计历史标记，也不能清空已经收到的计数。
        for _ in range(12):
            output.feed(b"unrelated output\r\n" * 1000)
        self.assertTrue(output.passed(0))
        self.assertEqual(output.smoke_count, 4)

    def test_phase4a4_oversized_incomplete_line_cannot_forge_smoke(self):
        output = GuestOutput("4a4")
        output.feed(phase4a4_output().replace(SMOKE_SUCCESS + "\r\n", "", 1).encode())
        output.feed(b"x" * 140000)
        output.feed((SMOKE_SUCCESS + "\r\n").encode())
        self.assertEqual(output.smoke_count, 3)
        self.assertFalse(output.passed(0))

    def test_phase4a4_rejects_echo_and_marker_suffix(self):
        # 完整行匹配也能拒绝尾随 FAIL、命令回显和未收齐换行的伪成功。
        for replacement in ("# echo '阶段4A-4缺页验收通过'\r\n",
                            "阶段4A-4缺页验收通过 FAIL\r\n",
                            "阶段4A-4缺页验收通过"):
            output = GuestOutput("4a4")
            output.feed(phase4a4_output().replace("阶段4A-4缺页验收通过\r\n", "").encode())
            output.feed(replacement.encode())
            self.assertFalse(output.passed(0))
        output = GuestOutput("4a4")
        output.feed(phase4a4_output().replace("\r\n", "\n").encode())
        self.assertTrue(output.passed(0))

    def test_phase4a4_all_kernel_failures_are_sticky(self):
        for marker in ("Kernel panic", "BUG:", "WARNING:", "KASAN:",
                       "possible circular locking", "inconsistent lock state",
                       "held lock freed", "DEBUG_LOCKS_WARN_ON"):
            with self.subTest(marker=marker):
                output = GuestOutput("4a4")
                # 整个大块超过历史保留量，块首告警不能在裁剪时丢失。
                output.feed((marker + "\r\n" + "x" * 140000 + "\r\n").encode())
                output.feed(phase4a4_output().encode())
                self.assertFalse(output.passed(0))

    def test_nonzero_result_cannot_be_overwritten(self):
        for phase in ("3b", "4a3", "4a4"):
            for result in (1, 7, 127):
                output = GuestOutput(phase)
                output.feed(f"GPGPU_{phase.upper()}_RESULT={result}\r\n".encode())
                output.feed(phase4a4_output().encode() if phase == "4a4" else
                            f"阶段 {phase.upper()} guest 自动验收通过\r\n"
                            f"GPGPU_{phase.upper()}_RESULT=0\r\n".encode())
                self.assertTrue(output.failed)
                self.assertFalse(output.passed(0))


class QemuCommandTest(unittest.TestCase):
    def command(self, phase, gpuvm):
        return qemu_command(SimpleNamespace(phase=phase, gpuvm=gpuvm, qemu="qemu",
                                            kernel="bzImage", image=f"rootfs-stage{phase}.ext2"))

    def test_phase4a4_single_replay_device_and_snapshot(self):
        command = self.command("4a4", True)
        self.assertEqual([arg for arg in command if arg.startswith("gpgpu,")],
                         ["gpgpu,addr=04.0,experimental-gpuvm=on,experimental-replay=on"])
        self.assertIn("q35,hpet=off", command)
        self.assertIn("-snapshot", command)
        self.assertIn("file=rootfs-stage4a4.ext2,format=raw,if=none,id=rootfs", command)

    def test_existing_phases_keep_device_counts_and_attributes(self):
        for phase in ("2", "3b", "3c", "3e", "3f", "3p", "4a3"):
            for gpuvm in (False, True):
                with self.subTest(phase=phase, gpuvm=gpuvm):
                    devices = [arg for arg in self.command(phase, gpuvm) if arg.startswith("gpgpu,")]
                    addresses = ("04.0",) if phase in ("2", "3p", "4a3") else ("04.0", "05.0", "06.0")
                    self.assertEqual(devices, [f"gpgpu,addr={address}" +
                                              (",experimental-gpuvm=on" if gpuvm else "")
                                              for address in addresses])


class RunnerIntegrationTest(unittest.TestCase):
    """假 QEMU 只模拟串口握手，验证真实 runner 的命令、原始日志与退出判断。"""

    def run_guest(self, payload, qemu_code=0):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            fake = root / "qemu"
            fake.write_text(f"#!{sys.executable}\n" + '''import json, os, pathlib, sys
pathlib.Path(os.environ["GPGPU_TEST_CAPTURE"]).write_text(json.dumps({
    "args": sys.argv[1:], "tmpdir": os.environ.get("TMPDIR")}))
print("buildroot login:", flush=True)
assert sys.stdin.readline() == "root\\n"
print("# ", flush=True)
request = sys.stdin.readline()
assert "sh /usr/bin/gpgpu-stage4a4-guest; rc=$?; " in request
assert "echo GPGPU_4A4_RESULT=$rc; poweroff -f" in request
sys.stdout.buffer.write(os.environ["GPGPU_TEST_PAYLOAD"].encode())
sys.stdout.buffer.flush()
sys.exit(int(os.environ["GPGPU_TEST_EXIT"]))
''')
            fake.chmod(0o755)
            kernel = root / "bzImage"
            image = root / "rootfs-stage4a4.ext2"
            kernel.touch()
            image.touch()
            log = root / "guest.log"
            capture = root / "capture.json"
            result = subprocess.run(
                [sys.executable, "-B", str(RUNNER), "--phase", "4a4", "--gpuvm",
                 "--qemu", str(fake), "--kernel", str(kernel), "--image", str(image),
                 "--log", str(log), "--timeout", "10"],
                env={**os.environ, "TMPDIR": "/tmp/invalid-stage4a4-tmpdir",
                     "GPGPU_TEST_CAPTURE": str(capture), "GPGPU_TEST_PAYLOAD": payload,
                     "GPGPU_TEST_EXIT": str(qemu_code)},
                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=20)
            return result, log.read_bytes(), json.loads(capture.read_text())

    def test_phase4a4_serial_login_and_raw_log(self):
        result, raw, capture = self.run_guest(phase4a4_output())
        self.assertEqual(result.returncode, 0, result.stdout.decode())
        self.assertIn(phase4a4_output().encode(), raw)
        self.assertEqual(capture["tmpdir"], "/tmp/")
        self.assertIn("gpgpu,addr=04.0,experimental-gpuvm=on,experimental-replay=on", capture["args"])
        self.assertIn("-snapshot", capture["args"])
        self.assertIn("q35,hpet=off", capture["args"])

    def test_phase4a4_failures_propagate_through_cli(self):
        for payload, code in ((phase4a4_output(), 7),
                              (phase4a4_output().replace("RESULT=0", "RESULT=7"), 0),
                              (phase4a4_output() + "WARNING: 模拟内核告警\r\n", 0)):
            with self.subTest(qemu_code=code, payload_end=payload[-60:]):
                result, raw, _ = self.run_guest(payload, code)
                self.assertEqual(result.returncode, 1, result.stdout.decode())
                self.assertIn(payload.encode(), raw)

    def test_phase4a4_requires_gpuvm_before_launch(self):
        result = subprocess.run([sys.executable, "-B", str(RUNNER), "--phase", "4a4"],
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=10)
        self.assertEqual(result.returncode, 2)
        self.assertIn(b"--gpuvm", result.stdout)



class Phase4A5Test(unittest.TestCase):
    def log(self, diagnostic=False):
        mode = "KASAN_LOCKDEP" if diagnostic else "normal"
        return (f"4A5_CONFIG={mode} PASS\n" +
                "".join(f"4A5 {n:02d} PASS 竞争用例\n" for n in range(1, 21)) +
                "4A5_TOTAL=20 PASS\n阶段4A-5并发撤销验收通过\n" +
                phase4a4_output() + "阶段 4A5 guest 自动验收通过\nGPGPU_4A5_RESULT=0\n")

    def test_complete_normal_and_diagnostic_split_utf8(self):
        # 新阶段复用旧门禁，逐字节输入也必须既不漏题也不重复计数。
        for diagnostic in (False, True):
            output = GuestOutput("4a5", diagnostic)
            for byte in self.log(diagnostic).encode():
                output.feed(bytes([byte]))
            self.assertTrue(output.passed(0))
            self.assertFalse(output.passed(1))

    def test_missing_duplicate_wrong_config_are_rejected(self):
        for text, diagnostic in ((self.log().replace("4A5 08 PASS 竞争用例\n", ""), False),
                (self.log().replace("4A5 09", "4A5 08"), False),
                (self.log(), True),
                (self.log().replace("4A4 07 PASS 用例\r\n", ""), False)):
            output = GuestOutput("4a5", diagnostic)
            output.feed(text.encode())
            self.assertFalse(output.passed(0))

    def test_nested_error_or_kernel_bug_cannot_be_overwritten(self):
        for prefix in ("GPGPU_4A4_RESULT=1\n", "BUG: KASAN: use-after-free\n"):
            output = GuestOutput("4a5")
            output.feed(prefix.encode())
            output.feed(self.log().encode())
            self.assertFalse(output.passed(0))


class Phase4A6Test(unittest.TestCase):
    def log(self, diagnostic=False):
        base = Phase4A5Test().log(diagnostic)
        managed = "".join(f"4A6 {n:02d} PASS 算子\n" for n in (1,2,3,5))
        life = "".join(f"4A6_LIFE {n:02d} PASS 生命周期\n" for n in range(1,18)) + "4A6_LIFE_TOTAL=17 PASS\n"
        if diagnostic:
            performance = "4A6_PERF_MODE=diagnostic-skip\n"
        else:
            perf_fixture = runpy.run_path(str(pathlib.Path(__file__).with_name("test_4a6_perf.py")))["fixture"]
            performance = perf_fixture() + "\n4A6_PERF_MODE=normal\n" + ("4A6 04 PASS 性能\n4A6_RUNTIME=PASS\n" * 2)
        return (base + managed + life + "4A6_RUNTIME=PASS\n" + performance +
                "阶段 4A6 guest 自动验收通过\nGPGPU_4A6_RESULT=0\n")

    def test_complete_and_split(self):
        for debug in (False, True):
            result = GuestOutput("4a6", debug)
            raw = self.log(debug).encode()
            # 性能串口很长，73字节切块同时覆盖UTF-8/字段跨read，避免O(N²)逐字节重扫。
            for offset in range(0, len(raw), 73): result.feed(raw[offset:offset+73])
            self.assertTrue(result.passed(0))

    def test_missing_duplicate_and_wrong_kernel(self):
        text = self.log(True)
        for bad, debug in ((text.replace("4A6_LIFE 17 PASS 生命周期\n", ""), True),
                           (text.replace("4A6 05", "4A6 03"), True), (text, False)):
            result = GuestOutput("4a6", debug); result.feed(bad.encode())
            self.assertFalse(result.passed(0))

    def test_nested_error(self):
        result = GuestOutput("4a6", True)
        result.feed(("GPGPU_4A5_RESULT=1\n" + self.log(True)).encode())
        self.assertFalse(result.passed(0))


class Phase4B0Test(unittest.TestCase):
    def log(self, debug=False):
        base = Phase4A6Test().log(debug)
        cases = "".join(f"4B0 {i:02d} PASS PRIVATE\n" for i in range(1,15))
        hmm = "".join(f"ok {i} hmm.hmm_device_private.{name}\n" for i,name in enumerate(("migrate","migrate_fault","migrate_release"),1))
        return (cases + "4B0_TOTAL=14 PASS\n4B0_PGMAP_UNLOAD=PASS\n" + hmm +
                "4B0_HMM_SELFTEST=3 PASS\n" + base +
                "阶段 4B0 guest 自动验收通过\nGPGPU_4B0_RESULT=0\n")

    def test_complete_split(self):
        for debug in (False, True):
            out = RUNNER_MODULE["PrivateOutput"](debug)
            raw = self.log(debug).encode()
            for start in range(0,len(raw),97): out.feed(raw[start:start+97])
            self.assertTrue(out.passed(0))

    def test_missing_duplicate_and_selftest_skip(self):
        good = self.log(True)
        for bad in (good.replace("4B0 14 PASS PRIVATE\n", ""),
                    good.replace("4B0 14", "4B0 12"),
                    good.replace("ok 2 hmm.hmm_device_private.migrate_fault", "ok 2 # SKIP private unavailable"),
                    good.replace("hmm.hmm_device_private.migrate_fault", "hmmXhmm_device_privateXmigrate_fault"),
                    good.replace("4A6_LIFE 17 PASS 生命周期\n", ""),
                    "GPGPU_4B0_RESULT=1\n" + good):
            out = RUNNER_MODULE["PrivateOutput"](True); out.feed(bad.encode())
            self.assertFalse(out.passed(0))

    def test_explicit_maintenance_device(self):
        args = SimpleNamespace(qemu="qemu",kernel="bzImage",image="rootfs.ext2",gpuvm=True,phase="4b0")
        devices = [item for item in qemu_command(args) if item.startswith("gpgpu,addr=")]
        self.assertEqual(len(devices),1)
        self.assertIn("experimental-maintenance=on",devices[0])


class Phase4B12Test(unittest.TestCase):
    def log(self, debug=False):
        cases = "".join(f"4B12 {i:02d} PASS 批量迁移\n" for i in range(1,27))
        return (cases + "4B12_TOTAL=26 PASS\n" + Phase4B0Test().log(debug) +
                "阶段 4B12 guest 自动验收通过\nGPGPU_4B12_RESULT=0\n")

    def test_complete_and_utf8_split(self):
        for debug in (False, True):
            out = RUNNER_MODULE["MigrationOutput"](debug)
            raw = self.log(debug).encode()
            for start in range(0,len(raw),71): out.feed(raw[start:start+71])
            self.assertTrue(out.passed(0))
            self.assertFalse(out.passed(1))

    def test_missing_duplicate_and_nested_failure(self):
        good = self.log(True)
        for bad in (good.replace("4B12 26 PASS 批量迁移\n", ""),
                    good.replace("4B12 26", "4B12 23"),
                    good.replace("4B0 14 PASS PRIVATE\n", ""),
                    good.replace("4A6_LIFE 17 PASS 生命周期\n", ""),
                    "GPGPU_4B12_RESULT=1\n"+good,
                    "GPGPU_4B0_RESULT=1\n"+good):
            out = RUNNER_MODULE["MigrationOutput"](True); out.feed(bad.encode())
            self.assertFalse(out.passed(0))

    def test_single_maintenance_device(self):
        args=SimpleNamespace(qemu="qemu",kernel="bzImage",image="rootfs.ext2",gpuvm=True,phase="4b12")
        devices=[v for v in qemu_command(args) if v.startswith("gpgpu,addr=")]
        self.assertEqual(len(devices),1)
        self.assertIn("experimental-maintenance=on",devices[0])


class Phase4B34Test(unittest.TestCase):
    def log(self, debug=False):
        cases="".join(f"4B34 {i:02d} PASS 压力\n" for i in range(1,19))
        return (cases+"4B34_TOTAL=18 PASS\n"+"4B34_RELOAD_CHECK=PASS\n"*3+
                "4B34_RELOAD=3 PASS\n"+Phase4B12Test().log(debug)+
                "阶段 4B34 guest 自动验收通过\nGPGPU_4B34_RESULT=0\n")

    def test_complete_utf8_and_nonzero_exit(self):
        for debug in (False,True):
            out=RUNNER_MODULE["PolicyOutput"](debug); raw=self.log(debug).encode()
            for i in range(0,len(raw),83):out.feed(raw[i:i+83])
            self.assertTrue(out.passed(0)); self.assertFalse(out.passed(1))

    def test_missing_duplicate_reload_and_nested_failure(self):
        good=self.log(True)
        for bad in (good.replace("4B34 18 PASS 压力\n",""),good.replace("4B34 18","4B34 17"),
                    good.replace("4B34_RELOAD_CHECK=PASS\n","",1),
                    good.replace("4B12 26 PASS 批量迁移\n",""),
                    "GPGPU_4B34_RESULT=1\n"+good,"GPGPU_4B12_RESULT=1\n"+good):
            out=RUNNER_MODULE["PolicyOutput"](True);out.feed(bad.encode());self.assertFalse(out.passed(0))

    def test_explicit_tracking_single_device(self):
        args=SimpleNamespace(qemu="qemu",kernel="bzImage",image="rootfs.ext2",gpuvm=True,phase="4b34")
        devices=[v for v in qemu_command(args) if v.startswith("gpgpu,addr=")]
        self.assertEqual(len(devices),1)
        self.assertIn("experimental-access=on",devices[0])
        self.assertIn("experimental-maintenance=on",devices[0])


if __name__ == "__main__":
    unittest.main()
