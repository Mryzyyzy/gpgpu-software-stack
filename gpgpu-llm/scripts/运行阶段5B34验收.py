#!/usr/bin/env python3
"""完整24层guest验收：固定8步、完整词表、真正KV、GPU greedy。

冻结输入在启动前逐文件检查。串口保存原始CRLF；逐case/round/step精确
匹配，不能靠一个PASS掩盖漏题。QMP只读取host优化计数，不写guest寄存器。
"""
import argparse
import hashlib
import json
import os
import pathlib
import re
import selectors
import socket
import subprocess
import tempfile
import time

ROOT = pathlib.Path(__file__).resolve().parents[3]
LLM = ROOT/'gpgpu-software-stack/gpgpu-llm'
DEST = ROOT/'gpgpu-software-stack/gpgpu-accel/build/5b34'

def sha(path):
    h=hashlib.sha256()
    with path.open('rb') as f:
        while b:=f.read(8<<20):h.update(b)
    return h.hexdigest()

def validate(text, mode, rounds, selected, reference):
    expected={(ci,r,kind,s) for kind in ('greedy','teacher')
              if mode in ('both',kind) for r in range(rounds if kind=='greedy' else 1)
              for ci in selected for s in range(8)}
    rows=re.findall(r'^5B34_LOGITS case=(\d+) round=(\d+) kind=(greedy|teacher) step=(\d+) count=151936 next=(\d+) .* nan=0 inf=0 PASS$',text,re.M)
    assert len(rows)==len(re.findall(r'^5B34_LOGITS ',text,re.M)), '损坏或不完整的logits记录'
    keys=[(int(c),int(r),k,int(s)) for c,r,k,s,_ in rows]
    assert len(keys)==len(set(keys)) and set(keys)==expected, '缺题、重复或非预期logits'
    assert keys==sorted(expected,key=lambda k:(k[2]=='teacher',k[1],k[0],k[3])), '步骤/轮次乱序'
    begins=re.findall(r'^5B34_STEP_BEGIN case=(\d+) round=(\d+) kind=(greedy|teacher) step=(\d+) position=\d+$',text,re.M)
    assert len(begins)==len(expected) and {(int(c),int(r),k,int(s)) for c,r,k,s in begins}==expected
    for ci,r,kind,s,token in rows:
        if kind=='greedy':assert int(token)==reference['cases'][int(ci)]['generated'][int(s)]
    sequences={(ci,r,k) for ci,r,k,s in expected}
    seqrows=re.findall(r'^5B34_SEQUENCE case=(\d+) round=(\d+) kind=(greedy|teacher) tokens=([0-9,]+) PASS$',text,re.M)
    assert len(seqrows)==len(sequences) and {(int(c),int(r),k) for c,r,k,_ in seqrows}==sequences
    for ci,r,kind,tokens in seqrows:
        values=[int(v) for v in tokens.split(',')]
        assert len(values)==8
        assert values==[int(token) for c,rd,k,s,token in rows if (c,rd,k)==(ci,r,kind)]
    counts=re.findall(r'^5B34_COUNTS=0x([0-9a-fA-F]+),0x([0-9a-fA-F]+)$',text,re.M)
    assert len(counts)==1
    dispatch=0
    for ci,r,kind,s in expected:
        t=1 if s else len(reference['cases'][ci]['tokens'])
        dispatch+=24*((71 if reference["profile"]!="fp32" else 39)*t+3*((t*896+4095)//4096)+(t*4864+4095)//4096+6)+(635 if reference["profile"]!="fp32" else 338)
    assert tuple(int(x,16) for x in counts[0])==(dispatch,0), ('fast/fallback',counts,dispatch)
    assert re.search(r'^5B34_GUEST=PASS sequences='+str(len(sequences))+r' calls='+str(len(expected))+r' logits='+str(len(expected))+r' dispatches='+str(dispatch)+r' resources_zero=1$',text,re.M)
    assert len(re.findall(r'^5B34_GUEST=',text,re.M))==1
    assert re.findall(r'^5B34_GUEST_RESULT=(\d+)$',text,re.M)==['0']
    for field in ('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes'):
        assert re.findall(r'^'+field+r' (\d+)$',text,re.M)==['0'],field
    assert not any(x in text for x in ('BUG:','WARNING:','KASAN:','Kernel panic','possible circular locking','5B34 FAIL','5B34 STATUS')), '告警/运行错误'
    return {'sequences':len(sequences),'steps':len(expected),'fast_dispatches':dispatch,'fallback':0}

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--profile',choices=['fp32','mixed'],required=True)
    p.add_argument('--residency',choices=['stream','resident','auto'],default='stream')
    p.add_argument('--vram',choices=['64M','4G'],default='64M')
    p.add_argument('--mode',choices=['both','greedy','teacher'],default='both')
    p.add_argument('--rounds',type=int,choices=[1,3],default=3)
    p.add_argument('--case',type=int,choices=[0,1,2])
    p.add_argument('--diagnostic',action='store_true')
    p.add_argument('--log',type=pathlib.Path,required=True)
    a=p.parse_args();lock=json.loads((LLM/'config/qwen-full-v1.json').read_text())
    frozen=lock['profiles'][a.profile];assets=LLM/'build/5b34'/frozen['directory']
    # host资产与盘内资产都核对，避免SKIP_MODEL误用旧盘。大文件只留临时盘文件，
    # 不把原FP32模型复制进2GiB量化guest的根盘或内存。
    disk=DEST/f'model-{a.profile}.ext2'
    with tempfile.TemporaryDirectory(prefix='g5full-',dir='/tmp') as tmp:
        temp=pathlib.Path(tmp)
        for name,entry in frozen['files'].items():
            assert (assets/name).stat().st_size==entry['bytes'] and sha(assets/name)==entry['sha256'],name
            copy=temp/'check'
            subprocess.run(['debugfs','-R',f'dump /{name} {copy}',str(disk)],check=True,capture_output=True)
            assert copy.stat().st_size==entry['bytes'] and sha(copy)==entry['sha256'], 'disk '+name
            copy.unlink()
        suffix='-debug' if a.diagnostic else '';ram='2G' if a.profile=='mixed' else '4G'
        cmd=[str(ROOT/'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64'),
             '-M','q35,hpet=off','-global','q35-pcihost.pci-hole64-size=64G',
             '-m',ram,'-smp','2','-nographic','-monitor','none','-no-reboot','-snapshot',
             '-qmp',f'unix:{temp}/qmp,server=on,wait=off',
             '-kernel',str(ROOT/f'linux-7.2/build-gpgpu-4b0{suffix}/arch/x86/boot/bzImage'),
             '-append','console=ttyS0 root=/dev/vda rw nokaslr',
             '-drive',f'file={DEST}/rootfs{suffix}.ext2,format=raw,if=none,id=rootfs',
             '-device','virtio-blk-pci,drive=rootfs',
             '-drive',f'file={disk},format=raw,if=none,id=model,readonly=on',
             '-device','virtio-blk-pci,drive=model,addr=05.0','-device',
             f'gpgpu,id=gpu,addr=04.0,vram_size={a.vram},experimental-gpuvm=on,experimental-replay=on,'
             'experimental-maintenance=on,experimental-access=on,experimental-vram=on,'
             'experimental-kernel-abi=on,compute-backend=fast,compute-native-rne=on']
        command=('mount -t debugfs none /sys/kernel/debug 2>/dev/null || true; '
                 'lspci -vv -s 00:04.0; cat /sys/bus/pci/devices/0000:00:04.0/resource; '
                 'modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm && '
                 'insmod /gpgpu_accel.ko && mkdir -p /model && mount -o ro /dev/vdb /model && '
                 f'/gpgpu-qwen-full /model --mode {a.mode} --rounds {a.rounds} --residency {a.residency}'
                 +(f' --case {a.case}' if a.case is not None else '')+
                 '; rc=$?; echo 5B34_GUEST_RESULT=$rc; '
                 'read bar0 barend barflags < /sys/bus/pci/devices/0000:00:04.0/resource; '
                 'fast=$(devmem $((bar0+0x8e0)) 32); fallback=$(devmem $((bar0+0x8e8)) 32); '
                 'echo 5B34_COUNTS=$fast,$fallback; cat /proc/interrupts | grep gpgpu; '
                 'cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats; echo 5B34_INSPECTION_READY\n')
        a.log.parent.mkdir(parents=True,exist_ok=True)
        # 记录启动时产物，不能在结束时拿随后重编的文件hash冒充本轮ELF。
        artifact_paths=[DEST/f'gpgpu-qwen-full{suffix}',DEST/f'module{suffix}/gpgpu_accel.ko',
                        DEST/f'rootfs{suffix}.ext2',pathlib.Path(cmd[0]),
                        ROOT/f'linux-7.2/build-gpgpu-4b0{suffix}/arch/x86/boot/bzImage']
        artifacts={str(path.relative_to(ROOT)):{'bytes':path.stat().st_size,'sha256':sha(path)} for path in artifact_paths}
        with a.log.open('xb') as log:
            proc=subprocess.Popen(cmd,stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,env={**os.environ,'TMPDIR':'/tmp'})
            sel=selectors.DefaultSelector();sel.register(proc.stdout,selectors.EVENT_READ)
            start=time.monotonic();tail=b'';login=sent=inspected=False;qom={};host_usage=None
            try:
                while time.monotonic()-start<lock['guest_run_timeout_seconds']:
                    for key,_ in sel.select(1):
                        chunk=os.read(key.fileobj.fileno(),65536)
                        if not chunk:sel.unregister(key.fileobj);continue
                        log.write(chunk);log.flush();tail=(tail+chunk)[-65536:]
                        if not login and b'buildroot login:' in tail:
                            proc.stdin.write(b'root\n');proc.stdin.flush();login=True;tail=b''
                        elif login and not sent and b'# ' in tail:
                            proc.stdin.write(command.encode());proc.stdin.flush();sent=True;tail=b''
                        elif sent and not inspected and re.search(rb'\n5B34_INSPECTION_READY\r?\n',tail):
                            # QMP响应可能夹异步event，按return/error过滤，不能读错行。
                            with socket.socket(socket.AF_UNIX) as s:
                                s.settimeout(10);s.connect(str(temp/'qmp'))
                                # makefile另持有socket引用；必须先关闭文件包装，
                                # 才能释放QMP单客户端连接，不能只依赖外层s.close。
                                with s.makefile('rwb',buffering=0) as f:
                                    json.loads(f.readline())
                                    def call(name,args=None):
                                        f.write((json.dumps({'execute':name,'arguments':args or {}})+'\n').encode())
                                        while True:
                                            row=json.loads(f.readline())
                                            if 'error' in row:raise RuntimeError(row)
                                            if 'return' in row:return row['return']
                                    call('qmp_capabilities')
                                    for name in ['native-rne-vectors','softfloat-rne-vectors']:
                                        qom[name]=call('qom-get',{'path':'/machine/peripheral/gpu','property':name})
                            inspected=True;proc.stdin.write(b'poweroff -f\n');proc.stdin.flush()
                    # wait4返回这个QEMU子进程自己的rusage；不能用所有children
                    # 的累计峰值冒充它，也不能等Popen.poll先reap后再取rusage。
                    finished,status,usage=os.wait4(proc.pid,os.WNOHANG)
                    if finished:
                        proc.returncode=os.waitstatus_to_exitcode(status)
                        host_usage=usage
                        # 子进程已退出，read不会等待后续输出，保留末尾串口字节。
                        remaining=proc.stdout.read()
                        if remaining:log.write(remaining);log.flush()
                        break
                else:raise RuntimeError('冻结7200秒预算内未完成')
                text=a.log.read_bytes().decode(errors='replace').replace('\r','')
                assert proc.returncode==0 and inspected and qom['native-rne-vectors']>0
                assert host_usage is not None
                result=validate(text,a.mode,a.rounds,[a.case] if a.case is not None else range(3),frozen['reference'])
                result.update(profile=a.profile,residency=a.residency,guest_ram=ram,vram=a.vram,diagnostic=a.diagnostic,
                              seconds=time.monotonic()-start,qom=qom,qemu_command=cmd,
                              host_maxrss_kib=host_usage.ru_maxrss,
                              host_user_seconds=host_usage.ru_utime,host_system_seconds=host_usage.ru_stime,
                              performance_scope='共享宿主上的功能验收，非5B-5模型性能报告',
                              artifacts=artifacts,
                              lock_sha256=sha(LLM/'config/qwen-full-v1.json'),log_sha256=sha(a.log))
                a.log.with_suffix('.json').write_text(json.dumps(result,ensure_ascii=False,indent=2)+'\n')
                print('5B34_RUNNER=PASS',json.dumps(result,ensure_ascii=False))
            finally:
                if proc.poll() is None:proc.terminate();proc.wait(timeout=10)

if __name__=='__main__':main()
