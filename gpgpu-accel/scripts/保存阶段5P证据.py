#!/usr/bin/env python3
"""冻结完成后的5P日志/代码与产物身份；不修改运行日志或历史manifest。"""
import argparse,hashlib,json,pathlib,re,subprocess,shutil
ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser();p.add_argument('--run',type=pathlib.Path,required=True);p.add_argument('--dest',type=pathlib.Path,required=True);a=p.parse_args()
run=a.run.resolve();dest=a.dest.resolve()
# 先确认必须存在的测试集合，不能仅依赖调用者传入一个目录。
required=['host.log','runtime.log','legacy-build.log','nohmm-build.log','qtest.log',
          'deploy.log','deploy-debug.log','device-1.log','device-2.log','device-3.log',
          'guest-64M.log','guest-1G.log','guest-8G.log','guest-16G.log','guest-debug.log',
          'guest-zero-failure.log','guest-unbind.log','guest-old-private.log','guest-high-private.log']
for name in required:
    f=run/name;assert f.is_file(),name
    text=f.read_text(errors='replace').replace('\r','')
    if name.startswith('guest-'):
        assert text.count('\n5P_GUEST_RESULT=0\n')==1,name
        assert not re.search(r'(KASAN:|BUG:|WARNING:|Kernel panic)',text),name
    if name.startswith('device-'):assert text.count('5P_DEVICE=PASS')==1,name
q=(run/'qtest.log').read_text()
for marker in ('17/17','14/14','49/49','35/35','6/6','8/8'):assert marker in q,marker
dest.mkdir(parents=True,exist_ok=False)
def sha(p):
    h=hashlib.sha256()
    with p.open('rb') as f:
        while chunk:=f.read(1024*1024):h.update(chunk)
    return h.hexdigest()
manifest={'repositories':{},'sources':{},'artifacts':{},'evidence':{}}
for name in required:
    shutil.copyfile(run/name,dest/name);manifest['evidence'][name]=sha(dest/name)
for name in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy'):
    repo=ROOT/name
    git=lambda *x:subprocess.check_output(['git','-C',str(repo),*x])
    manifest['repositories'][name]={'head':git('rev-parse','HEAD').decode().strip(),'dirty':git('status','--porcelain').decode()}
    # 只冻结代码/构建入口；文档可在本次验收后补结果，避免倒填历史hash。
    for rel in git('ls-files','-co','--exclude-standard','-z').decode().split('\0'):
        f=repo/rel
        if f.is_file() and (f.suffix in ('.c','.h','.py','.sh') or f.name in ('Makefile','meson.build')):
            if ('gpgpu' in rel or '5P' in rel) and '/实验记录/' not in rel:
                manifest['sources'][str(f.relative_to(ROOT))]=sha(f)
for rel in ('qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64',
            'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-riscv64',
            'gpgpu-software-stack/gpgpu-accel/build/5p/module/gpgpu_accel.ko',
            'gpgpu-software-stack/gpgpu-accel/build/5p/module-debug/gpgpu_accel.ko',
            'gpgpu-software-stack/gpgpu-accel/build/5p/module-nohmm/gpgpu_accel.ko',
            'gpgpu-software-stack/gpgpu-accel/build/5p/gpgpu-vram-test',
            'gpgpu-software-stack/gpgpu-accel/build/5p/rootfs.ext2',
            'gpgpu-software-stack/gpgpu-accel/build/5p/rootfs-debug.ext2'):
    f=ROOT/rel;assert f.is_file(),rel;manifest['artifacts'][rel]=sha(f)
(dest/'manifest.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
print('5P_FREEZE',len(manifest['sources']),'sources',len(manifest['artifacts']),'artifacts',len(required),'logs')
