#!/usr/bin/env python3
"""严格检查样本矩阵后输出CSV和Markdown；保留串口原文，不裁剪异常慢样本。"""
import argparse
import collections
import csv
import math
import pathlib
import statistics

FIELDS = "transport reuse workers bytes sample wall_ns cpu_ns extra_cpu_bytes checksum irq doorbells vm_reuse vm_replace pt_allocs tlb_hits tlb_misses pte_reads tlb_evictions pid".split()


def parse(text):
    rows, ops = [], []
    repeat = 0
    for line in text.splitlines():
        if line.startswith("BENCH_REPEAT "):
            repeat = int(line.split()[1])
        elif line.startswith("BENCH,"):
            values = line.split(",")[1:]
            if len(values) != len(FIELDS) or not repeat:
                raise ValueError("性能样本字段损坏或缺少repeat")
            row = dict(zip(FIELDS, [values[0]] + list(map(int, values[1:]))))
            row["repeat"] = repeat
            if row["checksum"] != row["bytes"] * 0x5a or row["wall_ns"] <= 0:
                raise ValueError("checksum或计时不合法")
            rows.append(row)
        elif line.startswith("OPBENCH,"):
            name, sample, wall, cpu = line.split(",")[1:]
            ops.append((repeat, name, int(sample), int(wall), int(cpu)))
    return rows, ops


def validate(rows, ops):
    expected = set()
    for repeat in (1, 2, 3):
        for transport, reuse in (("direct", 0), ("direct", 1), ("accel", 1), ("legacy", 0)):
            for workers in ((1, 2, 4, 8) if transport == "direct" else (1,)):
                for size in ((4096, 65536, 1048576, 16777216) if workers == 1 else (65536,)):
                    expected.add((repeat, transport, reuse, workers, size))
    groups = collections.defaultdict(list)
    for row in rows:
        groups[tuple(row[k] for k in ("repeat", "transport", "reuse", "workers", "bytes"))].append(row)
    if set(groups) != expected:
        raise ValueError("性能矩阵缺组或多组，不能报告成功")
    for key, group in groups.items():
        workers = key[3]
        pids = collections.defaultdict(list)
        for row in group:
            pids[row["pid"]].append(row["sample"])
        if len(pids) != workers or any(sorted(v) != list(range(21)) for v in pids.values()):
            raise ValueError(f"{key}: worker/sample遗漏或重复")
    opgroups = collections.defaultdict(list)
    for repeat, name, sample, wall, cpu in ops:
        if wall <= 0 or cpu < 0:
            raise ValueError("算子计时非法")
        opgroups[repeat, name].append(sample)
    if set(opgroups) != {(r, op) for r in (1, 2, 3) for op in ("vector97", "relu67", "gemm8")}:
        raise ValueError("算子矩阵不完整")
    if any(sorted(v) != list(range(21)) for v in opgroups.values()):
        raise ValueError("算子样本遗漏或重复")


def percentile(values, p):
    return sorted(values)[math.ceil(len(values) * p) - 1]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=pathlib.Path)
    parser.add_argument("output", type=pathlib.Path)
    args = parser.parse_args()
    rows, ops = parse(args.log.read_text())
    validate(rows, ops)
    args.output.mkdir(parents=True, exist_ok=True)
    with (args.output / "传输原始样本.csv").open("w") as f:
        writer = csv.DictWriter(f, ["repeat"] + FIELDS)
        writer.writeheader()
        writer.writerows(rows)
    with (args.output / "算子原始样本.csv").open("w") as f:
        writer = csv.writer(f)
        writer.writerow(("repeat", "operator", "sample", "wall_ns", "cpu_ns"))
        writer.writerows(ops)
    lines = ["# 阶段3F性能原始记录摘要", "", "普通内核，TCG，2 vCPU/2 GiB；3轮，每轮预热3次、采样21次。分位数为nearest-rank，无剔除样本。", "",
        "并发项是各进程端到端时延，不是总吞吐；设备计数差包含并发窗口内其他进程，不能相加当每进程计数。", "",
        "|路径|复用|进程|字节|样本数|median ms|P95 ms|P99 ms|CPU median ms|单进程MiB/s|额外CPU copy字节/样本|", "|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|"]
    groups = collections.defaultdict(list)
    for row in rows:
        groups[row["transport"], row["reuse"], row["workers"], row["bytes"]].append(row)
    for key, group in sorted(groups.items()):
        wall = [r["wall_ns"] for r in group]
        cpu = [r["cpu_ns"] for r in group]
        med = statistics.median(wall)
        rate = f"{key[3]*2/(1<<20)/(med/1e9):.2f}" if key[2] == 1 else "不计"
        lines.append(f"|{key[0]}|{key[1]}|{key[2]}|{key[3]}|{len(group)}|{med/1e6:.3f}|{percentile(wall,.95)/1e6:.3f}|{percentile(wall,.99)/1e6:.3f}|{statistics.median(cpu)/1e6:.3f}|{rate}|{group[0]['extra_cpu_bytes']}|")
    lines += ["", "算子时间包含BO分配/上传/launch/wait/下载/CPU reference/释放，不是纯kernel时间。", "", "|算子|样本数|median ms|P95 ms|P99 ms|", "|---|---:|---:|---:|---:|"]
    for name in ("vector97", "relu67", "gemm8"):
        wall = [r[3] for r in ops if r[1] == name]
        lines.append(f"|{name}|{len(wall)}|{statistics.median(wall)/1e6:.3f}|{percentile(wall,.95)/1e6:.3f}|{percentile(wall,.99)/1e6:.3f}|")
    (args.output / "性能摘要.md").write_text("\n".join(lines) + "\n")
    print(f"矩阵校验通过：传输{len(rows)}条，算子{len(ops)}条；输出 {args.output}")


if __name__ == "__main__":
    main()
