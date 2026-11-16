#!/usr/bin/env python3
"""宿主完整5A验收：构建、host契约、129题、独立tiny和新旧真实guest。
目录必须不存在。每步检查真实退出码，任何失败立即停止；不提供skip通过。
执行期间会创建QTest本地Unix socket，沙箱环境需允许本地socket。
"""
import argparse,json,pathlib,subprocess,sys,time
ROOT=pathlib.Path(__file__).resolve().parents[3]
STACK=ROOT/'gpgpu-software-stack';LLM=STACK/'gpgpu-llm'
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--run-dir',type=pathlib.Path,required=True,help='新建的独立日志目录，不能覆盖已有证据')
a=p.parse_args();a.run_dir=a.run_dir.resolve();a.run_dir.mkdir(parents=True,exist_ok=False)
steps=[]
def run(name,cmd,cwd=ROOT):
    begin=time.monotonic();print('5A_GATE_START',name,flush=True)
    with (a.run_dir/(name+'.log')).open('xb') as f:
        result=subprocess.run(cmd,cwd=cwd,stdout=f,stderr=subprocess.STDOUT)
    steps.append({'name':name,'command':cmd,'cwd':str(cwd),'exit_code':result.returncode,'seconds':time.monotonic()-begin})
    (a.run_dir/'steps.json').write_text(json.dumps(steps,ensure_ascii=False,indent=2)+'\n')
    if result.returncode:raise RuntimeError(f'{name}失败，查看{a.run_dir}/{name}.log')
    print('5A_GATE_PASS',name,flush=True)
run('qemu-build',['ninja','-C',str(ROOT/'qemu-camp-2026-exper-Mryzyyzy/build'),'qemu-system-x86_64','qemu-system-riscv64'])
run('ops-host',['make','-C',str(STACK/'gpgpu-ops'),'check'])
run('llm-host',['make','-C',str(LLM),'check'])
run('runtime',['make','-C',str(STACK/'gpgpu-runtime'),'check'])
run('old-host',['make','-C',str(STACK/'gpgpu-accel/tests'),'check'])
run('ops-device',['make','-C',str(STACK/'gpgpu-ops'),'check-device'])
run('qtest',['make','-f','Makefile.camp','test-gpgpu','test-gpgpu-stage1','test-gpgpu-gpuvm','test-gpgpu-replay','test-gpgpu-maint','test-gpgpu-access'],ROOT/'qemu-camp-2026-exper-Mryzyyzy')
run('deploy',['bash',str(LLM/'scripts/部署阶段5A78镜像.sh')])
run('deploy-debug',['env','DIAGNOSTIC=1','bash',str(LLM/'scripts/部署阶段5A78镜像.sh')])
# 顺序运行，避免多个guest相互争用CPU污染性能轮次；诊断另分组。
for name,backend,mode,diagnostic in [('tiny-fast','fast','tiny',False),('tiny-builtin','builtin','tiny',False),
    ('tiny-debug','fast','tiny',True),('old-ops','fast','old',False),('legacy','builtin','legacy',False),
    ('lifecycle','fast','lifecycle',False),('lifecycle-debug','fast','lifecycle',True)]:
    cmd=[sys.executable,str(LLM/'scripts/运行阶段5A78验收.py'),'--backend',backend,'--size','64M','--mode',mode,'--log',str(a.run_dir/(name+'.log'))]
    if diagnostic:cmd+=['--diagnostic']
    # 串口是name.log，host runner自己的结果独立保存，不能覆盖串口。
    run(name+'-runner',cmd)
run('performance',[sys.executable,str(LLM/'tools/perf_report.py'),'--run-dir',str(a.run_dir)])
assert len(steps)==17 and all(s['exit_code']==0 for s in steps)
print('5A_COMPLETE_GATE=PASS steps=17',flush=True)
