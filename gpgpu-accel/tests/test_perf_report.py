#!/usr/bin/env python3
"""汇总器本身也必须拒绝缺样本，不能把半份性能日志当成通过。"""
import pathlib
import runpy
import unittest

report = runpy.run_path(str(pathlib.Path(__file__).resolve().parents[1] /
                           "scripts/汇总阶段3F性能.py"))


class ReportTest(unittest.TestCase):
    def test_empty_rejected(self):
        with self.assertRaises(ValueError):
            report["validate"]([], [])

    def test_bad_checksum_rejected(self):
        with self.assertRaises(ValueError):
            report["parse"]("BENCH_REPEAT 1\nBENCH,direct,1,1,4096,0,100,50,0,0,2,2,2,0,0,2,2,4,0,42\n")

    def test_valid_line_and_truncated_matrix(self):
        rows, ops = report["parse"]("BENCH_REPEAT 1\nBENCH,direct,1,1,4096,0,100,50,0,368640,2,2,2,0,0,2,2,4,0,42\n")
        self.assertEqual(rows[0]["checksum"], 368640)
        with self.assertRaises(ValueError):
            report["validate"](rows, ops)


if __name__ == "__main__":
    unittest.main()
