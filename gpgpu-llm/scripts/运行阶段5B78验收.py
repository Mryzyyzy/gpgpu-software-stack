#!/usr/bin/env python3
"""5B-7/8真实guest入口。保存原始CRLF、启动时身份及独立wait4峰值。
仅接受已知suite；超时/缺项/重复/数值失败绝不生成成功manifest，不覆盖旧日志。
性能与managed各自独立guest，避免把生命周期测试的builtin fallback混入模型统计。
"""
import argparse,hashlib,json,os,pathlib,re,selectors,subprocess,time,sys,datetime
ROOT=pathlib.Path(__file__).resolve().parents[3];STACK=ROOT/'gpgpu-software-stack';LLM=STACK/'gpgpu-llm';DEST=STACK/'gpgpu-accel/build/5b78'
def sha(p):
 h=hashlib.sha256()
 with p.open('rb') as f:
  for b in iter(lambda:f.read(4<<20),b''):h.update(b)
 return h.hexdigest()
def validate(text,suite,diagnostic):
 """先检查全局终态，再逐项核对唯一用例；禁止缺项、重复、串口回显混入。"""
 assert re.findall(r'^5B78_SUITE_RESULT=(\d+)$',text,re.M)==['0']
 for key in ('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes','userptr_ranges','userptr_pins','userptr_dma_maps','userptr_private_refs'):
  assert re.findall(r'^'+key+r' (\d+)$',text,re.M)==['0'],key
 for marker in ('BUG:','WARNING:','KASAN:','Kernel panic','possible circular locking','5B78_RECOVERY_FAIL'):
  assert marker not in text,marker
 assert not re.search(r'^(?:# )?5B78_DIAGNOSTIC_FAIL$',text,re.M)
 if diagnostic:assert len(re.findall(r'^(?:# )?5B78_DIAGNOSTIC=KASAN_LOCKDEP$',text,re.M))==1
 counts=re.findall(r'^5B78_COUNTS=0x([0-9a-fA-F]+),0x([0-9a-fA-F]+)$',text,re.M);assert len(counts)==1
 fast,fallback=(int(v,16) for v in counts[0])
 if suite=='recovery':
  expected=['invalid-token-shape','vram-exhaustion','drop-irq-poll','bad-descriptor','scheduler-timeout','pending-reset','pending-unbind','real-emfile','callback-after-kv','process-isolation','model-sigkill']
  rows=re.findall(r'^5B78_RECOVERY case=([a-z-]+) status=(\d+) poisoned=([01]) reopen=1 PASS$',text,re.M)
  assert [r[0] for r in rows]==expected,rows
  for name,status,poison in rows:
   failed=name in ('bad-descriptor','scheduler-timeout','pending-reset','pending-unbind','real-emfile','callback-after-kv')
   assert (int(status)!=0)==(failed or name in ('invalid-token-shape','vram-exhaustion'))
   assert (poison=='1')==failed
  assert re.findall(r'^5B78_STRESS round=(\d+) steps=8 resources_stable=1 PASS$',text,re.M)==list(map(str,range(16)))
  assert text.splitlines().count('5B78_RECOVERY_TOTAL=PASS cases=11 stress_rounds=16 stress_tokens=128')==1
  assert fast>0 and fallback==0
  return {'cases':11,'stress_rounds':16,'stress_tokens':128,'fast':fast,'fallback':fallback}
 if suite=='core-life':
  required=['3F engine保留/full清零/CONTENT_LOST/旧引用回收通过',
   '3F 页表部分分配失败回滚/丢IRQ/坏描述符/真实kernel预算超时通过',
   '复审 PRIME CPU接管严格晚于设备fence终态通过',
   '3F 64context/256mapping/128job背压及暂停调度后旧epoch全部终态通过',
   '3F SIGKILL后sync_file独立存活/在途任务停止/所有资源归零通过',
   '3F 64MiB真实页表预算耗尽/失败回滚/释放后全部归零通过',
   '3F pending拔除/保留VMA及dma-buf/错误fence/三个probe unwind/重新绑定通过',
   '复审 暂停调度时解绑/排队job错误终态/最后引用回收通过',
   '阶段 3F 生命周期/恢复/配额验收通过']
  assert all(text.splitlines().count(marker)==1 for marker in required)
  return {'core_lifecycle':True,'fast':fast,'fallback':fallback}
 # 原套件保留自己的严格计数，不以一条总PASS替代managed/旧链路覆盖。
 old=__import__('runpy').run_path(str(LLM/'scripts/运行阶段5B56验收.py'))
 legacy=text.replace('5B78_SUITE_RESULT','5B56_SUITE_RESULT').replace('5B78_COUNTS','5B56_COUNTS')
 legacy=legacy.replace('5B78_DIAGNOSTIC','5B56_DIAGNOSTIC')
 return old['validate'](legacy,'perf' if suite=='full' else 'life' if suite=='start-life' else suite,True if suite=='full' else diagnostic)
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--suite',choices=['recovery','core-life','full','managed','start-life','regression','tiny'],required=True);p.add_argument('--diagnostic',action='store_true');p.add_argument('--log',type=pathlib.Path,required=True);a=p.parse_args()
 attempt_path=a.log.with_suffix('.attempt.json')
 assert not a.log.exists() and not a.log.with_suffix('.json').exists() and not attempt_path.exists(),'不覆盖已有证据'
 lock=json.loads((LLM/'config/qwen-recovery-v1.json').read_text())
 assert lock['stress_rounds']==16 and lock['stress_tokens_per_round']==8
 assert lock['guest_timeout_seconds']==1800 and lock['full_guest_timeout_seconds']==7200
 fragment=json.loads((LLM/'build/5b56/fragment-v2/fragment.json').read_text());fp=LLM/'build/5b56/fragment-v2/fragment.bin';assert sha(fp)==fragment['fixture']['sha256']
 suffix='-debug' if a.diagnostic else '';name={'managed':'gpgpu-qwen-managed','recovery':'gpgpu-llm-recovery','full':'gpgpu-qwen-bench','core-life':'gpgpu-lifecycle-test','start-life':'gpgpu-prefetch-start-life','regression':'gpgpu-runtime-regression','tiny':'gpgpu-direct-tiny-test'}[a.suite]
 # 先核对完整部署，不能在构建尚未完成时占用run目录或使用旧根盘。
 for p in (DEST/f'{name}{suffix}',DEST/f'rootfs{suffix}.ext2',DEST/f'module{suffix}/gpgpu_accel.ko'):
  assert p.is_file(),f'请先完成部署：{p}'
 run_key=a.log.stem[:64]+'-'+hashlib.sha256(str(a.log.resolve()).encode()).hexdigest()[:12]
 disk=DEST/'runs'/run_key;disk.mkdir(parents=True,exist_ok=False)
 subprocess.run(['cp','--reflink=auto',str(DEST/f'rootfs{suffix}.ext2'),str(disk/'rootfs.ext2')],check=True)
 # 启动时保存真实ELF/内核/模块/根盘身份；新部署不改变本轮不可变根盘。
 paths=[DEST/f'{name}{suffix}',DEST/f'module{suffix}/gpgpu_accel.ko',disk/'rootfs.ext2',ROOT/f'linux-7.2/build-gpgpu-4b0{suffix}/arch/x86/boot/bzImage',ROOT/'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64']
 config=ROOT/f'linux-7.2/build-gpgpu-4b0{suffix}/.config'
 config_text=config.read_text()
 assert ('CONFIG_KASAN=y' in config_text)==a.diagnostic and ('CONFIG_LOCKDEP=y' in config_text)==a.diagnostic
 paths_config_sha=sha(config)
 artifacts={str(x.relative_to(ROOT)):{'bytes':x.stat().st_size,'sha256':sha(x)} for x in paths}
 command=('if grep -q \' kasan_report$\' /proc/kallsyms && grep -q \' lock_acquire$\' /proc/kallsyms; then echo 5B78_DIAGNOSTIC=KASAN_LOCKDEP; else echo 5B78_DIAGNOSTIC_FAIL; fi; ' if a.diagnostic else '')
 command+='mount -t debugfs none /sys/kernel/debug 2>/dev/null || true; modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm && '
 module=' private_migrate=1 migration_pages=64 migration_lru=1' if a.suite in ('managed','start-life','regression') else ''
 command+='insmod /gpgpu_accel.ko'+module+' && '
 if a.suite=='full':command+='mkdir -p /model && mount -o ro /dev/vdb /model && /gpgpu-qwen-bench /model --single'
 elif a.suite=='recovery':command+='/gpgpu-llm-recovery'
 elif a.suite=='core-life':command+='/gpgpu-lifecycle-test /dev/accel/accel0 /sys/kernel/debug/accel/0000:00:04.0/gpgpu'
 elif a.suite=='regression':command+='sh /5b78-regression.sh'
 elif a.suite=='tiny':command+='/gpgpu-direct-tiny-test'
 else:command+=f'/{name} /qwen-fragment.bin'
 command+='; rc=$?; echo 5B78_SUITE_RESULT=$rc; read base end flags < /sys/bus/pci/devices/0000:00:04.0/resource; echo 5B78_COUNTS=$(devmem $((base+0x8e0)) 32),$(devmem $((base+0x8e8)) 32); cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats; echo 5B78_INSPECTION_READY\n'
 cmd=[str(paths[-1]),'-accel','tcg,thread=multi','-M','q35,hpet=off','-global','q35-pcihost.pci-hole64-size=64G','-m','2G','-smp','2','-nographic','-monitor','none','-no-reboot','-snapshot','-kernel',str(paths[-2]),'-append','console=ttyS0 root=/dev/vda rw nokaslr','-drive',f'file={disk}/rootfs.ext2,format=raw,if=none,id=root','-device','virtio-blk-pci,drive=root']
 if a.suite=='full':cmd+=['-drive',f'file={STACK}/gpgpu-accel/build/5b34/model-mixed.ext2,format=raw,if=none,id=model,readonly=on','-device','virtio-blk-pci,drive=model,addr=05.0']
 cmd+=['-device','gpgpu,addr=04.0,vram_size='+('4G' if a.suite=='full' else '64M')+',experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on,experimental-vram=on,experimental-kernel-abi=on,compute-backend=fast,compute-native-rne=on']
 model_identity=None
 if a.suite=='full':
  sys.path.insert(0,str(LLM/'tools'));from qwen_verify_image import verify
  model_identity=verify(STACK/'gpgpu-accel/build/5b34/model-mixed.ext2')
 timeout=lock['full_guest_timeout_seconds'] if a.suite=='full' else lock['guest_timeout_seconds']
 source_identity={str(x.relative_to(STACK)):sha(x) for folder in ['gpgpu-accel','gpgpu-runtime','gpgpu-ops','gpgpu-llm','include'] for x in (STACK/folder).rglob('*') if x.is_file() and 'build' not in x.relative_to(STACK).parts and '__pycache__' not in x.parts and (x.suffix in ('.c','.h','.py','.sh','.json') or x.name=='Makefile')}
 # 设备源码也在启动前拍SHA，不能只保存软件栈或后来回填dirty HEAD。
 device_source_identity={str(p.relative_to(ROOT)):sha(p) for p in (ROOT/'qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu').iterdir() if p.is_file() and p.suffix in ('.c','.h')}
 identity={'uname':list(os.uname()),'affinity':sorted(os.sched_getaffinity(0)),'host_cpu':next(x.split(':',1)[1].strip() for x in pathlib.Path('/proc/cpuinfo').read_text().splitlines() if x.startswith('model name')),'qemu_version':subprocess.check_output([str(paths[-1]),'--version'],text=True).strip(),'guest_vcpu':2,'guest_application_threads':2 if a.suite=='recovery' else 1,'guest_application_processes_peak':2 if a.suite in ('recovery','core-life') else 1,'device_numeric_execution_threads':1,'guest_ram_bytes':2<<30,'host_load_start':list(os.getloadavg()),'acceleration':'explicit tcg,thread=multi; KVM presence is recorded separately','kvm_available':pathlib.Path('/dev/kvm').exists()}
 started=time.monotonic();login=armed=sent=ready=False;tail=b'';usage=None;peak_threads=0
 a.log.parent.mkdir(parents=True,exist_ok=True)
 attempt={'format':'gpgpu-5b78-attempt-v1','created_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),'suite':a.suite,'diagnostic':a.diagnostic,'command':cmd,'artifacts':artifacts,'source_identity':source_identity,'device_source_identity':device_source_identity,'identity':identity,'model_identity':model_identity,'kernel_config_sha256':paths_config_sha,'timeout_seconds':timeout,'lock_sha256':sha(LLM/'config/qwen-recovery-v1.json')}
 attempt_path.write_text(json.dumps(attempt,ensure_ascii=False,indent=2)+'\n')
 with a.log.open('xb') as capture:
  proc=subprocess.Popen(cmd,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT)
  sel=selectors.DefaultSelector();sel.register(proc.stdout,selectors.EVENT_READ)
  try:
   while time.monotonic()-started<timeout:
    try:peak_threads=max(peak_threads,len(list(pathlib.Path(f'/proc/{proc.pid}/task').iterdir())))
    except FileNotFoundError:pass
    for key,_ in sel.select(1):
     b=os.read(key.fd,65536)
     if not b:continue
     capture.write(b);capture.flush();tail=(tail+b)[-65536:]
     if not login and b'buildroot login:' in tail:proc.stdin.write(b'root\n');proc.stdin.flush();login=True;tail=b''
     elif login and not armed and b'# ' in tail:
      # 独立短握手关闭输入回显，避免shell命令里的else/标记污染真实输出。
      proc.stdin.write(b'stty -echo && echo 5B78_ECHO_OFF\n');proc.stdin.flush();armed=True;tail=b''
     elif armed and not sent and re.search(rb'\n5B78_ECHO_OFF\r?\n',tail):
      proc.stdin.write(command.encode());proc.stdin.flush();sent=True;tail=b''
     elif sent and not ready and re.search(rb'\n5B78_INSPECTION_READY\r?\n',tail):ready=True;proc.stdin.write(b'poweroff -f\n');proc.stdin.flush()
    finished,status,usage_now=os.wait4(proc.pid,os.WNOHANG)
    if finished:
     usage=usage_now;proc.returncode=os.waitstatus_to_exitcode(status);rest=proc.stdout.read();capture.write(rest);break
   else:raise RuntimeError('冻结总体验收预算耗尽')
   assert proc.returncode==0 and ready and usage is not None
  finally:
   # 错误/预算耗尽也要回收自己启动的VM，否则遗留进程会继续持镜像锁。
   # 数学step本身有上界；即使退出异常也不能无限等SIGTERM。
   if proc.returncode is None:
    proc.terminate()
    try:proc.wait(timeout=10)
    except subprocess.TimeoutExpired:proc.kill();proc.wait(timeout=10)
   sel.close();proc.stdout.close();proc.stdin.close();capture.flush()
   attempt.update(exit_code=proc.returncode,inspection_ready=ready,seconds=time.monotonic()-started,log_sha256=sha(a.log),error=str(sys.exc_info()[1]) if sys.exc_info()[1] else None)
   attempt_path.write_text(json.dumps(attempt,ensure_ascii=False,indent=2)+'\n')
 text=a.log.read_bytes().decode(errors='replace').replace('\r','')
 try:result=validate(text,a.suite,a.diagnostic)
 except Exception as error:
  attempt['validation_error']=str(error) or type(error).__name__;attempt_path.write_text(json.dumps(attempt,ensure_ascii=False,indent=2)+'\n');raise
 result.update(device_source_identity=device_source_identity,kernel_config_sha256=paths_config_sha,source_identity=source_identity,model_identity=model_identity,identity=identity,suite=a.suite,diagnostic=a.diagnostic,seconds=time.monotonic()-started,host_maxrss_kib=usage.ru_maxrss,host_user_seconds=usage.ru_utime,host_system_seconds=usage.ru_stime,host_peak_threads=peak_threads,command=cmd,artifacts=artifacts,log_sha256=sha(a.log),lock_sha256=sha(LLM/'config/qwen-recovery-v1.json'))
 a.log.with_suffix('.json').write_text(json.dumps(result,ensure_ascii=False,indent=2)+'\n');print('5B78_RUNNER=PASS',a.suite,'diagnostic='+str(a.diagnostic),'seconds='+str(result['seconds']),'manifest='+str(a.log.with_suffix('.json')),flush=True)
if __name__=='__main__':main()
