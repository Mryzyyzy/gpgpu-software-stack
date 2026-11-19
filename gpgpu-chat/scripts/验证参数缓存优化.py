#!/usr/bin/env python3
"""host：参数页复用专项验收。原阶段6证据不改，输出到新的独立目录。

micro：真实guest交错三轮开/关及CPU reference；可另选诊断内核。
qwen：完整24层原问题，记录首token/后续token及资源；verified另比全词表。
计时从请求开始，模型创建另列，不拿mock或启动耗时当矩阵吞吐。
"""
import argparse
import contextlib
import fcntl
import io
import json
import os
from pathlib import Path
import re
import statistics
import sys
import traceback

from run_acceptance import VM, DEST, ASSETS, SPEC, ModelText, cli, close_checked

# 与产品入口一致：只导入tokenizer；完整模型由guest GPU执行，禁止联网
# 或自动探测CPU模型框架。qwen组须使用项目冻结的reference-venv Python。
os.environ.update(USE_TORCH='0',USE_TF='0',USE_FLAX='0',USE_TORCH_XLA='0',
                  HF_HUB_OFFLINE='1',TRANSFORMERS_OFFLINE='1',TRANSFORMERS_NO_ADVISORY_WARNINGS='1')


def micro(root, diagnostic, qemu_build, queue_scheduling):
    vm=VM(root/'guest',diagnostic=diagnostic,mode='launch-cache-test',qemu_build=qemu_build,queue_scheduling=queue_scheduling)
    try:
        log=vm.wait_numeric(180)
        if '6_LAUNCH_CACHE_TOTAL=PASS' not in log:raise RuntimeError('缺少真实缓存验收终态')
        samples=[{k:int(v) for k,v in re.findall(r'(\w+)=(\d+)',line)}
                 for line in log.splitlines() if line.startswith('6_LAUNCH_CACHE round=')]
        if len(samples)!=6:raise RuntimeError('微基准样本不完整')
        med={str(p):statistics.median(s['ns']/1e9 for s in samples if s['pages']==p) for p in (0,1)}
        return dict(status='PASS',diagnostic=diagnostic,samples=samples,median_seconds=med,
                    speedup=med['0']/med['1'])
    finally:vm.close()


def qwen(root, strategy, rounds, verified, qemu_build, queue_scheduling):
    # 先检查文字环境，再创建QEMU；缺依赖时不能留下无人管理的子进程。
    text=ModelText(ASSETS/'chat-model.json')
    mode=('worker-verified-' if verified else 'worker-')+strategy
    vm=VM(root/'guest',mode=mode,qemu_build=qemu_build,queue_scheduling=queue_scheduling)
    question=SPEC['cases'][2]['text']
    # /new使每轮都从同一完整输入开始，不能通过旧KV命中减少对照工作量。
    source=io.StringIO((question+'\n/new\n')*rounds+'/quit\n')
    args=argparse.Namespace(manifest=str(ASSETS/'chat-model.json'),socket=str(vm.port),
        max_new=16,system='你是一个简洁的助手。',prompt=None,log=str(vm.run/'events.jsonl'))
    try:
        old=sys.stdin
        with (vm.run/'terminal.txt').open('x') as output,(vm.run/'terminal-states.log').open('x') as states:
            try:
                sys.stdin=source
                with contextlib.redirect_stdout(output),contextlib.redirect_stderr(states):
                    rc=cli.run(args,text=text,connected_socket=vm.connect())
            finally:sys.stdin=old
        if rc:raise RuntimeError('聊天返回失败')
        resources=close_checked(vm,None)
    finally:vm.close()
    records=[json.loads(line) for line in (vm.run/'events.jsonl').read_text().splitlines()]
    done=[r for r in records if r['event']=='done']
    expected=next(c['tokens'] for c in json.loads((ASSETS/'reference.json').read_text())['cases'] if c['name']=='single-2')
    inputs=[r for r in records if r['event']=='input']
    if len(inputs)!=rounds or any(r['tokens']!=expected or r['base_tokens'] or r['maximum']!=16 for r in inputs):
        raise RuntimeError('实际输入或工作量不符')
    if len(done)!=rounds or any(r['ids']!=[17,151645] or r['reason']!='eos' or r['creates']!=1 or
        r['reused_tokens'] or r['prefill_tokens']!=len(expected) or r['dispatches']!=54239 for r in done):
        raise RuntimeError('真实回答、模型常驻或完整prefill验收失败')
    if (vm.run/'terminal.txt').read_text()!='2\n'*rounds:raise RuntimeError('终端输出不符')
    log=(vm.run/'guest.log').read_text(errors='replace')
    if verified and log.count('6_VERIFY step=')!=2*rounds:
        raise RuntimeError('缺少每step完整词表数值比较')
    requests=[dict((k,int(v)) for k,v in re.findall(r'(\w+)=(\d+)',line))
              for line in re.findall(r'6_REQUEST_PROFILE ([^\r\n]+)',log)]
    if len(requests)!=rounds or any(r['weight_upload_total']!=844103680 for r in requests):
        raise RuntimeError('缺少请求计数或重复上传了权重')
    ttft=[r['ttft_ns']/1e9 for r in done]
    decode=[(r['token_elapsed_ns'][1]-r['token_elapsed_ns'][0])/1e9 for r in done]
    return dict(status='PASS',strategy=strategy,verified=verified,rounds=rounds,
        input_tokens=len(expected),samples=done,ttft_median_seconds=statistics.median(ttft),
        decode_median_seconds=statistics.median(decode),resources=resources,requests=requests)


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run-dir',type=Path,required=True)
    p.add_argument('--group',choices=['micro','qwen'],required=True)
    p.add_argument('--strategy',choices=['causal','pooled'],default='pooled')
    p.add_argument('--rounds',type=int,choices=range(1,4),default=1)
    p.add_argument('--verified',action='store_true')
    p.add_argument('--diagnostic',action='store_true')
    p.add_argument('--qemu-build',choices=['debug','optimized'],default='debug')
    p.add_argument('--queue-scheduling',choices=['idle','eager'],default='idle')
    a=p.parse_args()
    if a.group=='qwen' and a.diagnostic:p.error('完整模型性能使用普通内核；诊断内核用于micro')
    root=a.run_dir.resolve();root.mkdir(parents=True,exist_ok=False)
    # 与原正式测量共用锁；不会终止用户自己的聊天或其他QEMU进程。
    try:
        with (DEST/'measurement.lock').open('a') as lock:
            fcntl.flock(lock,fcntl.LOCK_EX)
            result=micro(root,a.diagnostic,a.qemu_build,a.queue_scheduling) if a.group=='micro' else qwen(root,a.strategy,a.rounds,a.verified,a.qemu_build,a.queue_scheduling)
            result['qemu_build']=a.qemu_build
            result['queue_scheduling']=a.queue_scheduling
    except Exception as e:
        result=dict(status='FAIL',error=str(e),traceback=traceback.format_exc())
    (root/'result.json').write_text(json.dumps(result,ensure_ascii=False,indent=2)+'\n')
    print(json.dumps(result,ensure_ascii=False,indent=2),flush=True)
    return int(result['status']!='PASS')


if __name__=='__main__':raise SystemExit(main())
