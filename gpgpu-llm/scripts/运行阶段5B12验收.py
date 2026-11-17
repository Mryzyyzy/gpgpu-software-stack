#!/usr/bin/env python3
"""host：启动独立5A78镜像，检查真实runtime/fence、后端命中和内核告警。

-snapshot隔离每次guest写入；日志只允许创建新文件。测试完成后主动关机，
异常路径也回收QEMU；不关闭磁盘锁、不覆盖旧5P/5A1证据。
"""
import argparse
import os
import pathlib
import re
import selectors
import subprocess
import time

ROOT = pathlib.Path(__file__).resolve().parents[3]
p = argparse.ArgumentParser(description='host：真实Qwen前1/2/4层逐阶段验证；不是完整生成')
p.add_argument('--diagnostic',action='store_true')
p.add_argument('--log',type=pathlib.Path,required=True)
p.add_argument('--case',default='all',help='all或reference.json中的具体golden文件')
p.add_argument('--rootfs',type=pathlib.Path,help='兼容回归时使用独立新根盘；原5B12模型盘保持只读')
a=p.parse_args();a.size='64M';a.backend='fast'
assets=ROOT/'gpgpu-software-stack/gpgpu-llm/build/qwen-assets'
import json,hashlib
reference=json.loads((assets/'reference.json').read_text())
cases=[c for c in reference['cases'] if a.case=='all' or c['file']==a.case]
assert cases,'未知case'
# 整体每轮时限7200秒在首次GPU运行前冻结；不改kernel/job watchdog。
# 模型盘readonly，根盘snapshot；大权重不会写回源文件或历史镜像。
prefix='modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm && insmod /gpgpu_accel.ko && '
a.command=prefix+'mkdir -p /model && mount -o ro /dev/vdb /model && /gpgpu-qwen-test /model '+' '.join('/model/'+c['file'] for c in cases)
suffix = '-debug' if a.diagnostic else ''
build = 'build-gpgpu-4b0' + suffix
image = ROOT / ('gpgpu-software-stack/gpgpu-accel/build/5b12/rootfs' + suffix + '.ext2')
if a.rootfs:image=a.rootfs.resolve()
cmd = [str(ROOT / 'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64'),
       '-M', 'q35,hpet=off', '-global', 'q35-pcihost.pci-hole64-size=64G',
       '-m', '4G', '-smp', '2', '-nographic', '-monitor', 'none', '-no-reboot', '-snapshot',
       '-kernel', str(ROOT / f'linux-7.2/{build}/arch/x86/boot/bzImage'),
       '-append', 'console=ttyS0 root=/dev/vda rw nokaslr',
       '-drive', f'file={image},format=raw,if=none,id=rootfs',
       '-device', 'virtio-blk-pci,drive=rootfs', '-device',
       'gpgpu,addr=04.0,vram_size='+a.size+',experimental-gpuvm=on,experimental-replay=on,'
       'experimental-maintenance=on,experimental-access=on,experimental-vram=on,'
       f'experimental-kernel-abi=on,compute-backend={a.backend}']
model_disk=ROOT/'gpgpu-software-stack/gpgpu-accel/build/5b12/model.ext2'
cmd+=['-drive',f'file={model_disk},format=raw,if=none,id=model,readonly=on','-device','virtio-blk-pci,drive=model']
a.log.parent.mkdir(parents=True, exist_ok=True)
with a.log.open('xb') as log:
    proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, env={**os.environ, 'TMPDIR': '/tmp/'})
    sel = selectors.DefaultSelector()
    sel.register(proc.stdout, selectors.EVENT_READ)
    tail = b''
    login = sent = False
    start = time.monotonic()
    try:
        while time.monotonic() - start < 7200:
            for key, _ in sel.select(1):
                chunk = os.read(key.fileobj.fileno(), 65536)
                if not chunk:
                    sel.unregister(key.fileobj)
                    continue
                log.write(chunk)
                log.flush()
                tail = (tail + chunk)[-1048576:]
                if not login and b'buildroot login:' in tail:
                    proc.stdin.write(b'root\n')
                    proc.stdin.flush()
                    login, tail = True, b''
                elif login and not sent and b'# ' in tail:
                    # sysfs提供本次实际BAR0基址，不硬编码固件分配地址。
                    # 计数只读；不在驱动持有设备时写寄存器破坏正在进行的job。
                    command = ('mount -t debugfs none /sys/kernel/debug 2>/dev/null || true; '
                               'lspci -vv -s 00:04.0; cat /sys/bus/pci/devices/0000:00:04.0/resource; '
                               + a.command + '; rc=$?; echo 5B12_GUEST_RESULT=$rc; '
                               'read bar0 barend barflags < /sys/bus/pci/devices/0000:00:04.0/resource; '
                               'fast=$(devmem $((bar0+0x8e0)) 32); fallback=$(devmem $((bar0+0x8e8)) 32); '
                               + 'echo 5B12_COUNTS=$fast,$fallback; cat /proc/interrupts | grep gpgpu; '
                                + 'cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats; poweroff -f\n')
                    proc.stdin.write(command.encode())
                    proc.stdin.flush()
                    sent, tail = True, b''
            if proc.poll() is not None:
                break
        else:
            raise RuntimeError('guest timeout')
        text = a.log.read_bytes().decode(errors='replace').replace('\r', '')
        assert proc.returncode == 0, proc.returncode
        assert '\n5B12_GUEST_RESULT=0\n' in text, '缺少成功退出标记'
        assert not any(x in text for x in ('BUG:', 'WARNING:', 'KASAN:', 'Kernel panic',
                                           'possible circular locking')), '内核告警'
        import sys
        sys.path.insert(0,str(ROOT/'gpgpu-software-stack/gpgpu-llm/tests'))
        from qwen_acceptance import validate
        validate(text,cases)
        expected_tensors=sum(c['tensors'] for c in cases)
        assert re.search(r'^5B12_GUEST=PASS cases='+str(len(cases))+r' tensors='+str(expected_tensors)+r'$',text,re.M),'缺少完整case/tensor集合'
        assert len(re.findall(r'^5B12_TENSOR ',text,re.M))==expected_tensors
        assert len(re.findall(r'^5B12_RESOURCE ',text,re.M))==len(cases)
        assert len(re.findall(r'^5B12_TOP5 ',text,re.M))==sum(2 if c['incremental'] else 1 for c in cases)
        counts=re.search(r'^5B12_COUNTS=0x([0-9A-Fa-f]+),0x([0-9A-Fa-f]+)$',text,re.M)
        assert counts and int(counts[1],16)>0 and int(counts[2],16)==0,'fast/fallback计数'
        for field in ('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes'):
            assert re.search(r'^'+field+r' 0$',text,re.M),field
        manifest={'cases':cases,'tensors':expected_tensors,'seconds':time.monotonic()-start,'vram':'64M','guest_ram':'4G','backend':'fast','diagnostic':a.diagnostic,'fast_dispatches':int(counts[1],16),'fallback':0,'qemu_command':cmd,'model':json.loads((assets/'model.json').read_text())['container'],'reference_sha256':hashlib.sha256((assets/'reference.json').read_bytes()).hexdigest(),'scope':'TRUNCATED_REAL_MODEL original24 selected1/2/4, no generation'}
        a.log.with_suffix('.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
        print('5B12_RUNNER=PASS',len(cases),expected_tensors)
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)
