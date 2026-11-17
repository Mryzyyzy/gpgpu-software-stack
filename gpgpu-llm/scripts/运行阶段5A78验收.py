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
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--backend', choices=('builtin', 'fast'), default='fast')
p.add_argument('--size', default=os.environ.get('VRAM_SIZE', '64M'))
p.add_argument('--diagnostic', action='store_true')
p.add_argument('--mode',choices=('tiny','old','legacy','lifecycle'),default='tiny')
p.add_argument('--layers',choices=('1','2','4','all'),default='all')
p.add_argument('--log', type=pathlib.Path, required=True)
p.add_argument('--rootfs',type=pathlib.Path,help='兼容回归时使用独立新根盘，默认仍用原5A78镜像')
a = p.parse_args()
prefix='modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm && insmod /gpgpu_accel.ko && '
a.command=prefix+'/gpgpu-tiny-test'
if a.mode!='tiny' and a.layers!='all':p.error('--layers仅用于tiny模式')
if a.mode=='old':a.command=prefix+'/gpgpu-contract-test && /gpgpu-compute-test && /gpgpu-operators-test && /gpgpu-stream-test'
elif a.mode=='legacy':
    a.backend='builtin'
    a.command='insmod /gpgpu.ko && /gpgpu-legacy-smoke'
elif a.mode=='lifecycle':a.command=prefix+'/gpgpu-lifecycle-test /dev/accel/accel0 /sys/kernel/debug/accel/0000:00:04.0/gpgpu'
if a.layers!='all'  and a.command.endswith('/gpgpu-tiny-test'):a.command+=' --layers '+a.layers
suffix = '-debug' if a.diagnostic else ''
build = 'build-gpgpu-4b0' + suffix
image = ROOT / ('gpgpu-software-stack/gpgpu-accel/build/5a78/rootfs' + suffix + '.ext2')
if a.rootfs:image=a.rootfs.resolve()
cmd = [str(ROOT / 'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64'),
       '-M', 'q35,hpet=off', '-global', 'q35-pcihost.pci-hole64-size=64G',
       '-m', '2G', '-smp', '2', '-nographic', '-monitor', 'none', '-no-reboot', '-snapshot',
       '-kernel', str(ROOT / f'linux-7.2/{build}/arch/x86/boot/bzImage'),
       '-append', 'console=ttyS0 root=/dev/vda rw nokaslr',
       '-drive', f'file={image},format=raw,if=none,id=rootfs',
       '-device', 'virtio-blk-pci,drive=rootfs', '-device',
       'gpgpu,addr=04.0,vram_size='+a.size+',experimental-gpuvm=on,experimental-replay=on,'
       'experimental-maintenance=on,experimental-access=on,experimental-vram=on,'
       f'experimental-kernel-abi=on,compute-backend={a.backend}']
if a.mode=='legacy':
    cmd[-1]='gpgpu,addr=04.0,vram_size='+a.size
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
        while time.monotonic() - start < 900:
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
                               + a.command + '; rc=$?; echo 5A78_GUEST_RESULT=$rc; '
                               'read bar0 barend barflags < /sys/bus/pci/devices/0000:00:04.0/resource; '
                               'fast=$(devmem $((bar0+0x8e0)) 32); fallback=$(devmem $((bar0+0x8e8)) 32); '
                               + ('echo 5A78_COUNTS=$fast,$fallback; cat /proc/interrupts | grep gpgpu; '
                                + ('cat /sys/kernel/debug/gpgpu0/jobs /sys/kernel/debug/gpgpu0/bos; '
                                   if a.mode=='legacy' else 'cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats; ')
                                + 'poweroff -f\n'))
                    proc.stdin.write(command.encode())
                    proc.stdin.flush()
                    sent, tail = True, b''
            if proc.poll() is not None:
                break
        else:
            raise RuntimeError('guest timeout')
        text = a.log.read_bytes().decode(errors='replace').replace('\r', '')
        assert proc.returncode == 0, proc.returncode
        assert '\n5A78_GUEST_RESULT=0\n' in text, '缺少成功退出标记'
        assert not any(x in text for x in ('BUG:', 'WARNING:', 'KASAN:', 'Kernel panic',
                                           'possible circular locking')), '内核告警'
        if a.mode=='tiny':
            from sys import path
            path.insert(0,str(ROOT/'gpgpu-software-stack/gpgpu-llm/tests'))
            from acceptance import validate_tiny
            expected=[1,2,4] if a.layers=='all' else [int(a.layers)]
            validate_tiny(text,expected,2 if a.backend=='fast' else 1)
        if a.mode=='old':
            for marker in ('5A1_GUEST=PASS','5A23_GUEST=PASS','5A4_GUEST=PASS','5A56_GUEST=PASS'):
                assert '\n'+marker+'\n' in text,marker
            assert len(re.findall(r'^5A1_CASE ',text,re.M))==9
            assert len(re.findall(r'^5A4_CASE ',text,re.M))==14
            assert len(re.findall(r'^5A56_FIXTURE ',text,re.M))==30
            assert len(re.findall(r'^5A56_BENCH ',text,re.M))==72
        elif a.mode=='legacy':
            assert '阶段 2D UMD smoke 通过：乱序 wait、vector-add、ReLU、GEMM、timeout/reset 与恢复提交' in text
            for key in ('pending_jobs','active_bos','allocated_vram_bytes'):
                assert re.search(r'^'+key+r': 0$',text,re.M),key
        elif a.mode=='lifecycle':
            assert '阶段 3F 生命周期/恢复/配额验收通过' in text
        if a.mode!='legacy':
            for field in ('contexts','jobs','images','mappings','system_bos','vram_bos',
                          'vram_bytes','attachments','dma_maps','pt_bytes'):
                assert re.search(r'^'+field+r' 0$',text,re.M),field
        print(f'5A78_GUEST size={a.size} backend={a.backend} diagnostic={a.diagnostic} mode={a.mode} PASS')
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)
