#!/usr/bin/env python3
"""host：启动独立5A56镜像，检查真实runtime/fence、后端命中和内核告警。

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
p.add_argument('--log', type=pathlib.Path, required=True)
p.add_argument('--command', default='modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm && insmod /gpgpu_accel.ko && /gpgpu-stream-test')
a = p.parse_args()
suffix = '-debug' if a.diagnostic else ''
build = 'build-gpgpu-4b0' + suffix
image = ROOT / ('gpgpu-software-stack/gpgpu-accel/build/5a56/rootfs' + suffix + '.ext2')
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
                               + a.command + '; rc=$?; echo 5A56_GUEST_RESULT=$rc; '
                               'read bar0 barend barflags < /sys/bus/pci/devices/0000:00:04.0/resource; '
                               'fast=$(devmem $((bar0+0x8e0)) 32); fallback=$(devmem $((bar0+0x8e8)) 32); '
                               'echo 5A56_COUNTS=$fast,$fallback; cat /proc/interrupts | grep gpgpu; cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats; poweroff -f\n')
                    proc.stdin.write(command.encode())
                    proc.stdin.flush()
                    sent, tail = True, b''
            if proc.poll() is not None:
                break
        else:
            raise RuntimeError('guest timeout')
        text = a.log.read_bytes().decode(errors='replace').replace('\r', '')
        assert proc.returncode == 0, proc.returncode
        assert '\n5A56_GUEST_RESULT=0\n' in text, '缺少成功退出标记'
        assert not any(x in text for x in ('BUG:', 'WARNING:', 'KASAN:', 'Kernel panic',
                                           'possible circular locking')), '内核告警'
        if '/gpgpu-stream-test' in a.command:
            assert '\n5A56_GUEST=PASS\n' in text
            assert f'5A56_BACKEND={2 if a.backend=="fast" else 1}' in text
            if a.command.endswith('/gpgpu-stream-test'):
                import json
                expected=json.loads((ROOT/'gpgpu-software-stack/gpgpu-ops/build/stream-vectors.json').read_text())['cases']
                assert sorted(re.findall(r'^5A56_FIXTURE (\S+) .* PASS$',text,re.M))==sorted(expected)
                assert len(re.findall(r'^5A56_BENCH ',text,re.M))==72
                assert len(re.findall(r'^5A56_TILE_TAIL ',text,re.M))==2
        # runtime退出后检查KMD实际存活计数；不能只看用户态统计归零。
        for field in ('contexts','jobs','images','mappings','system_bos','vram_bos',
                      'vram_bytes','attachments','dma_maps','pt_bytes'):
            assert re.search(r'^'+field+r' 0$',text,re.M),field

        print(f'5A56_GUEST size={a.size} backend={a.backend} diagnostic={a.diagnostic} PASS')
    finally:
        if proc.poll() is None:
            proc.terminate()
            proc.wait(timeout=10)
