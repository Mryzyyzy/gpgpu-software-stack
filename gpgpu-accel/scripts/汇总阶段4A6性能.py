#!/usr/bin/env python3
"""从真实guest串口提取完整COW×窗口×模式×三轮×cold/warm矩阵，失败不生成成功报告。"""
import argparse
import json
import math
from pathlib import Path
import statistics

# 固定键避免缺计数、重复样本或半截日志被当成性能结果；后续扩展必须显式改契约。
FIELDS = set("pattern pages window round warm init_ns wall_ns cpu_ns faults hmm pt_allocs copied_bytes tlb_hits pte_reads peak_pins migration_bytes".split())
PAGES = (1, 16, 256, 3, 26, 256)


def parse(text):
    rows, active, began, ended = {}, None, set(), set()
    for raw in text.splitlines():
        line = raw.rstrip("\r")
        if line.startswith("4A6_COW_BEGIN="):
            cow = int(line.split("=", 1)[1])
            if active is not None or cow not in (0, 1) or cow in began:
                raise ValueError("COW组开始标记无效/重复")
            active = cow
            began.add(cow)
        elif line.startswith("4A6_COW_END="):
            cow = int(line.split("=", 1)[1])
            if cow != active or cow in ended:
                raise ValueError("COW组结束标记不匹配")
            ended.add(cow)
            active = None
        elif line.startswith("4A6_PERF "):
            if active is None:
                raise ValueError("性能样本不在COW组内")
            pairs = [item.split("=", 1) for item in line.split()[1:]]
            row = {key: int(value) for key, value in pairs}
            if len(pairs) != len(FIELDS) or set(row) != FIELDS or any(v < 0 for v in row.values()):
                raise ValueError("样本字段缺失/重复/负数")
            p, w, r, warm = (row[k] for k in ("pattern", "window", "round", "warm"))
            key = active, p, w, r, warm
            if p not in range(6) or w not in (1, 4, 16) or r not in range(3) or warm not in (0, 1):
                raise ValueError("样本维度越界")
            if key in rows or row["pages"] != PAGES[p] or row["migration_bytes"]:
                raise ValueError("重复样本/触页数量错误/4A出现迁移字节")
            if not 0 < row["faults"] <= row["pages"] or row["hmm"] < row["faults"]:
                raise ValueError("缺页/HMM计数不成立")
            if w == 1 and row["faults"] != row["pages"]:
                raise ValueError("单页模式未证明同租期第二遍零新增fault")
            row["cow"] = active
            row["pt_alloc_bytes"] = row["pt_allocs"] * 8192
            rows[key] = row
    expected = {(c, p, w, r, warm) for c in (0, 1) for p in range(6)
                for w in (1, 4, 16) for r in range(3) for warm in (0, 1)}
    if active is not None or began != {0, 1} or ended != {0, 1} or set(rows) != expected:
        raise ValueError(f"性能矩阵不完整: {len(rows)}/216")
    return list(rows.values())


def summarize(rows):
    groups = []
    for cow in (0, 1):
        for pattern in range(6):
            for window in (1, 4, 16):
                for warm in (0, 1):
                    group = [x for x in rows if (x["cow"], x["pattern"], x["window"], x["warm"]) == (cow, pattern, window, warm)]
                    result = dict(cow=cow, pattern=pattern, window=window, warm=warm)
                    for metric in ("wall_ns", "cpu_ns", "faults", "hmm", "pt_alloc_bytes", "copied_bytes", "pte_reads"):
                        values = sorted(x[metric] for x in group)
                        result[metric] = {"median": statistics.median(values), "p95": values[math.ceil(.95*len(values))-1]}
                    groups.append(result)
    return groups


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    rows = parse(args.log.read_text())
    result = {"sample_count": len(rows), "rounds": 3, "rows": rows, "groups": summarize(rows),
              "limits": ["QEMU软件模型，不是物理GPU带宽", "cpu_ns是guest测试进程CPU时间，不包含独立fault worker全部开销", "peak_pins为设备自probe以来峰值，不是各样本差分峰值", "16MiB超过1MiB配额明确拒绝", "同租期warm通过两遍非幂等RMW和fault计数验证；跨job重新HMM/pin"]}
    args.output.write_text(json.dumps(result, ensure_ascii=False, indent=2)+"\n")
    print(f"4A6性能完整性通过：{len(rows)}样本，三轮median/p95，输出{args.output}")


if __name__ == "__main__":
    main()
