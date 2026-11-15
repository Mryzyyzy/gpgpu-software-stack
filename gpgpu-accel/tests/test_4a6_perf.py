#!/usr/bin/env python3
"""防止重复/半份性能证据被计数器误判为完整A/B。仅验证解析器，不冒充GPU功能测试。"""
import pathlib
import runpy
import unittest
P = runpy.run_path(str(pathlib.Path(__file__).resolve().parents[1] / "scripts/汇总阶段4A6性能.py"))


def fixture():
    lines = []
    for cow in (0, 1):
        lines.append(f"4A6_COW_BEGIN={cow}")
        for pattern, pages in enumerate(P["PAGES"]):
            for window in (1, 4, 16):
                for trial in range(3):
                    for warm in (0, 1):
                        row = dict.fromkeys(sorted(P["FIELDS"]), 0)
                        row.update(pattern=pattern, pages=pages, window=window, round=trial,
                                   warm=warm, faults=pages, hmm=pages, wall_ns=100, cpu_ns=20)
                        lines.append("4A6_PERF " + " ".join(f"{k}={v}" for k,v in row.items()))
        lines.append(f"4A6_COW_END={cow}")
    return "\n".join(lines)


class PerfTest(unittest.TestCase):
    def test_complete(self):
        rows = P["parse"](fixture())
        self.assertEqual(len(rows), 216)
        self.assertEqual(len(P["summarize"](rows)), 72)

    def test_missing_or_duplicate(self):
        text = fixture().splitlines()
        for bad in (text[:2] + text[3:], text[:2] + [text[1]] + text[3:]):
            with self.assertRaises(ValueError): P["parse"]("\n".join(bad))

    def test_bad_metric_or_group(self):
        for bad in (fixture().replace("migration_bytes=0", "migration_bytes=1", 1),
                    fixture().replace("cpu_ns=20", "cpu_ns=-1", 1),
                    fixture().replace("4A6_COW_END=0", "4A6_COW_END=1", 1)):
            with self.assertRaises(ValueError): P["parse"](bad)


if __name__ == "__main__": unittest.main()
