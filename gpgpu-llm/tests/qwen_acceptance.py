#!/usr/bin/env python3
"""严格验收真实层日志：检查完整case/阶段有序集合和实际dispatch数。
只出现一个PASS不够；删case、重复case、漏中间tensor、fallback均拒绝。
"""
import re
GLOBAL=0xffffffff

def dispatches(layers,t):
    # 固定512x1024 tile，真实原尺寸；每项来自执行计划，不从PASS行猜数量。
    linear=36*t
    element=3*((t*896+4095)//4096)+2+(t*4864+4095)//4096
    return layers*(linear+element+7)+299

def validate(text,cases):
    headers=re.findall(r'^5B12_CASE file=/model/(\S+) original_layers=24 selected_layers=(\d+) H=896 F=4864 V=151936 TRUNCATED_REAL_MODEL$',text,re.M)
    assert headers==[(c['file'],str(c['layers'])) for c in cases],('case-set/order',headers)
    stages=re.findall(r'^5B12_TENSOR layer=(\d+) stage=(\d+) count=(\d+) .* PASS$',text,re.M)
    expected=[];expected_calls=[];total=0
    for c in cases:
        n=c['layers'];length=len(c['tokens']);calls=[(0,length)] if not c['incremental'] else [(0,length-1),(length-1,1)]
        cumulative=0
        for pos,t in calls:
            row={0:t*896,1:t*896,2:t*896,3:t*128,4:t*128,5:t*896,6:t*128,
                 7:14*t*(pos+t),8:14*t*(pos+t),9:t*896,10:t*896,11:t*896,12:t*896,
                 13:t*4864,14:t*4864,15:t*4864,16:t*896,17:t*896,18:t*896,19:151936}
            expected.append((str(GLOBAL),'0',str(row[0])))
            expected.extend((str(l),str(s),str(row[s])) for l in range(n) for s in range(1,18))
            expected.extend((str(GLOBAL),str(s),str(row[s])) for s in (18,19))
            cumulative+=dispatches(n,t);total+=dispatches(n,t);expected_calls.append((str(pos),str(t),str(cumulative)))
    assert stages==expected,'tensor-set/shape/order'
    actual_calls=re.findall(r'^5B12_CALL pos=(\d+) t=(\d+) dispatches=(\d+) arena=\d+ PASS$',text,re.M)
    assert actual_calls==expected_calls,('dispatch-set',actual_calls,expected_calls)
    counts=re.search(r'^5B12_COUNTS=0x([0-9A-Fa-f]+),0x([0-9A-Fa-f]+)$',text,re.M)
    assert counts and int(counts[1],16)==total and int(counts[2],16)==0,'fast/fallback'
    return total
