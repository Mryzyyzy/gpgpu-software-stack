#!/usr/bin/env python3
"""阶段6真实guest验收。各组串行，失败保留原目录，不覆盖或加预算重试。

--group chat使用独立verified ELF：每次真实GPU step都比较全词表黄金值；
性能组使用不含黄金比较的产品ELF，另保留snapshot参数基线。tiny只证明
真实KASAN/lockdep下的worker生命周期，不等于完整Instruct数值验收。
"""
import argparse
import contextlib
import fcntl
import hashlib
import io
import json
from pathlib import Path
import re
import statistics
import sys
import time
import traceback
from types import SimpleNamespace

CHAT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(CHAT))
from host.client import Client
from host.launch import VM,STACK,DEST
from host.protocol import Type
from host import protocol as wire
from host.session import Conversation
from host.text import ModelText
from host import cli

SPEC=json.loads((STACK/'gpgpu-llm/config/chat-acceptance-v1.json').read_text())
ASSETS=STACK/'gpgpu-llm/build/6-chat/mixed'


class Events:
    """每条事件立刻落盘。超时/宿主终止也留下输入和已完成步骤，不只存PASS。"""
    def __init__(self,path):self.file=path.open('x');self.hook=None
    def __call__(self,event,**fields):
        self.file.write(json.dumps(dict(event=event,monotonic_ns=time.monotonic_ns(),**fields),ensure_ascii=False)+'\n')
        self.file.flush()
        if self.hook:self.hook(event,fields)
    def close(self):self.file.close()


def close_checked(vm,client):
    if client is not None:client.close()
    # CLOSED表示引擎已经析构；等监督进程再采全局KMD计数，不能据
    # engine_closed自行推断资源为零。采样只在退出后，不污染热路径。
    deadline=time.monotonic()+15
    while time.monotonic()<deadline:
        text=(vm.run/'guest.log').read_bytes().decode(errors='replace').replace('\r','')
        if '6_WORKER_RESOURCES_END' in text:break
        time.sleep(.1)
    else:raise RuntimeError('worker退出后缺少驱动资源快照')
    if '6_WORKER_EXIT=0' not in text:raise RuntimeError('worker未正常退出')
    live=('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes',
          'attachments','dma_maps','pt_bytes','system_bytes','userptr_ranges','userptr_pins')
    values={line.split()[0]:int(line.split()[1]) for line in text.splitlines()
            if len(line.split())==2 and line.split()[0] in live}
    if set(values)!=set(live) or any(values.values()):
        raise RuntimeError('worker退出后资源未归零：'+str(values))
    if any(bad in text for bad in ('6_VERIFY_FAIL','BUG:','KASAN:','Kernel panic','WARNING:')):
        raise RuntimeError('guest存在数值/内核诊断错误')
    return values


def numeric(root,layers):
    mode='long' if layers==24 else f'prefix-{layers}'
    vm=VM(root/mode,mode=mode)
    try:
        text=vm.wait_numeric(SPEC['long_prefill_seconds'] if layers==24 else SPEC['normal_request_seconds'])
        if '6_NUMERIC_TOTAL' not in text:raise RuntimeError('缺少全词表数值终态')
        return dict(status='PASS',mode=mode,seconds=vm.identity['seconds'])
    finally:vm.close()


def profile(root):
    # 固定首问同一28-token前缀，只取一个step，逐层进度用于定位超时。
    # 不把此诊断小组视为256输入通过或正式无观察器A/B性能。
    vm=VM(root/'profile-prefill',mode='profile-prefill')
    try:
        text=vm.wait_numeric(SPEC['normal_request_seconds'])
        assert '6_NUMERIC_TOTAL=PASS' in text and '6_OPERATOR' in text
        return dict(status='PASS',kind='frozen-first-prefill-profile',seconds=vm.identity['seconds'])
    finally:vm.close()


def causal_numeric(root,mode):
    vm=VM(root/mode,mode=mode)
    try:
        budget=SPEC['long_prefill_seconds'] if mode=='long-causal' else SPEC['normal_request_seconds']
        text=vm.wait_numeric(budget)
        assert '6_CAUSAL_BOUNDS=1' in text and '6_NUMERIC_TOTAL=PASS' in text
        return dict(status='PASS',kind=mode,seconds=vm.identity['seconds'],budget_seconds=budget)
    finally:vm.close()


def chat(root,causal=False,probe=False):
    """真实文字→模板→worker→GPU→文字；参考仅比较，不作为下一步答案。"""
    text=ModelText(ASSETS/'chat-model.json')
    golden={case['name']:case for case in json.loads((ASSETS/'reference.json').read_text())['cases']}
    vm=VM(root/('chat-causal' if causal else 'chat'),mode='worker-verified-causal' if causal else 'worker-verified');events=Events(vm.run/'events.jsonl')
    client=None;results=[]
    def answer(conv,question,maximum,name):
        tokens,retained,removed=conv.prepare(question,maximum)
        # 核对正式冻结的输入；错误历史不能靠“答案恰好相同”掩盖。
        assert tokens==golden[name]['tokens'],f'{name}模板/历史与参考不同'
        events('question',name=name,text=question,removed=removed,tokens=tokens)
        result=client.generate(tokens,maximum,timeout=SPEC['normal_request_seconds'])
        assert result['ids']==golden[name]['generated'],f'{name} greedy不符'
        stream=text.stream();chunks=[stream.put(x) for x in result['ids']]+[stream.finish()]
        output=''.join(chunks);assert output==text.decode(result['ids'])==golden[name]['text']
        assert client.snapshot['creates']==1,'健康Reset意外重新上传权重'
        conv.commit(retained,question,output)
        events('answer',name=name,text=output,**result);results.append(dict(name=name,text=output,**result))
    try:
        client=Client(vm.connect(),text.identity,text.stop_ids,events);client.hello(SPEC['load_seconds'])
        for case in ([] if probe else SPEC['cases']):
            client.reset();answer(Conversation(text),case['text'],case['max_new'],case['name'])
        client.reset();conv=Conversation(text)
        for i,question in enumerate(SPEC['dialogue']):answer(conv,question,8,f'dialogue-{i}')
        # /new真实Reset后再问同一问题，确认旧历史不混入；不是仅清host文本。
        client.reset();conv.clear();answer(conv,SPEC['cases'][2]['text'],16,'single-2')
        for where in (() if probe else ('prefill','decode')):
            client.reset();cancel=[False]
            def hook(event,fields):
                if event==('prefill' if where=='prefill' else 'token'):cancel[0]=True
            events.hook=hook
            result=client.generate(golden['single-0']['tokens'],16,stopped=lambda:cancel[0],timeout=SPEC['normal_request_seconds'])
            events.hook=None
            assert result['reason']=='stopped' and not client.ledger
            assert len(result['ids'])==(0 if where=='prefill' else 1)
            events('cancel_verified',where=where,**result)
            answer(Conversation(text),SPEC['cases'][2]['text'],16,'single-2')
        resources=close_checked(vm,client);client=None
        if causal:assert '6_CAUSAL_BOUNDS=1' in (vm.run/'guest.log').read_text(errors='replace')
        return dict(status='PASS',cases=results,resources=resources)
    finally:
        if client:client.sock.close()
        events.close();vm.close()


def performance_records(run):
    """只从完整收尾的单策略run恢复三轮样本，绝不拼接半轮或跨VM凑数。

    终端/输入/输出/一次Create/权重上传/资源零/进程退出都要同时成立。
    从原始事件重算统计，不信任一个可手写的status=PASS字段。
    """
    run=Path(run).resolve()
    identity=json.loads((run/'attempt.json').read_text())
    log=(run/'guest.log').read_text(errors='replace')
    if identity.get('exit_code')!=0 or '6_WORKER_RESOURCES_END' not in log:
        raise ValueError('性能策略尚未完整退出，不能恢复：'+str(run))
    assert hashlib.sha256((run/'source.tar.gz').read_bytes()).hexdigest()==identity['source_archive_sha256']
    assert (run/'terminal.txt').read_text()=='2\n2\n2\n'
    records=[json.loads(line) for line in (run/'events.jsonl').read_text().splitlines()]
    questions=[r for r in records if r['event']=='question']
    assert len(questions)==3 and all(r['text']==SPEC['cases'][2]['text'] for r in questions)
    expected=next(c['tokens'] for c in json.loads((ASSETS/'reference.json').read_text())['cases'] if c['name']=='single-2')
    inputs=[r for r in records if r['event']=='input']
    assert len(inputs)==3 and all(r['tokens']==expected and r['base_tokens']==0 and r['maximum']==16 for r in inputs)
    samples=[r for r in records if r['event']=='done'];assert len(samples)==3
    for i,result in enumerate(samples):
        assert result['ids']==[17,151645] and result['reason']=='eos' and result['creates']==1
        assert result['reused_tokens']==0 and result['prefill_tokens']==len(expected)
        assert len(result['token_elapsed_ns'])==2 and result['ttft_ns']>0
        result['round']=i
    resources=close_checked(SimpleNamespace(run=run),None)
    ttft=[x['ttft_ns']/1e9 for x in samples]
    decode=[(x['token_elapsed_ns'][1]-x['token_elapsed_ns'][0])/1e9 for x in samples]
    assert all(x>0 for x in decode)
    ready=[r for r in records if r['event']=='ready'];assert len(ready)==1
    def counters(line):return {key:int(value) for key,value in re.findall(r'(\w+)=(-?\d+)',line)}
    creates=re.findall(r'6_MODEL_CREATE ([^\r\n]+)',log)
    requests=re.findall(r'6_REQUEST_PROFILE ([^\r\n]+)',log)
    assert len(creates)==1 and len(requests)==3
    cold=counters(creates[0]);moves=[counters(line) for line in requests]
    assert all(r['weight_upload_total']==cold['upload_bytes'] for r in moves)
    # 三样本的nearest-rank p95就是最大值，不冒充大样本统计置信度。
    return dict(run_dir=str(run),source_archive_sha256=identity['source_archive_sha256'],
        samples=samples,ttft_median_seconds=statistics.median(ttft),
        ttft_p95_nearest_rank_seconds=max(ttft),decode_median_seconds=statistics.median(decode),
        decode_p95_nearest_rank_seconds=max(decode),decode_tokens_per_second=1/statistics.mean(decode),
        resources=resources,cold_hello_to_ready_ns=ready[0]['elapsed_ns'],
        create_profile=cold,request_memory_profiles=moves,
        host_usage={key:identity[key] for key in ('maxrss_kib','user_seconds','system_seconds','seconds')})


def comparable_performance(before,after):
    """复用旧策略只允许相同的模型、执行器和设备条件。
    runner自身的检查点编排可升级；实际数学C/H、host文字/RPC及产物不能漂移。
    """
    for key in ('host_cpu','host_affinity','guest_vcpus','guest_ram_gib','profile',
                'kernel_config_sha256','root_snapshot_sha256','model_snapshot_sha256','device_source'):
        if before[key]!=after[key]:raise ValueError('性能恢复条件已变化：'+key)
    for name,expected in before['source'].items():
        if name.endswith(('.c','.h')) or name.startswith('gpgpu-chat/host/'):
            if after['source'].get(name)!=expected:raise ValueError('性能恢复源码已变化：'+name)
    # 各策略的worker ELF名称不同；其余共有产物必须逐摘要一致。
    for name in before['artifacts'].keys()&after['artifacts'].keys():
        if before['artifacts'][name]!=after['artifacts'][name]:
            raise ValueError('性能恢复产物已变化：'+name)


def performance(root,baseline=None):
    """相同prompt/模型/CPU配置，各策略常驻Create一次、暖轮重复3次。
    已完成策略单独检查点，外部中断不抹掉旧证据；不复用未完成策略。
    """
    text=ModelText(ASSETS/'chat-model.json');raw={};previous=None
    def checkpoint():
        target=root/'performance-progress.json';temporary=target.with_suffix('.json.tmp')
        temporary.write_text(json.dumps(dict(format='gpgpu-chat-performance-progress-v1',
            status='IN_PROGRESS',completed=raw),ensure_ascii=False,indent=2)+'\n')
        temporary.replace(target)
    if baseline:
        previous=json.loads((baseline/'attempt.json').read_text())
        if previous['mode']!='worker':raise ValueError('baseline必须是完整direct策略')
        raw['direct']=performance_records(baseline);checkpoint()
    for strategy,mode in (('direct','worker'),('snapshot','worker-snapshot'),('causal','worker-causal')):
        if strategy in raw:continue
        vm=VM(root/f'perf-{strategy}',mode=mode)
        try:
            if previous:comparable_performance(previous,vm.identity)
            # 使用交付的文字CLI读取路径；三问间/new，固定工作量而非历史命中。
            question=SPEC['cases'][2]['text'];source=io.StringIO((question+'\n/new\n')*3+'/quit\n')
            args=argparse.Namespace(manifest=str(ASSETS/'chat-model.json'),socket=str(vm.port),
                max_new=16,system='你是一个简洁的助手。',prompt=None,log=str(vm.run/'events.jsonl'))
            old_input=sys.stdin
            with (vm.run/'terminal.txt').open('x') as output,(vm.run/'terminal-states.log').open('x') as states:
                try:
                    sys.stdin=source
                    with contextlib.redirect_stdout(output),contextlib.redirect_stderr(states):
                        rc=cli.run(args,text=text,connected_socket=vm.connect())
                finally:sys.stdin=old_input
            assert rc==0
            close_checked(vm,None)
        finally:vm.close()
        raw[strategy]=performance_records(vm.run)
        if previous is None:previous=vm.identity
        checkpoint()
    raw['ttft_speedup_snapshot_over_direct']=raw['snapshot']['ttft_median_seconds']/raw['direct']['ttft_median_seconds']
    raw['ttft_speedup_direct_over_causal']=raw['direct']['ttft_median_seconds']/raw['causal']['ttft_median_seconds']
    return dict(status='PASS',**raw)


def tiny(root):
    """诊断内核下使用真实tiny GPU，不链接engine_fake。两次新连接/新VM
    的epoch不同；每个进程内反复Reset/Create计数不变，并验证在途停止。
    """
    identity=hashlib.sha256((DEST/'chat-tiny-boot.bin').read_bytes()).digest();epochs=[]
    for round_ in range(2):
        vm=VM(root/f'tiny-{round_}',diagnostic=True,mode='worker-tiny')
        events=Events(vm.run/'events.jsonl');client=None
        try:
            client=Client(vm.connect(),identity,log=events);client.hello(1800)
            epochs.append(client.snapshot['epoch'])
            for i in range(3):
                client.reset();r=client.generate([1,2,3],2,timeout=120)
                assert len(r['ids'])==2 and client.snapshot['creates']==1
            client.reset();cancel=[False]
            def hook(event,fields):
                if event=='prefill':cancel[0]=True
            events.hook=hook
            r=client.generate([1,2,3],4,stopped=lambda:cancel[0],timeout=120);events.hook=None
            assert r['reason']=='stopped' and not client.ledger
            assert len(client.generate([3],1,timeout=120)['ids'])==1
            close_checked(vm,client);client=None
            log=(vm.run/'guest.log').read_text(errors='replace')
            assert '6_DIAGNOSTIC=KASAN_LOCKDEP' in log
        finally:
            if client:client.sock.close()
            events.close();vm.close()
    assert epochs[0]!=epochs[1]
    return dict(status='PASS',kind='real-GPU-tiny-not-Instruct',epochs=epochs)


def tiny_disconnect(root):
    """真实诊断guest在已收到首TOKEN后断开，核对在途下一步安全收尾。
    不要求断连后还能发DONE；EOF的事实与监督进程资源快照是终态证据。
    """
    identity=hashlib.sha256((DEST/'chat-tiny-boot.bin').read_bytes()).digest()
    vm=VM(root/'tiny-disconnect',diagnostic=True,mode='worker-tiny')
    events=Events(vm.run/'events.jsonl');client=None
    try:
        client=Client(vm.connect(),identity,log=events);client.hello(1800)
        warm=client.generate([1,2,3],1,timeout=120)
        per_step=warm['dispatches'];assert per_step>0
        client.reset()
        rid=client.send(Type.GENERATE,wire.generate(client.snapshot['epoch'],[],[1,2,3],8))
        deadline=time.monotonic()+120
        while True:
            reply=client.event_for(rid,deadline)
            if reply is not None and reply[0]==Type.TOKEN:break
        events('disconnect_after_first_token',request_id=rid)
        client.sock.close();client=None
        resources=close_checked(vm,None)
        log=(vm.run/'guest.log').read_text(errors='replace')
        fast=re.findall(r'^fast_jobs (\d+)$',log,re.M)
        # 先测得此tiny一step的实际COMPUTE数，再要求warm+断连请求至少
        # 两步完成。若只有首步，不能冒称抓到了第二步在途窗口。
        assert fast and int(fast[-1])>=3*per_step,'未命中第二步在途窗口'
        assert '6_DIAGNOSTIC=KASAN_LOCKDEP' in log
        return dict(status='PASS',kind='real-tiny-inflight-disconnect',fast_jobs=int(fast[-1]),resources=resources)
    finally:
        if client:client.sock.close()
        events.close();vm.close()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--run-dir',type=Path,required=True)
    parser.add_argument('--group',choices=['prefix','long','chat','performance','tiny','tiny-disconnect','profile','profile-causal','long-causal','chat-causal','all'],default='all')
    parser.add_argument('--performance-baseline',type=Path,help='恢复已完整收尾的direct三轮；其余策略仍各在单VM完整重跑')
    args=parser.parse_args()
    if args.performance_baseline and args.group!='performance':parser.error('baseline仅供performance组')
    root=args.run_dir.resolve();root.mkdir(parents=True,exist_ok=False)
    # all验收交付的可见KV范围策略；旧long作为显式基线保留，不能把已知
    # 超时的未优化组混入默认all，再将每次失败误认为产品功能回退。
    groups={'prefix':lambda:[numeric(root,n) for n in (1,2,4)],
            'long-causal':lambda:causal_numeric(root,'long-causal'),
            'chat':lambda:chat(root),'chat-causal':lambda:chat(root,causal=True,probe=True),
            'performance':lambda:performance(root,args.performance_baseline),'tiny':lambda:tiny(root),
            'tiny-disconnect':lambda:tiny_disconnect(root)}
    if args.group=='long':groups={'long':lambda:numeric(root,24)}
    if args.group=='profile':groups={'profile':lambda:profile(root)}
    if args.group in ('profile-causal','long-causal'):
        groups={args.group:lambda:causal_numeric(root,args.group)}
    if args.group=='chat-causal':groups={'chat-causal':lambda:chat(root,causal=True,probe=True)}
    report={};failed=False
    for name,run in groups.items():
        if args.group not in ('all',name):continue
        print('START '+name,flush=True)
        try:
            # 独立数值/诊断组可共享空闲CPU，但正式A/B独占，避免混入争用。
            # 锁等待发生在VM/样本开始前，不计进TTFT，不改变请求冻结预算。
            with (DEST/'measurement.lock').open('a') as lock:
                fcntl.flock(lock,fcntl.LOCK_EX if name=='performance' else fcntl.LOCK_SH)
                report[name]=run()
        except Exception as error:
            failed=True;report[name]={'status':'FAIL','error':str(error),'traceback':traceback.format_exc()}
        (root/'result.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
        print(name+' '+('FAIL' if isinstance(report[name],dict) and report[name].get('status')=='FAIL' else 'PASS'),flush=True)
    return int(failed)


if __name__=='__main__':raise SystemExit(main())
