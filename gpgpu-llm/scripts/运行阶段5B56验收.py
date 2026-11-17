#!/usr/bin/env python3
"""5B-5/6真实guest入口。保存原始CRLF、启动时身份及独立wait4峰值。
仅接受已知suite；超时/缺项/重复/数值失败绝不生成成功manifest，不覆盖旧日志。
性能与managed各自独立guest，避免把生命周期测试的builtin fallback混入模型统计。
"""
import argparse,hashlib,json,os,pathlib,re,selectors,subprocess,tempfile,time,sys,datetime
ROOT=pathlib.Path(__file__).resolve().parents[3];STACK=ROOT/'gpgpu-software-stack';LLM=STACK/'gpgpu-llm';DEST=STACK/'gpgpu-accel/build/5b56'
def sha(p):
 h=hashlib.sha256()
 with p.open('rb') as f:
  for b in iter(lambda:f.read(4<<20),b''):h.update(b)
 return h.hexdigest()
def validate(text,suite,diagnostic):
 assert re.findall(r'^5B56_SUITE_RESULT=(\d+)$',text,re.M)==['0']
 for key in ('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes','userptr_ranges','userptr_pins','userptr_dma_maps','userptr_private_refs'):
  assert re.findall(r'^'+key+r' (\d+)$',text,re.M)==['0'],key
 assert not any(x in text for x in ('BUG:','WARNING:','KASAN:','Kernel panic','possible circular locking','5B56_MANAGED_FAIL','5B34 FAIL','5B34 STATUS'))
 assert not re.search(r'^5B56_DIAGNOSTIC_FAIL$',text,re.M)
 counts=re.findall(r'^5B56_COUNTS=0x([0-9a-fA-F]+),0x([0-9a-fA-F]+)$',text,re.M);assert len(counts)==1
 fast,fallback=(int(v,16) for v in counts[0])
 if suite=='managed':
  rows=re.findall(r'^5B56_MANAGED mode=(\d+) m=(\d+) faults=(\d+) prepared=(\d+) prep_ns=(\d+) private_ptes=(\d+) setup_ns=(\d+) elapsed_ns=(\d+) cpu_ns=(\d+) h2d=(\d+) d2h=(\d+) peak_pin=(\d+)(?: retries=(\d+))? PASS$',text,re.M)
  assert len(rows)==6 and [int(r[0]) for r in rows]==list(range(6))
  r=[[int(v) if v else 0 for v in x] for x in rows];cold=r[0][2];assert cold>=16
  assert r[3][2]*2<=cold and r[4][2]*2<=cold
  assert r[3][3]==r[4][3]==46
  assert all(r[i][5]>0 and r[i][10]>0 for i in (1,2,4))
  assert re.findall(r'^5B56_CROSS_JOB faults=(\d+) PASS$',text,re.M) and '5B56_MANAGED_TOTAL=PASS modes=6 cross_job=1 real_projection=layer0.Q_pre_bias pages=46' in text
  assert (fast,fallback)==(7,0),(fast,fallback)
  assert re.findall(r'^fast_macs (\d+)$',text,re.M)==['559104'],'六次M2加一次M1的真实QMAT工作量'
  return {'rows':r,'fast':fast,'fallback':fallback}
 if suite=='perf':
  # 更详细CSV/数值门禁由同目录性能汇总器再次验证；这里先拒绝漏轮次。
  rounds=1 if diagnostic else 6
  rows=re.findall(r'^5B56_ROUND round=(\d+) strategy=(snapshot|direct) tokens=([0-9,]+) PASS$',text,re.M)
  order=['direct'] if diagnostic else ['snapshot','direct','direct','snapshot','snapshot','direct']
  assert len(rows)==rounds and [(int(i),s) for i,s,_ in rows]==list(enumerate(order))
  lock=json.loads((LLM/'config/qwen-full-v1.json').read_text());expected=lock['profiles']['mixed']['reference']['cases'][0]['generated']
  assert all(list(map(int,t.split(',')))==expected for _,_,t in rows)
  assert len(re.findall(r'^5B34_LOGITS .* PASS$',text,re.M))==8*rounds
  assert (fast,fallback)==(20824*rounds,0)
  assert re.findall(r'^5B56_BENCH_TOTAL=PASS rounds=(\d+) resources_zero=1$',text,re.M)==[str(rounds)]
  return {'rounds':rounds,'fast':fast,'fallback':fallback}
 if suite=='tiny':
  assert text.splitlines().count('5A78_GUEST=PASS')==1
  assert re.findall(r'^5B56_DIRECT_TINY=PASS models=(\d+)$',text,re.M) and fast==5499 and fallback==0
  return {'fast':fast,'fallback':fallback}
 if suite=='regression':
  for marker in ('4A3_TOTAL=11 PASS','4A4_TOTAL=21 PASS','4A5_TOTAL=20 PASS','4A6_LIFE_TOTAL=17 PASS','4B56_LIFE_TOTAL=7 PASS','5B56_REGRESSION_TOTAL=PASS'):
   assert text.splitlines().count(marker)==1,marker
  return {'fast':fast,'fallback':fallback}
 assert suite=='life' and '5B56_START_LIFE_TOTAL=PASS cases=10' in text
 assert re.findall(r'^5B56_START_LIFE private=([01]) action=([0-3]) PASS$',text,re.M)==[(str(i),str(j)) for i in range(2) for j in range(4)]
 assert re.findall(r'^5B56_START_TIMEOUT private=([01]) pages=1 PASS$',text,re.M)==['0','1']
 assert (fast,fallback)==(0,0),'取消/准备超时任务不得发布COMPUTE'
 return {'fast':fast,'fallback':fallback}
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--suite',choices=['managed','perf','life','regression','tiny'],required=True);p.add_argument('--diagnostic',action='store_true');p.add_argument('--log',type=pathlib.Path,required=True);a=p.parse_args()
 attempt_path=a.log.with_suffix('.attempt.json')
 assert not a.log.exists() and not a.log.with_suffix('.json').exists() and not attempt_path.exists(),'不覆盖已有证据'
 lock=json.loads((LLM/'config/qwen-performance-managed-v2.json').read_text())
 fragment=json.loads((LLM/'build/5b56/fragment-v2/fragment.json').read_text());fp=LLM/'build/5b56/fragment-v2/fragment.bin';assert sha(fp)==fragment['fixture']['sha256']
 suffix='-debug' if a.diagnostic else '';name={'managed':'gpgpu-qwen-managed','perf':'gpgpu-qwen-bench','life':'gpgpu-prefetch-start-life','regression':'gpgpu-runtime-regression','tiny':'gpgpu-direct-tiny-test'}[a.suite]
 assert (DEST/f'{name}{suffix}').exists()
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
 command=('if grep -q \' kasan_report$\' /proc/kallsyms && grep -q \' lock_acquire$\' /proc/kallsyms; then echo 5B56_DIAGNOSTIC=KASAN_LOCKDEP; else echo 5B56_DIAGNOSTIC_FAIL; fi; ' if a.diagnostic else '')
 command+='mount -t debugfs none /sys/kernel/debug 2>/dev/null || true; modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm && '
 module=' private_migrate=1 migration_pages=64 migration_lru=1' if a.suite in ('managed','life','regression') else ''
 command+='insmod /gpgpu_accel.ko'+module+' && '
 if a.suite=='perf':command+='mkdir -p /model && mount -o ro /dev/vdb /model && /gpgpu-qwen-bench /model'+(' --diagnostic' if a.diagnostic else '')
 elif a.suite=='regression':command+='sh /5b56-regression.sh'
 elif a.suite=='tiny':command+='/gpgpu-direct-tiny-test'
 else:command+=f'/{name} /qwen-fragment.bin'
 command+='; rc=$?; echo 5B56_SUITE_RESULT=$rc; read base end flags < /sys/bus/pci/devices/0000:00:04.0/resource; echo 5B56_COUNTS=$(devmem $((base+0x8e0)) 32),$(devmem $((base+0x8e8)) 32); cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats; echo 5B56_INSPECTION_READY\n'
 cmd=[str(paths[-1]),'-accel','tcg,thread=multi','-M','q35,hpet=off','-global','q35-pcihost.pci-hole64-size=64G','-m','2G','-smp','2','-nographic','-monitor','none','-no-reboot','-snapshot','-kernel',str(paths[-2]),'-append','console=ttyS0 root=/dev/vda rw nokaslr','-drive',f'file={disk}/rootfs.ext2,format=raw,if=none,id=root','-device','virtio-blk-pci,drive=root']
 if a.suite=='perf':cmd+=['-drive',f'file={STACK}/gpgpu-accel/build/5b34/model-mixed.ext2,format=raw,if=none,id=model,readonly=on','-device','virtio-blk-pci,drive=model,addr=05.0']
 cmd+=['-device','gpgpu,addr=04.0,vram_size='+('4G' if a.suite=='perf' else '64M')+',experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on,experimental-vram=on,experimental-kernel-abi=on,compute-backend=fast,compute-native-rne=on']
 model_identity=None
 if a.suite=='perf':
  sys.path.insert(0,str(LLM/'tools'));from qwen_verify_image import verify
  model_identity=verify(STACK/'gpgpu-accel/build/5b34/model-mixed.ext2')
 timeout=lock['full_guest_timeout_seconds'] if a.suite=='perf' else lock['managed_guest_timeout_seconds']
 source_identity={str(x.relative_to(STACK)):sha(x) for folder in ['gpgpu-accel','gpgpu-runtime','gpgpu-ops','gpgpu-llm','include'] for x in (STACK/folder).rglob('*') if x.is_file() and 'build' not in x.relative_to(STACK).parts and '__pycache__' not in x.parts and (x.suffix in ('.c','.h','.py','.sh','.json') or x.name=='Makefile')}
 identity={'uname':list(os.uname()),'affinity':sorted(os.sched_getaffinity(0)),'host_cpu':next(x.split(':',1)[1].strip() for x in pathlib.Path('/proc/cpuinfo').read_text().splitlines() if x.startswith('model name')),'qemu_version':subprocess.check_output([str(paths[-1]),'--version'],text=True).strip(),'guest_vcpu':2,'guest_application_threads':1,'device_numeric_execution_threads':1,'guest_ram_bytes':2<<30,'host_load_start':list(os.getloadavg()),'acceleration':'explicit tcg,thread=multi; KVM presence is recorded separately','kvm_available':pathlib.Path('/dev/kvm').exists()}
 started=time.monotonic();login=armed=sent=ready=False;tail=b'';usage=None;peak_threads=0
 a.log.parent.mkdir(parents=True,exist_ok=True)
 attempt={'format':'gpgpu-5b56-attempt-v1','created_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),'suite':a.suite,'diagnostic':a.diagnostic,'command':cmd,'artifacts':artifacts,'source_identity':source_identity,'identity':identity,'model_identity':model_identity,'kernel_config_sha256':paths_config_sha,'timeout_seconds':timeout,'lock_sha256':sha(LLM/'config/qwen-performance-managed-v2.json')}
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
      proc.stdin.write(b'stty -echo && echo 5B56_ECHO_OFF\n');proc.stdin.flush();armed=True;tail=b''
     elif armed and not sent and re.search(rb'\n5B56_ECHO_OFF\r?\n',tail):
      proc.stdin.write(command.encode());proc.stdin.flush();sent=True;tail=b''
     elif sent and not ready and re.search(rb'\n5B56_INSPECTION_READY\r?\n',tail):ready=True;proc.stdin.write(b'poweroff -f\n');proc.stdin.flush()
    finished,status,usage_now=os.wait4(proc.pid,os.WNOHANG)
    if finished:
     usage=usage_now;proc.returncode=os.waitstatus_to_exitcode(status);rest=proc.stdout.read();capture.write(rest);break
   else:raise RuntimeError('冻结总体验收预算耗尽')
   assert proc.returncode==0 and ready and usage is not None
  finally:
   if proc.returncode is None:proc.terminate();proc.wait(timeout=30)
   sel.close();proc.stdout.close();proc.stdin.close();capture.flush()
   attempt.update(exit_code=proc.returncode,inspection_ready=ready,seconds=time.monotonic()-started,log_sha256=sha(a.log),error=str(sys.exc_info()[1]) if sys.exc_info()[1] else None)
   attempt_path.write_text(json.dumps(attempt,ensure_ascii=False,indent=2)+'\n')
 text=a.log.read_bytes().decode(errors='replace').replace('\r','')
 try:result=validate(text,a.suite,a.diagnostic)
 except Exception as error:
  attempt['validation_error']=str(error) or type(error).__name__;attempt_path.write_text(json.dumps(attempt,ensure_ascii=False,indent=2)+'\n');raise
 result.update(kernel_config_sha256=paths_config_sha,source_identity=source_identity,model_identity=model_identity,identity=identity,suite=a.suite,diagnostic=a.diagnostic,seconds=time.monotonic()-started,host_maxrss_kib=usage.ru_maxrss,host_user_seconds=usage.ru_utime,host_system_seconds=usage.ru_stime,host_peak_threads=peak_threads,command=cmd,artifacts=artifacts,log_sha256=sha(a.log),lock_sha256=sha(LLM/'config/qwen-performance-managed-v2.json'))
 a.log.with_suffix('.json').write_text(json.dumps(result,ensure_ascii=False,indent=2)+'\n');print('5B56_RUNNER=PASS',a.suite,'diagnostic='+str(a.diagnostic),'seconds='+str(result['seconds']),'manifest='+str(a.log.with_suffix('.json')),flush=True)
if __name__=='__main__':main()
