#!/usr/bin/env python3
"""冻结5A-2/3已经实际运行的证据；只创建新目录，保留原始串口CRLF。

HEAD是测试时的父提交，dirty源码由独立SHA描述；以后commit不能倒填身份。
大二进制只保存路径/hash，不放入Git。脚本不是测试替代品，先严格检查门禁。
"""
import argparse
import hashlib
import json
import pathlib
import re
import shutil
import subprocess

ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--run',type=pathlib.Path,required=True)
p.add_argument('--dest',type=pathlib.Path,required=True)
a=p.parse_args()
names=['ops.log','qtest.log','qtest-sandbox-summary.log','device-v1-failure.log',
       'device-v2-failure.log','device-v3-failure.log','guest-fast.log',
       'guest-builtin.log','guest-debug.log','guest-contract.log','deploy.log',
       'deploy-debug.log','qemu-build.log','old-host.log','runtime.log',
       'toolchain.txt','math-stack.su','math.dis','vector-add.dis','gemm.dis']
for name in names:
    assert (a.run/name).is_file(),name
ops=(a.run/'ops.log').read_text()
assert '5A23_DEVICE=PASS' in ops and 'RV32_TOOLCHAIN_LOCK=PASS' in ops
patterns={'softfloat':r'^SOFTFLOAT .* PASS$', 'integer_groups':r'^INTEGER .*',
          'math':r'^MATH .*', 'three_way':r'^THREE_WAY .* PASS$',
          'replay':r'^REPLAY .* PASS$', 'validation':r'^VALIDATION .* PASS$',
          'identity':r'^IDENTITY .* PASS$'}
groups={key:len(re.findall(pattern,ops,re.M)) for key,pattern in patterns.items()}
assert groups==dict(softfloat=20,integer_groups=1,math=1,three_way=11,replay=15,validation=8,identity=1),groups
qtest=(a.run/'qtest.log').read_text()
for count in (17,14,49,35,6,8):assert f'{count}/{count} tests passed' in qtest
for name,backend in (('guest-fast.log',2),('guest-builtin.log',1),('guest-debug.log',2)):
    text=(a.run/name).read_bytes().decode(errors='replace').replace('\r','')
    assert '\n5A23_GUEST=PASS\n' in text and '\n5A23_GUEST_RESULT=0\n' in text
    assert f'5A23_BACKEND={backend}' in text
    assert len(re.findall(r'^5A23_CASE id=.* PASS$',text,re.M))==3
    assert not any(x in text for x in ('KASAN:','BUG:','WARNING:','Kernel panic'))
old=(a.run/'guest-contract.log').read_text().replace('\r','')
assert sorted(map(int,re.findall(r'^5A1_CASE (\d+) PASS$',old,re.M)))==list(range(9))
debug=ROOT/'linux-7.2/build-gpgpu-4b0-debug/.config'
assert all(x in debug.read_text() for x in ('CONFIG_KASAN=y','CONFIG_PROVE_LOCKING=y','CONFIG_LOCKDEP=y'))
a.dest.mkdir(parents=True,exist_ok=False)

def sha(path):
    # 按块读大QEMU/内核/镜像，冻结过程也不把全部二进制装进宿主RAM。
    h=hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda:f.read(1<<20),b''):h.update(block)
    return h.hexdigest()

m={'format':'gpgpu-5a23-evidence-v1','repositories':{},'sources':{},'artifacts':{},
   'evidence':{},'device_groups':groups,'official_and_previous_qtest':129,
   'note':'先跑最终门禁，再补生命周期注释并重建；最终二进制另跑完整新设备门禁和fast guest。未变更功能，不改历史manifest。'}
for name in names:
    shutil.copyfile(a.run/name,a.dest/name)
    m['evidence'][name]=sha(a.dest/name)
for name in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy'):
    repo=ROOT/name
    def git(*args):return subprocess.check_output(['git','-C',str(repo),*args]).decode()
    m['repositories'][name]={'head':git('rev-parse','HEAD').strip(),'dirty':git('status','--porcelain')}
    changed=set(git('diff','--name-only','-z').split('\0')+git('ls-files','--others','--exclude-standard','-z').split('\0'))
    for rel in sorted(changed):
        path=repo/rel
        if path.is_file() and '实验记录' not in rel and (path.suffix in ('.c','.h','.S','.ld','.py','.sh','.json') or path.name in ('Makefile','meson.build')):
            m['sources'][str(path.relative_to(ROOT))]=sha(path)
artifacts=['qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64',
           'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-riscv64',
           'gpgpu-software-stack/gpgpu-ops/build/gpgpu-compute-test']
for name in ('vector-add','gemm','math'):
    artifacts.append(f'gpgpu-software-stack/gpgpu-ops/build/rv32/{name}.bin')
for suffix in ('','-debug'):
    artifacts += [f'gpgpu-software-stack/gpgpu-accel/build/5a23/rootfs{suffix}.ext2',
                  f'gpgpu-software-stack/gpgpu-accel/build/5a23/module{suffix}/gpgpu_accel.ko',
                  f'gpgpu-software-stack/gpgpu-accel/build/5a23/gpgpu-contract-test{suffix}',
                  f'linux-7.2/build-gpgpu-4b0{suffix}/arch/x86/boot/bzImage',
                  f'linux-7.2/build-gpgpu-4b0{suffix}/.config']
for rel in artifacts:m['artifacts'][rel]=sha(ROOT/rel)
(a.dest/'manifest.json').write_text(json.dumps(m,ensure_ascii=False,indent=2)+'\n')
(a.dest/'README.md').write_text(f'''# 5A-2／5A-3冻结证据

源代码/产物/原始日志身份见[manifest](manifest.json)。{len(m['sources'])}份代码配置、{len(m['artifacts'])}项构建产物、{len(m['evidence'])}份日志/反汇编。

- [新增门禁](ops.log)：57组设备场景，其中整数一组含15个独立实际执行输入，共71个叶用例；工具链/契约/字节检查另计。
- [原129项QTest](qtest.log)：官方17/17，旧自有14/49/35/6/8全部通过。
- [普通fast guest](guest-fast.log)、[普通builtin guest](guest-builtin.log)、[实际KASAN/lockdep fast guest](guest-debug.log)：3个算子和数学程序经原runtime/fence完成；fast命中3/fallback1。
- [原9项契约](guest-contract.log)：在独立5A23新镜像回归，未覆写冻结5A1镜像。
- [NaN宿主断言](device-v1-failure.log)、[错误PTE测试](device-v2-failure.log)、[时钟暂停测试](device-v3-failure.log)、[沙箱0/17汇总](qtest-sandbox-summary.log)：失败原文不删除；后两类属于测试环境/构造问题。
- [普通部署](deploy.log)、[诊断部署](deploy-debug.log)、[QEMU构建](qemu-build.log)、[原host门禁](old-host.log)、[runtime门禁](runtime.log)。
- [工具链](toolchain.txt)、[栈报告](math-stack.su)、[数学反汇编](math.dis)、[vector反汇编](vector-add.dis)、[GEMM反汇编](gemm.dis)。

串口日志按原始字节保存，保留CRLF。HEAD为本次测试父提交、源码dirty SHA为实际工作身份，不在以后commit时倒填。生命周期注释后的最终二进制重新跑完整新增门禁与fast guest；builtin/诊断/旧129项的功能代码相同。

QTest时延包含协议往返；计数是本次有界执行的观察值，不能视为实际GPU吞吐或完整模型性能报告。完整问题解释和操作步骤见[实现记录](../../03-实现与复审/阶段5-算子与模型/阶段5A2-5A3实现记录.md)。
''')
print('5A23_EVIDENCE=PASS',len(m['sources']),len(m['artifacts']),len(m['evidence']))
