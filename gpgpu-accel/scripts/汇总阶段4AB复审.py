#!/usr/bin/env python3
"""核对复审新增四项行为及热页准备A/B；原4B56大矩阵由原解析器独立验证。"""
import argparse
from collections import Counter
import itertools
import json
from pathlib import Path
import re
import statistics

FIELDS=set('fast round jobs wall_ns cpu_ns attempts h2d d2h refs'.split())
def parse_trace(text):
    if text.splitlines().count('4AB_TRACE_BEGIN')!=1 or text.splitlines().count('4AB_TRACE_END')!=1:
        raise ValueError('内存trace缺失/重复')
    trace=text.split('4AB_TRACE_BEGIN\n',1)[1].split('4AB_TRACE_END',1)[0]
    counts=re.search(r'entries-in-buffer/entries-written:\s*(\d+)/(\d+)',trace)
    if not counts or counts[1]!=counts[2] or 'LOST EVENTS' in trace: raise ValueError('trace发生覆盖/丢事件')
    pattern=re.compile(r'gpgpu_accel_memory: devfn=([0-9a-f]+) phase=(\d+) ctx=(\d+) epoch=(\d+) seq=(\d+) token=(\d+) gen=(\d+) gpuva=([0-9a-f]+) status=(-?\d+)')
    events=[];states={};phases=set()
    for match in pattern.finditer(trace):
        dev,phase,ctx,epoch,seq,token,gen,va,status=match.groups()
        row=dict(dev=int(dev,16),phase=int(phase),ctx=int(ctx),epoch=int(epoch),seq=int(seq),token=int(token),gen=int(gen),va=int(va,16),status=int(status))
        events.append(row);phases.add(row['phase'])
        if row['ctx']==0: continue # 独立CPU迁移没有GPU任务，不伪造seq/token关联。
        key=row['dev'],row['ctx'],row['epoch'],row['seq']
        state=states.setdefault(key,{'installed':set(),'stopped':set(),'revoked':False})
        if row['status']!=0: continue
        if row['phase']==2:
            if not row['token']: raise ValueError('成功装页缺token')
            state['installed'].add(row['token']);state['revoked']=False
        elif row['phase']==3: state['revoked']=True
        elif row['phase'] in (4,8) and not state['revoked']: raise ValueError('unmap/资源释放早于撤销确认')
        elif row['phase']==7: state['stopped'].add(row['token'])
        elif row['phase']==5:
            if row['token'] not in state['installed'] and not (row['token'] in state['stopped'] and state['revoked']):
                raise ValueError('恢复前既无对应装页，也无已撤销空根')
    if not (set(range(1,7))|{8})<=phases: raise ValueError('未实际观察fault/install/revoke/unmap/release/resume/migrate')
    return events

def parse(text,diagnostic=False):
    cases=Counter(re.findall(r'^4AB_REVIEW ([0-9]{2}) PASS .+$',text,re.M))
    if cases!=Counter({f'{i:02d}':1 for i in range(1,5)}): raise ValueError('复审四项缺失或重复')
    if text.splitlines().count('4AB_REVIEW_TOTAL=4 PASS')!=1: raise ValueError('缺唯一复审结束标记')
    parse_trace(text)
    rows={}
    for line in text.splitlines():
        if not line.startswith('4AB_REVIEW_PERF '): continue
        pairs=[v.split('=',1) for v in line.split()[1:]];row={k:int(v) for k,v in pairs}
        if len(pairs)!=len(FIELDS) or set(row)!=FIELDS or any(v<0 for v in row.values()): raise ValueError('复审样本字段无效')
        key=row['fast'],row['round']
        if key in rows: raise ValueError('复审样本重复')
        if row['jobs']!=16 or row['attempts']!=(0 if row['fast'] else 16) or any(row[k] for k in ('h2d','d2h','refs')):
            raise ValueError('准备次数/真实驻留/资源断言不成立')
        if not row['wall_ns']: raise ValueError('没有计时')
        rows[key]=row
    if diagnostic:
        if rows or text.splitlines().count('4AB_REVIEW_PERF_MODE=diagnostic-skip')!=1:
            raise ValueError('诊断内核混入性能或缺少明确skip')
    elif set(rows)!=set(itertools.product((0,1),range(3))) or text.splitlines().count('4AB_REVIEW_PERF_TOTAL=6 PASS')!=1:
        raise ValueError('热页A/B三轮不完整')
    return list(rows.values())

def summarize(rows):
    out=[]
    for fast in (0,1):
        group=[r for r in rows if r['fast']==fast];result={'fast':fast,'jobs_per_round':16}
        for key in ('wall_ns','cpu_ns','attempts'):
            values=sorted(r[key] for r in group)
            result[key]={'median':statistics.median(values),'p95':values[-1]}
        out.append(result)
    return out

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('log',type=Path);p.add_argument('--output',type=Path,required=True)
    a=p.parse_args(); rows=parse(a.log.read_text())
    a.output.write_text(json.dumps({'rows':rows,'groups':summarize(rows),'trace_events':parse_trace(a.log.read_text()),'limits':[
        '同一PRIVATE页、相同16次真实RMW任务、三轮；H2D/D2H都为0',
        '只减少冗余迁移准备，不跳过HMM/权限/notifier/ACK',
        '三轮p95即最大值；wall含runtime提交等待，不能冒称物理GPU性能',
        '低样本和TCG噪声可能掩盖省下的工作量，延迟负收益也保存']},ensure_ascii=False,indent=2)+'\n')
    print('4AB_REVIEW_PERFORMANCE=6 PASS')
if __name__=='__main__':main()
