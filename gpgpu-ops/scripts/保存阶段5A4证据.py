#!/usr/bin/env python3
"""冻结5A-4实际日志/构建身份，保留CRLF，不覆写旧证据或倒填commit。
--run目录按下方名称收集本次真实输出；本工具不替代执行测试。
"""
import argparse,hashlib,json,pathlib,re,shutil,subprocess
ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--run',type=pathlib.Path,required=True)
p.add_argument('--dest',type=pathlib.Path,required=True)
a=p.parse_args()
names=['host.log','ops-device.log','qtest.log','qtest-sandbox.log','guest-fast.log',
       'guest-builtin.log','guest-debug.log','guest-old.log','guest-resources.log',
       'deploy.log','deploy-debug.log','qemu-build.log','old-host.log','runtime.log',
       'legacy-build.log','device-first-failure.log','host-first-failure.log','host-second-failure.log']
operators=['rmsnorm','rope','softmax','qk','pv','mlp','embedding','lm-head','argmax']
for op in operators:names += [op+'.dis',op+'.su']
for name in names:assert (a.run/name).is_file(),name
text=(a.run/'ops-device.log').read_text()
groups={key:len(re.findall(r'^5A4_'+key+r' ',text,re.M)) for key in ('NUMERIC','NEGATIVE','REPLAY','ISA')}
assert groups==dict(NUMERIC=65,NEGATIVE=18,REPLAY=7,ISA=1),groups
assert '5A4_DEVICE=PASS' in text and '5A23_DEVICE=PASS' in text
host=(a.run/'host.log').read_text();assert '5A4_RUNTIME_RANGE=PASS' in host and '5A4_RV32=PASS' in host
qtest=(a.run/'qtest.log').read_text()
for n in (17,14,49,35,6,8):assert f'{n}/{n} tests passed' in qtest
for name,backend in (('guest-fast.log',2),('guest-builtin.log',1),('guest-debug.log',2)):
    log=(a.run/name).read_text().replace('\r','')
    assert '\n5A4_GUEST=PASS\n' in log and '\n5A4_GUEST_RESULT=0\n' in log
    assert f'5A4_BACKEND={backend}' in log
    assert len(re.findall(r'^5A4_CASE ',log,re.M))==14
    assert set(map(int,re.findall(r'^5A4_CASE (\d+)',log,re.M)))==set(range(4,13))
    assert all('5A4_NATIVE '+key+' PASS' in log for key in ('storage-alias/range/flags','tied-weights','gqa-attention-chain'))
    counts=re.search(r'^5A4_COUNTS=(0x\w+),(0x\w+)$',log,re.M)
    assert counts and tuple(int(x,16) for x in counts.groups())==((21,0) if backend==2 else (0,0))
    assert not any(x in log for x in ('BUG:','WARNING:','KASAN:','Kernel panic'))
resource=(a.run/'guest-resources.log').read_text().replace('\r','')
live=('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes')
for key in live:assert re.search(r'^'+key+r' 0$',resource,re.M),key
old=(a.run/'guest-old.log').read_text().replace('\r','')
assert '5A1_GUEST=PASS' in old and '5A23_GUEST=PASS' in old and '\n5A4_GUEST_RESULT=0\n' in old
assert len(re.findall(r'^5A1_CASE ',old,re.M))==9
config=ROOT/'linux-7.2/build-gpgpu-4b0-debug/.config'
assert all(key in config.read_text() for key in ('CONFIG_KASAN=y','CONFIG_PROVE_LOCKING=y','CONFIG_LOCKDEP=y'))
a.dest.mkdir(parents=True,exist_ok=False)
def sha(path):
    h=hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda:f.read(1<<20),b''):h.update(block)
    return h.hexdigest()
m={'format':'gpgpu-5a4-evidence-v1','repositories':{},'sources':{},'artifacts':{},'evidence':{},
   'groups':groups,'numeric_executions':65,'new_leaf_inputs':94,'old_qtest':129,'resource_zero':list(live)}
for name in names:
    shutil.copyfile(a.run/name,a.dest/name);m['evidence'][name]=sha(a.dest/name)
for repo_name in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy'):
    repo=ROOT/repo_name
    def git(*args):return subprocess.check_output(['git','-C',str(repo),*args]).decode()
    m['repositories'][repo_name]={'head':git('rev-parse','HEAD').strip(),'dirty':git('status','--porcelain')}
    paths=set(git('diff','--name-only','-z').split('\0')+git('ls-files','--others','--exclude-standard','-z').split('\0'))
    for rel in sorted(paths):
        f=repo/rel
        if f.is_file() and '实验记录' not in rel and (f.suffix in ('.c','.h','.S','.ld','.py','.sh','.json') or f.name in ('Makefile','meson.build','.gitignore')):
            m['sources'][str(f.relative_to(ROOT))]=sha(f)
artifacts=['qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-'+arch for arch in ('x86_64','riscv64')]
artifacts += ['gpgpu-software-stack/gpgpu-ops/build/'+name for name in ('libgpgpu_ops.a','runtime-range-test','operator-vectors.bin','operator-vectors.json')]
for op in operators:artifacts.append('gpgpu-software-stack/gpgpu-ops/build/operators/'+op+'.bin')
for suffix in ('','-debug'):
    prefix='gpgpu-software-stack/gpgpu-accel/build/5a4/'
    artifacts += [prefix+'rootfs'+suffix+'.ext2',prefix+'module'+suffix+'/gpgpu_accel.ko']
    artifacts += [prefix+name+suffix for name in ('gpgpu-operators-test','gpgpu-contract-test','gpgpu-compute-test')]
    artifacts += ['linux-7.2/build-gpgpu-4b0'+suffix+'/'+name for name in ('.config','arch/x86/boot/bzImage')]
for rel in artifacts:m['artifacts'][rel]=sha(ROOT/rel)
(a.dest/'manifest.json').write_text(json.dumps(m,ensure_ascii=False,indent=2)+'\n')
(a.dest/'README.md').write_text(f'''# 阶段5A-4冻结证据

收尾日期2026-11-16。源码父提交/dirty快照、{len(m['sources'])}份代码配置、{len(m['artifacts'])}项产物和{len(names)}份日志/反汇编身份见[manifest](manifest.json)。以后commit不倒填本次HEAD。

- [host门禁](host.log)、[设备门禁](ops-device.log)：新增65次数值、18坏输入、7恢复和DIVU/REMU四输入，共94个叶输入；旧5A23单列通过，不混入新计数。
- [原129题](qtest.log)、[原host/布局](old-host.log)、[runtime](runtime.log)、[legacy构建](legacy-build.log)。
- [普通fast](guest-fast.log)、[普通builtin](guest-builtin.log)、[真实KASAN/lockdep fast](guest-debug.log)：14fixture、真实别名/共享权重/显式attention链，fast命中21、fallback0。
- [旧9契约与3基础算子/数学](guest-old.log)、[退出存活量归零](guest-resources.log)。
- [页末测试KeyError](device-first-failure.log)、[头搜索路径失败](host-first-failure.log)、[stdio声明失败](host-second-failure.log)、[沙箱0/17汇总](qtest-sandbox.log)：失败原文和成功结果分开。
- [普通部署](deploy.log)、[诊断部署](deploy-debug.log)、[QEMU构建](qemu-build.log)；每个算子的`.dis`和`.su`分别保存最终反汇编和静态栈。

二进制只保存hash、不放进Git；串口保留原始CRLF。旧5P/5A1/5A23日志与manifest不改。当前是连续FP32基线，不是量化/online attention/完整Qwen，也没有把QTest时延当模型吞吐。

详细实现/问题/操作入口见[实现记录](../../03-实现与复审/阶段5-算子与模型/阶段5A4实现记录.md)。
''')
print('5A4_EVIDENCE=PASS',len(m['sources']),len(m['artifacts']),len(names))
