#!/usr/bin/env python3
"""host只读旁路采样，补充已启动QEMU的RSS/HWM，不修改guest/设备状态。

VmHWM是内核在进程存活期间报告的历史峰值；最后一次采样后退出阶段的
增长不可见，因此不冒称wait4最终rusage。新runner使用wait4记录精确子进程峰值。
CSV保留每次样本，JSON给出范围/单位/完成原因；PID重用时立即停止。
"""
import argparse
import csv
import datetime
import json
import pathlib
import time

def start_ticks(directory):
    # comm字段可含空格，不能直接split整个stat后硬取第22项。
    return directory.joinpath('stat').read_text().rsplit(')',1)[1].split()[19]

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--pid',type=int,required=True)
    p.add_argument('--output',type=pathlib.Path,required=True,help='新JSON路径；同名CSV保存原始样本')
    p.add_argument('--interval',type=float,default=1)
    a=p.parse_args();assert a.pid>0 and .1<=a.interval<=60
    assert not a.output.exists() and not a.output.with_suffix('.csv').exists(),'不覆盖旧采样'
    directory=pathlib.Path('/proc')/str(a.pid)
    command=directory.joinpath('cmdline').read_bytes().split(b'\0')
    assert command and pathlib.Path(command[0].decode()).name.startswith('qemu-system-'),'仅观测显式指定的QEMU'
    generation=start_ticks(directory);start=time.monotonic();samples=maximum=hwm=0
    def report(complete,reason):
        record={'format':'gpgpu-qemu-memory-observation-v1','pid':a.pid,'start_ticks':generation,
                'scope':'live /proc VmRSS/VmHWM samples; not final wait4 rusage',
                'unit':'KiB','interval_seconds':a.interval,'samples':samples,
                'max_sampled_rss_kib':maximum,'max_observed_kernel_hwm_kib':hwm,
                'elapsed_seconds':time.monotonic()-start,'complete':complete,'stop_reason':reason}
        temporary=a.output.with_suffix('.json.tmp');temporary.write_text(json.dumps(record,indent=2)+'\n');temporary.replace(a.output)
    a.output.parent.mkdir(parents=True,exist_ok=True)
    with a.output.with_suffix('.csv').open('x',newline='') as output:
        writer=csv.writer(output);writer.writerow(['seconds','utc','rss_kib','kernel_hwm_kib'])
        while True:
            try:
                if start_ticks(directory)!=generation:reason='pid_reused';break
                status={line.split(':',1)[0]:line.split(':',1)[1].split() for line in directory.joinpath('status').read_text().splitlines() if ':' in line}
            except FileNotFoundError:reason='process_exited';break
            if 'VmRSS' not in status or 'VmHWM' not in status:reason='process_exited_or_zombie';break
            rss=int(status['VmRSS'][0]);peak=int(status['VmHWM'][0]);samples+=1
            maximum=max(maximum,rss);hwm=max(hwm,peak)
            writer.writerow([round(time.monotonic()-start,6),datetime.datetime.now(datetime.timezone.utc).isoformat(),rss,peak]);output.flush()
            if samples==1 or samples%10==0:report(False,'running')
            time.sleep(a.interval)
    assert samples>0,'未取得有效内存样本'
    report(True,reason)
    print('5B34_HOST_MEMORY_OBSERVATION=PASS',a.output,samples,maximum,hwm)

if __name__=='__main__':main()
