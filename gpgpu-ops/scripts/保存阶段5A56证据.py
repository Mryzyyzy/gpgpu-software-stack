#!/usr/bin/env python3
"""冻结已运行的5A-5/6证据，不运行测试、不倒填未来commit。
先验证完整门禁和三轮样本，再创建新目录；CRLF逐字节复制。
"""
import argparse,hashlib,json,pathlib,re,shutil,subprocess
ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--run',type=pathlib.Path,required=True)
p.add_argument('--dest',type=pathlib.Path,required=True)
a=p.parse_args()
names=['host.log','ops-device.log','qtest.log','qtest-sandbox.log','runtime.log','old-host.log','legacy-build.log',
       'guest-fast.log','guest-builtin.log','guest-debug.log','guest-large.log','guest-old.log',
       'deploy.log','deploy-debug.log','qemu-build.log','build-first-failure.log','oracle-first-failure.log','benchmark.json']
for name in names:assert (a.run/name).is_file(),name
text=(a.run/'ops-device.log').read_text()
groups={key:len(re.findall(r'^5A56_'+key+r' ',text,re.M)) for key in ('NUMERIC','REJECT','REPLAY','LIFETIME')}
assert groups==dict(NUMERIC=120,REJECT=14,REPLAY=4,LIFETIME=16),groups
assert '5A56_DEVICE=PASS' in text and '5A4_DEVICE=PASS' in text and '5A23_DEVICE=PASS' in text
host=(a.run/'host.log').read_text()
assert all(x in host for x in ('5A56_CODEC=PASS 67212','5A56_PLAN=PASS','5A56_RV32=PASS','5A4_RUNTIME_RANGE=PASS'))
for n in (17,14,49,35,6,8):assert f'{n}/{n} tests passed' in (a.run/'qtest.log').read_text()
live=('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes')
for name,backend in [('guest-fast.log',2),('guest-builtin.log',1),('guest-debug.log',2),('guest-large.log',2)]:
    log=(a.run/name).read_text();assert '5A56_GUEST=PASS' in log and '5A56_GUEST_RESULT=0' in log
    assert f'5A56_BACKEND={backend}' in log
    assert not any(x in log for x in ('BUG:','WARNING:','KASAN:','Kernel panic','possible circular locking'))
    if name!='guest-large.log':
        assert len(re.findall(r'^5A56_FIXTURE ',log,re.M))==30
        assert len(re.findall(r'^5A56_TILE_TAIL ',log,re.M))==2
        assert len(re.findall(r'^5A56_BENCH ',log,re.M))==72
    counts=re.search(r'^5A56_COUNTS=(0x\w+),(0x\w+)',log,re.M)
    assert counts and tuple(int(x,16) for x in counts.groups())==((645,0) if name=='guest-large.log' else (467,0) if backend==2 else (0,0))
    for key in live:assert re.search(r'^'+key+r' 0$',log,re.M),key
old=(a.run/'guest-old.log').read_text()
assert all(x in old for x in ('5A1_GUEST=PASS','5A23_GUEST=PASS','5A4_GUEST=PASS','5A56_GUEST_RESULT=0'))
bench=json.loads((a.run/'benchmark.json').read_text());assert len(bench['records'])==217
config=ROOT/'linux-7.2/build-gpgpu-4b0-debug/.config'
assert all(x in config.read_text() for x in ('CONFIG_KASAN=y','CONFIG_PROVE_LOCKING=y','CONFIG_LOCKDEP=y'))
def sha(path):
    h=hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda:f.read(1<<20),b''):h.update(block)
    return h.hexdigest()
a.dest.mkdir(parents=True,exist_ok=False)
m={'format':'gpgpu-5a56-evidence-v1','date':'2026-11-16','repositories':{},'sources':{},'artifacts':{},'evidence':{},'groups':groups,'old_qtest':129,'resource_zero':list(live)}
for name in names:
    shutil.copyfile(a.run/name,a.dest/name);m['evidence'][name]=sha(a.dest/name)
for op in ('qmat','online','gate','silu','multiply'):
    folder=ROOT/'gpgpu-software-stack/gpgpu-ops/build/stream'
    for ext,source in [('dis',op+'.dis'),('su',op+'.elf-stream-v1.su')]:
        name=op+'.'+ext;shutil.copyfile(folder/source,a.dest/name);m['evidence'][name]=sha(a.dest/name)
for repo_name in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy'):
    repo=ROOT/repo_name
    def git(*args):return subprocess.check_output(['git','-C',str(repo),*args]).decode()
    m['repositories'][repo_name]={'parent_head':git('rev-parse','HEAD').strip(),'dirty':git('status','--porcelain')}
    paths=set(git('diff','--name-only','-z').split('\0')+git('ls-files','--others','--exclude-standard','-z').split('\0'))
    for rel in sorted(paths):
        f=repo/rel
        if f.is_file() and '实验记录' not in rel:m['sources'][str(f.relative_to(ROOT))]=sha(f)
artifacts=['qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-'+arch for arch in ('x86_64','riscv64')]
artifacts += ['gpgpu-software-stack/gpgpu-ops/build/'+name for name in ('libgpgpu_ops.a','stream-plan-test','runtime-range-test','stream-vectors.bin','stream-vectors.json','stream/manifest.json')]
for op in ('qmat','online','gate','silu','multiply'):artifacts.append('gpgpu-software-stack/gpgpu-ops/build/stream/'+op+'.bin')
for suffix in ('','-debug'):
    prefix='gpgpu-software-stack/gpgpu-accel/build/5a56/'
    artifacts += [prefix+'rootfs'+suffix+'.ext2',prefix+'module'+suffix+'/gpgpu_accel.ko']
    artifacts += [prefix+name+suffix for name in ('gpgpu-stream-test','gpgpu-operators-test','gpgpu-contract-test','gpgpu-compute-test')]
    artifacts += ['linux-7.2/build-gpgpu-4b0'+suffix+'/'+name for name in ('.config','arch/x86/boot/bzImage')]
for rel in artifacts:m['artifacts'][rel]=sha(ROOT/rel)
(a.dest/'manifest.json').write_text(json.dumps(m,ensure_ascii=False,indent=2)+'\n')
(a.dest/'README.md').write_text('''# 阶段5A-5/6冻结证据

2026-11-16。父HEAD与dirty源码身份、产物/证据hash见[manifest](manifest.json)。以后commit不倒填本次HEAD；旧5P/5A1/5A23/5A4证据不变。

- [host](host.log)：67,212 codec检查、固定字节/RNE/非法资产和tile/生命期规划。
- [设备](ops-device.log)：新120数值、14拒绝、4非幂等恢复、16生命周期测试；旧5A23/5A4也通过。原[129题](qtest.log)单列。
- [普通fast](guest-fast.log)、[普通builtin](guest-builtin.log)、[实际KASAN/lockdep fast](guest-debug.log)：各30fixture、2三重尾块、72个三轮bench样本。fast各命中467、fallback0；退出存活资源归零。
- [64MiB大权重](guest-large.log)：W=67,141,636B、645 dispatch，VRAM工作区峰值155,648B；没有把完整权重展开为FP32设备副本。
- [217条原始JSON及汇总](benchmark.json)：普通/诊断分组，不把缺测时间补0，不丢较慢轮次。
- [旧guest](guest-old.log)、[原host布局/脚本](old-host.log)、[runtime](runtime.log)、[legacy构建](legacy-build.log)。
- [编译宏冲突](build-first-failure.log)、[oracle大数精度问题](oracle-first-failure.log)、[沙箱启动失败](qtest-sandbox.log)保留失败原文，成功日志单独存放。
- 普通/诊断部署和QEMU构建日志、五个新算子反汇编/静态栈报告均在同目录。二进制只存hash。

详见[实现、调试与负结果](../../03-实现与复审/阶段5-算子与模型/阶段5A5-5A6实现记录.md)和[契约](../../02-接口协议/gpgpu-stream-v1.md)。这是算子与有界执行门禁，未声称tiny transformer/真实Qwen已运行。
''')
print('5A56_EVIDENCE=PASS',len(m['sources']),len(m['artifacts']),len(m['evidence']))
