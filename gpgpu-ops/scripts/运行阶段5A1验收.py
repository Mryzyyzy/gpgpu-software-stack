#!/usr/bin/env python3
"""host：5A-1真实guest：能力查询、合法包与九项执行/错误测试。"""
import argparse,os,pathlib,selectors,subprocess,time
ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser();p.add_argument('--no-contract',action='store_true');p.add_argument('--zero-fail-after',type=int,default=-1);p.add_argument('--legacy',action='store_true');p.add_argument('--size',default=os.environ.get('VRAM_SIZE','8G'));p.add_argument('--diagnostic',action='store_true');p.add_argument('--log',type=pathlib.Path,required=True);p.add_argument('--command',default='modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm && insmod /gpgpu_accel.ko && /gpgpu-contract-test');a=p.parse_args()
build='build-gpgpu-4b0'+('-debug' if a.diagnostic else '')
image=ROOT/('gpgpu-software-stack/gpgpu-accel/build/5a1/rootfs'+('-debug' if a.diagnostic else '')+'.ext2')
cmd=[str(ROOT/'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64'),'-M','q35,hpet=off',
     '-global','q35-pcihost.pci-hole64-size=64G','-m','2G','-smp','2','-nographic','-monitor','none','-no-reboot','-snapshot',
     '-kernel',str(ROOT/f'linux-7.2/{build}/arch/x86/boot/bzImage'),'-append','console=ttyS0 root=/dev/vda rw nokaslr',
     '-drive',f'file={image},format=raw,if=none,id=rootfs','-device','virtio-blk-pci,drive=rootfs',
     '-device',f'gpgpu,addr=04.0,vram_size={a.size},experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on,experimental-vram=on,experimental-kernel-abi=on']
if a.legacy:
 cmd[-1]=cmd[-1].replace(',experimental-vram=on','')
else:
 cmd[-1]+=f',x-vram-zero-fail-after={a.zero_fail_after}'
if a.no_contract:
 cmd[-1]=cmd[-1].replace(',experimental-kernel-abi=on','')
a.log.parent.mkdir(parents=True,exist_ok=True)
# 不覆写历史日志：每次运行由调用者指定新的路径。
with a.log.open('xb') as log:
 proc=subprocess.Popen(cmd,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env={**os.environ,'TMPDIR':'/tmp/'})
 sel=selectors.DefaultSelector();sel.register(proc.stdout,selectors.EVENT_READ)
 tail=b'';login=False;sent=False;start=time.monotonic()
 try:
  while time.monotonic()-start<900:
   for key,_ in sel.select(1):
    chunk=os.read(key.fileobj.fileno(),65536)
    if not chunk:sel.unregister(key.fileobj);continue
    log.write(chunk);log.flush();tail=(tail+chunk)[-1048576:]
    if not login and b'buildroot login:' in tail:
     proc.stdin.write(b'root\n');proc.stdin.flush();login=True;tail=b''
    elif login and not sent and b'# ' in tail:
     command='mount -t debugfs none /sys/kernel/debug 2>/dev/null || true; lspci -vv -s 00:04.0; cat /sys/bus/pci/devices/0000:00:04.0/resource; '+a.command+'; rc=$?; echo 5A1_GUEST_RESULT=$rc; poweroff -f\n'
     proc.stdin.write(command.encode());proc.stdin.flush();sent=True;tail=b''
   if proc.poll() is not None:break
  else:raise RuntimeError('guest timeout')
  text=a.log.read_bytes().decode(errors='replace').replace('\r','')
  assert proc.returncode==0,proc.returncode
  assert '\n5A1_GUEST_RESULT=0\n' in text,'缺少成功退出标记'
  assert not any(x in text for x in ('BUG:','WARNING:','KASAN:','Kernel panic','possible circular locking')),'内核告警'
  if a.command.endswith('/gpgpu-contract-test'):
   import re
   assert '\n5A1_GUEST=PASS\n' in text
   assert sorted(map(int,re.findall(r'^5A1_CASE ([0-9]+) PASS$',text,re.M)))==list(range(9))
  print(f'5A1_GUEST size={a.size} diagnostic={a.diagnostic} PASS')
 finally:
  if proc.poll() is None:proc.terminate();proc.wait(timeout=10)
