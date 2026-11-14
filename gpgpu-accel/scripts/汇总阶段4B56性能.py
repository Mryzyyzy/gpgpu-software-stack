#!/usr/bin/env python3
"""严格验证972条普通内核稀疏页样本，保留原始数据并输出中位数/p95；不填补缺失。"""
import argparse
import itertools
import json
import math
from pathlib import Path
import statistics
FIELDS = set("pages random mode window round step init_ns wall_ns cpu_ns prefetch_ns verify_ns h2d d2h verify_d2h resident faults hmm pte_reads tlb_hits private_ptes pt_allocs pins maps refs".split())
DIMENSIONS = ((1,16,32,64,128,256), (0,1), (0,1,2), (1,4,16), (0,1,2), (0,1,2))
KEYS = ("pages","random","mode","window","round","step")

def parse(text):
    """只接受逐字段整数、唯一全维度样本；资源非零/内核告警/非零退出永久失败。"""
    rows = {}
    if any(x in text for x in ("BUG:", "WARNING:", "KASAN:", "Kernel panic", "possible circular locking")):
        raise ValueError("性能日志含内核告警")
    for line in text.splitlines():
        if not line.startswith("4B56_PERF "): continue
        pairs = [x.split("=",1) for x in line.split()[1:]]
        row = {k:int(v) for k,v in pairs}
        if len(pairs)!=len(FIELDS) or set(row)!=FIELDS or any(v<0 for v in row.values()):
            raise ValueError("字段缺失/重复/负数")
        key=tuple(row[k] for k in KEYS)
        if key in rows: raise ValueError("重复样本")
        if any(row[k] for k in ("pins","maps","refs")) or row["resident"]>64:
            raise ValueError("资源未归零/超配额")
        if not row["wall_ns"] or not row["faults"] or row["hmm"]<row["faults"]:
            raise ValueError("缺失实际GPU缺页或计时")
        if row["h2d"]%4096 or row["d2h"]%4096 or row["verify_d2h"]%4096:
            raise ValueError("DMA字节不是整页")
        if row["mode"]==0 and (row["h2d"] or row["private_ptes"]):
            raise ValueError("SYSTEM基线出现迁入/PRIVATE PTE")
        rows[key]=row
    if set(rows)!=set(itertools.product(*DIMENSIONS)):
        raise ValueError(f"矩阵不完整: {len(rows)}/972")
    lines=text.splitlines()
    if lines.count("4B56_PERF_TOTAL=972 PASS")!=1 or lines.count("4B56_PERF_MODE=normal")!=1:
        raise ValueError("缺少唯一性能完成标记")
    return list(rows.values())

def summarize(rows):
    groups=[]
    for dim in itertools.product(*DIMENSIONS[:4],DIMENSIONS[5]):
        keys=("pages","random","mode","window","step")
        group=[r for r in rows if tuple(r[k] for k in keys)==dim]
        result=dict(zip(keys,dim))
        for metric in sorted(FIELDS-set(KEYS)):
            values=sorted(r[metric] for r in group)
            result[metric]={"median":statistics.median(values),"p95":values[math.ceil(.95*len(values))-1]}
        result["sparse_payload_bytes"]=result["pages"]*4*4
        groups.append(result)
    return groups

EXTRA_FIELDS=set("kind pages iterations mode window cooldown round init_ns wall_ns cpu_ns verify_ns h2d d2h verify_d2h faults hmm private_ptes pins maps refs".split())
EXTRA_KEYS=("kind","pages","iterations","mode","window","cooldown","round")
def parse_extra(text):
    expected=set()
    for kind in range(3):
        items=((1,2),(16,2),(256,2)) if kind==0 else ((3,2),(26,2),(256,2)) if kind==1 else ((1,10),(1,100))
        for (pages,iterations),mode,window,cooldown,round_ in itertools.product(items,range(3),(1,4,16),(0,100) if kind==2 else (100,),range(3)):
            expected.add((kind,pages,iterations,mode,window,cooldown,round_))
    rows={}
    for line in text.splitlines():
        if not line.startswith("4B56_EXTRA "): continue
        pairs=[x.split("=",1) for x in line.split()[1:]]; row={k:int(v) for k,v in pairs}
        if len(pairs)!=len(EXTRA_FIELDS) or set(row)!=EXTRA_FIELDS or any(v<0 for v in row.values()):
            raise ValueError("附加样本字段无效")
        key=tuple(row[k] for k in EXTRA_KEYS)
        if key in rows: raise ValueError("附加样本重复")
        if any(row[k] for k in ("pins","maps","refs")) or not row["faults"] or row["hmm"]<row["faults"]:
            raise ValueError("附加样本资源/真实访存不成立")
        if row["mode"]==0 and (row["h2d"] or row["private_ptes"]): raise ValueError("附加SYSTEM基线迁移")
        rows[key]=row
    if set(rows)!=expected or text.splitlines().count("4B56_EXTRA_TOTAL=270 PASS")!=1:
        raise ValueError(f"附加矩阵不完整: {len(rows)}/270")
    return list(rows.values())

def summarize_extra(rows):
    groups=[]
    for key in sorted({tuple(r[k] for k in EXTRA_KEYS[:-1]) for r in rows}):
        group=[r for r in rows if tuple(r[k] for k in EXTRA_KEYS[:-1])==key]
        item=dict(zip(EXTRA_KEYS[:-1],key))
        for metric in sorted(EXTRA_FIELDS-set(EXTRA_KEYS)):
            values=sorted(r[metric] for r in group)
            item[metric]={"median":statistics.median(values),"p95":values[math.ceil(.95*len(values))-1]}
        # 明确分子：dense两遍RMW每字节各读写两次；稀疏只算触达word，
        # ping-pong还包含CPU写，不能拿同一个分子冒充PCIe带宽。
        if item["kind"]==0:
            item["logical_working_set_bytes"]=item["pages"]*4096
            item["gpu_rmw_bytes"]=item["pages"]*4096*4
            item["logical_mib_per_s"]=item["logical_working_set_bytes"]*1e9/item["wall_ns"]["median"]/(1024*1024)
        groups.append(item)
    return groups

def main():
    p=argparse.ArgumentParser(description=__doc__); p.add_argument("log",type=Path);p.add_argument("--output",type=Path,required=True)
    a=p.parse_args(); rows=parse(a.log.read_text()); report={"sample_count":len(rows),"rounds":3,"rows":rows,"groups":summarize(rows),
        "extra_rows":parse_extra(a.log.read_text()),"extra_groups":summarize_extra(parse_extra(a.log.read_text())),
        "limits":["QEMU/TCG软件模型，非真实GPU或PCIe带宽", "每页只改一个word，其他全部word为逐字校验guard，非顺序流吞吐",
                  "GPU-warm在跨job之间不读CPU，但页表仍重新授权；不承诺零缺页", "cpu_ns只含应用线程，不含后台fault worker全部成本",
                  "cold等待120ms冷却结束，等待不计wall_ns；CPU交替保留默认100ms冷却", "wall_ns含预取和GPU等待，CPU校验/D2H另记verify_ns/verify_d2h",
                  "4KiB/64KiB/128KiB/256KiB/512KiB/1MiB；quota256KiB，0.5/1/2/4倍；16MiB明确不支持"]}
    a.output.write_text(json.dumps(report,ensure_ascii=False,indent=2)+"\n")
    print(f"4B56_PERFORMANCE={len(rows)}+270 PASS")
if __name__=="__main__": main()
