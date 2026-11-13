#!/usr/bin/env python3
"""宿主端纯逻辑测试：不需要 QEMU，避免日志解析错误掩盖 guest 的真正结果。"""
import pathlib
import runpy
import unittest

GuestOutput = runpy.run_path(str(pathlib.Path(__file__).resolve().parents[1] /
                                "scripts/运行阶段3B验收.py"))["GuestOutput"]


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


if __name__ == "__main__":
    unittest.main()
