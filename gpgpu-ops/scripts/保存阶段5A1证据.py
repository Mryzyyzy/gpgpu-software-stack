#!/usr/bin/env python3
"""只冻结本轮5A-1已运行的日志和身份；目的目录必须不存在，历史证据不回写。"""
import argparse,hashlib,json,pathlib,shutil,subprocess
ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser();p.add_argument('--run',type=pathlib.Path,required=True);p.add_argument('--dest',type=pathlib.Path,required=True);a=p.parse_args()
# 工作日志名由部署/本次验收产生。更换运行目录时仍须提供明确完整集合。
files={'ops-final-check.log':'ops.log','ops-check.log':'ops-device.log','guest-current.log':'guest.log',
       'guest-debug-current.log':'guest-debug.log','guest-no-cap.log':'guest-no-cap.log','probe-16g.log':'probe-16g.log',
       'qtest-current.log':'qtest.log','old-host.log':'old-host.log','runtime.log':'runtime.log',
       'runtime-legacy.log':'legacy-build.log','module-nohmm.log':'nohmm-build.log',
       'qemu-build.log':'qemu-build.log','qemu.log':'first-property-build-failure.log',
       'deploy-current.log':'deploy.log','deploy-debug-current.log':'deploy-debug.log'}
for src,dst in files.items():
    f=a.run/src;assert f.is_file(),src
    if dst in ('guest.log','guest-debug.log'):
        t=f.read_text().replace('\r','')
        assert t.count('\n5A1_GUEST=PASS\n')==1 and t.count('\n5A1_GUEST_RESULT=0\n')==1
        for i in range(9):assert t.count(f'\n5A1_CASE {i} PASS\n')==1
        assert not any(x in t for x in ('KASAN:','BUG:','WARNING:','Kernel panic'))
a.dest.mkdir(parents=True,exist_ok=False)
def sha(path):return hashlib.sha256(path.read_bytes()).hexdigest()
m={'repositories':{},'sources':{},'artifacts':{},'evidence':{}}
for src,dst in files.items():
    shutil.copyfile(a.run/src,a.dest/dst);m['evidence'][dst]=sha(a.dest/dst)
for name in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy'):
    repo=ROOT/name
    git=lambda *args:subprocess.check_output(['git','-C',str(repo),*args]).decode()
    m['repositories'][name]={'head':git('rev-parse','HEAD').strip(),'dirty':git('status','--porcelain')}
    paths=set(git('diff','--name-only','-z').split('\0')+git('ls-files','--others','--exclude-standard','-z').split('\0'))
    for rel in paths:
        f=repo/rel
        if f.is_file() and (f.suffix in ('.c','.h','.py','.sh','.json') or f.name=='Makefile') and '实验记录' not in rel:
            m['sources'][str(f.relative_to(ROOT))]=sha(f)
for rel in ('qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64','qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-riscv64',
            'gpgpu-software-stack/gpgpu-accel/build/5a1/module/gpgpu_accel.ko',
            'gpgpu-software-stack/gpgpu-accel/build/5a1/module-debug/gpgpu_accel.ko',
            'gpgpu-software-stack/gpgpu-accel/build/5a1/module-nohmm/gpgpu_accel.ko',
            'gpgpu-software-stack/gpgpu-ops/build/gpgpu-contract-test',
            'gpgpu-software-stack/gpgpu-ops/build/contract-test',
            'gpgpu-software-stack/gpgpu-ops/build/demo-add1.bin',
            'gpgpu-software-stack/gpgpu-accel/build/5a1/rootfs.ext2',
            'gpgpu-software-stack/gpgpu-accel/build/5a1/rootfs-debug.ext2'):
    f=ROOT/rel;assert f.is_file(),rel;m['artifacts'][rel]=sha(f)
(a.dest/'manifest.json').write_text(json.dumps(m,ensure_ascii=False,indent=2)+'\n')
print('5A1_FREEZE',len(m['sources']),'sources',len(m['artifacts']),'artifacts',len(m['evidence']),'logs')
