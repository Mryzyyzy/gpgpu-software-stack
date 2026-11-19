#!/usr/bin/env python3
"""验证完整5A门禁后冻结证据。保持原始串口字节，源码父HEAD不倒填未来commit。
本工具不运行测试，缺step/模型/张量/轮次/旧链路任一项均拒绝。
"""
import argparse,hashlib,json,pathlib,re,shutil,subprocess,sys
ROOT=pathlib.Path(__file__).resolve().parents[3];STACK=ROOT/'gpgpu-software-stack';LLM=STACK/'gpgpu-llm'
sys.path.insert(0,str(LLM/'tests'));from acceptance import validate_tiny
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--run-dir',type=pathlib.Path,required=True)
p.add_argument('--dest',type=pathlib.Path,required=True)
a=p.parse_args()
expected=['qemu-build','ops-host','llm-host','runtime','old-host','ops-device','qtest','deploy','deploy-debug',
          'tiny-fast-runner','tiny-builtin-runner','tiny-debug-runner','old-ops-runner','legacy-runner','lifecycle-runner','lifecycle-debug-runner','performance']
steps=json.loads((a.run_dir/'steps.json').read_text())
assert [s['name'] for s in steps]==expected and all(s['exit_code']==0 for s in steps)
assert '5A78_ASSET=PASS checks=129' in (a.run_dir/'llm-host.log').read_text()
qtest=(a.run_dir/'qtest.log').read_text()
for n in (17,14,49,35,6,8):assert f'{n}/{n} tests passed' in qtest
resource=('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes')
for name,backend in [('tiny-fast.log',2),('tiny-builtin.log',1),('tiny-debug.log',2)]:
    text=(a.run_dir/name).read_text();validate_tiny(text,[1,2,4],backend)
    for key in resource:assert re.search(r'^'+key+r' 0$',text,re.M)
for name in ('tiny-fast.log','tiny-builtin.log','tiny-debug.log','old-ops.log','legacy.log','lifecycle.log','lifecycle-debug.log'):
    text=(a.run_dir/name).read_text();assert '\n5A78_GUEST_RESULT=0\n' in text
    assert not any(x in text for x in ('BUG:','WARNING:','KASAN:','Kernel panic','possible circular locking'))
for name in ('lifecycle.log','lifecycle-debug.log'):assert '阶段 3F 生命周期/恢复/配额验收通过' in (a.run_dir/name).read_text()
legacy=(a.run_dir/'legacy.log').read_text()
assert '阶段 2D UMD smoke 通过：乱序 wait、vector-add、ReLU、GEMM、timeout/reset 与恢复提交' in legacy
for key in ('pending_jobs','active_bos','allocated_vram_bytes'):assert re.search(r'^'+key+r': 0$',legacy,re.M)
ops=(a.run_dir/'ops-device.log').read_text()
for marker in ('5A23_DEVICE=PASS','5A4_DEVICE=PASS','5A56_DEVICE=PASS'):assert marker in ops
assert len(re.findall(r'^5A56_NUMERIC ',ops,re.M))==120
assert len(re.findall(r'^5A56_REJECT ',ops,re.M))==14
assert len(re.findall(r'^5A56_REPLAY ',ops,re.M))==4
assert len(re.findall(r'^5A56_LIFETIME ',ops,re.M))==16
assert len(json.loads((a.run_dir/'performance.json').read_text())['records'])==27
config=ROOT/'linux-7.2/build-gpgpu-4b0-debug/.config'
for flag in ('CONFIG_KASAN=y','CONFIG_PROVE_LOCKING=y','CONFIG_LOCKDEP=y'):assert flag in config.read_text()
def sha(path):
    h=hashlib.sha256()
    with path.open('rb') as f:
        for chunk in iter(lambda:f.read(1<<20),b''):h.update(chunk)
    return h.hexdigest()
a.dest.mkdir(parents=True,exist_ok=False)
m={'format':'gpgpu-5a78-evidence-v1','date':'2026-11-16','repositories':{},'sources':{},'artifacts':{},'evidence':{},
   'groups':{'tiny_guests':3,'trace_cases_per_guest':27,'trace_tensors_per_guest':1152,'greedy_runs_per_guest':9,'greedy_tokens_per_guest':72,
             'full_decode_comparisons_per_guest':3,'real_allocation_failures_per_guest':3,'model_state_checks_per_guest':3,'numeric_failures_per_guest':3,
             'performance_records':27,'operator_ab_records':72,'old_qtest':129,'host_asset_checks':129},
   'resource_zero':list(resource),'toolchains':{}}
for f in sorted(a.run_dir.iterdir()):
    if f.is_file():shutil.copyfile(f,a.dest/f.name);m['evidence'][f.name]=sha(a.dest/f.name)
# 失败原文从独立probe中保留，不用失败结果替代完整门禁。
for name,path in [('link-first-failure.log','/tmp/gpgpu-5a78-deploy-v1.log'),('runner-first-failure.log','/tmp/gpgpu-5a78-run-debug-v1.log'),
                  ('host-final.log','/tmp/gpgpu-5a78-host-final.log'),('source-binary-identity.log','/tmp/gpgpu-5a78-source-binary.log')]:
    f=pathlib.Path(path);assert f.is_file();shutil.copyfile(f,a.dest/name);m['evidence'][name]=sha(a.dest/name)
for repo_name in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy'):
    repo=ROOT/repo_name
    def git(*args):return subprocess.check_output(['git','-C',str(repo),*args]).decode()
    m['repositories'][repo_name]={'parent_head':git('rev-parse','HEAD').strip(),'dirty':git('status','--porcelain')}
    paths=set(git('diff','--name-only','-z').split('\0')+git('ls-files','--others','--exclude-standard','-z').split('\0'))
    for rel in sorted(paths):
        f=repo/rel
        if f.is_file() and '实验记录' not in rel:m['sources'][str(f.relative_to(ROOT))]=sha(f)
artifacts=['qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-'+arch for arch in ('x86_64','riscv64')]
artifacts += ['gpgpu-software-stack/gpgpu-llm/build/'+f.name for f in (LLM/'build').iterdir() if f.suffix in ('.bin','.json','.a') or f.name in ('gpgpu-tiny-test','asset-test')]
for suffix in ('','-debug'):
    prefix='gpgpu-software-stack/gpgpu-accel/build/5a78/'
    artifacts += [prefix+'rootfs'+suffix+'.ext2',prefix+'module'+suffix+'/gpgpu_accel.ko',prefix+'legacy-module'+suffix+'/gpgpu.ko']
    artifacts += [prefix+name+suffix for name in ('gpgpu-tiny-test','gpgpu-operators-test','gpgpu-stream-test','gpgpu-contract-test','gpgpu-compute-test','gpgpu-legacy-smoke','gpgpu-lifecycle-test')]
    artifacts += ['linux-7.2/build-gpgpu-4b0'+suffix+'/'+name for name in ('.config','arch/x86/boot/bzImage')]
for rel in artifacts:m['artifacts'][rel]=sha(ROOT/rel)
for name,cmd in [('host-cc',['cc','--version']),('guest-cc',[str(ROOT/'buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc'),'--version']),('python',[sys.executable,'--version'])]:
    m['toolchains'][name]=subprocess.check_output(cmd,text=True).splitlines()[0]
assets=json.loads((LLM/'build/tiny-manifest.json').read_text())
for name,want in assets['assets'].items():assert sha(LLM/'build'/name)==want,name
shutil.copyfile(LLM/'build/tiny-manifest.json',a.dest/'tiny-manifest.json');m['evidence']['tiny-manifest.json']=sha(a.dest/'tiny-manifest.json')
(a.dest/'manifest.json').write_text(json.dumps(m,ensure_ascii=False,indent=2)+'\n')
(a.dest/'README.md').write_text('''# 阶段5A-7/8冻结证据

日期2026-11-16。三仓库父HEAD/dirty、源码/产物/原始日志身份见[manifest](manifest.json)；以后commit不倒填旧快照。

- [17步真实总门禁](steps.json)，每步退出码均0，无skip通过。[QTest](qtest.log)为原129项，官方17题源码未改。
- [普通fast](tiny-fast.log)、[普通builtin](tiny-builtin.log)、[实际KASAN/lockdep fast](tiny-debug.log)：每guest 1/2/4层、27个case、1152个tensor、9轮greedy/72个token。fast各5499命中/fallback0，builtin全链路；退出资源归零。
- 三个模型都比较完整prefill与5次单token decode，检查输入/权重变化、真实显存耗尽后的部分初始化回收、模型poison/reset、大数有限权重产生非有限logits时禁止发布token。明确未把tap中止称作硬件fault。
- [原算子设备/恢复](ops-device.log)、[原host](ops-host.log)、[runtime](runtime.log)、[布局/脚本](old-host.log)。
- [旧契约/算子真实guest](old-ops.log)、[默认设备的旧cdev/UMD](legacy.log)、[生命周期/故障注入](lifecycle.log)及[诊断生命周期](lifecycle-debug.log)。
- [性能报告](性能报告.md)、[27条模型+72条算子A/B](performance.json)。普通/诊断独立，未测字段null，tiny不冒充真实Qwen吞吐。
- [链接依赖失败](link-first-failure.log)、[runner拼接错误](runner-first-failure.log)是本轮真实失败原文；host-final补充CLI/语法门禁。
- 构建镜像/模块/随机权重/golden二进制只保存hash，资产可用固定seed工具重建；原始串口保留CRLF，旧5A1/5A23/5A4/5A56证据不改。

详见[契约](../../02-接口协议/gpgpu-tiny-v1.md)、[实现与调试记录](../../03-实现与复审/阶段5-算子与模型/阶段5A7-5A8实现记录.md)。5A完成不代表5B真实Qwen已运行，Vortex按用户要求跳过。
''')
print('5A78_EVIDENCE=PASS',len(m['sources']),len(m['artifacts']),len(m['evidence']))
