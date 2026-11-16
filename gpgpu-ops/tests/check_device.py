#!/usr/bin/env python3
"""设备公开信息与后端选择：复用5P的QTest连接，不读取设备内部C对象。"""
import pathlib,runpy,subprocess
ROOT=pathlib.Path(__file__).resolve().parents[3]
QEMU=ROOT/'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64'
Device=runpy.run_path(str(ROOT/'gpgpu-software-stack/gpgpu-accel/scripts/验证阶段5P设备.py'))['Device']
# 常量独立来自冻结协议，写只读寄存器后值不应改变。
REG_ABI=0x08c0
INFO={REG_ABI:0x10000,0x08c4:0x3ffff,0x08c8:0,0x08cc:0x3fffe,0x08d0:0,
      0x08d4:4096,0x08d8:262144,0x08dc:1}
for enabled in (False,True):
    dev=Device(QEMU,'64M',',experimental-kernel-abi=on,compute-backend=builtin' if enabled else '')
    try:
        assert bool(dev.rd(8)&(1<<13))==enabled
        if enabled:
            for reg,value in INFO.items():
                assert dev.rd(reg)==value
                dev.wr(reg,0xffffffff)
                assert dev.rd(reg)==value
        print('5A1_DEVICE_CAP',enabled,'PASS')
    finally:dev.close()
for backend in ('fast','unknown'):
    # fast缺依赖时必须在设备创建时明确失败，不能将请求悄悄解释为builtin。
    result=subprocess.run([str(QEMU),'-M','q35','-display','none','-S','-device',
        f'gpgpu,compute-backend={backend}'],capture_output=True,timeout=15)
    assert result.returncode and (b'requires experimental-kernel-abi' in result.stderr if backend=='fast' else b'unknown compute-backend' in result.stderr)
    print('5A1_BACKEND_REJECT',backend,'PASS')

dev=Device(QEMU,'64M',',experimental-kernel-abi=on,compute-backend=fast')
try:
    assert dev.rd(0x8dc)==2 and dev.rd(0x8cc)==0x3fffe
    for reg in range(0x8e0,0x928,4):
        assert dev.rd(reg)==0
        dev.wr(reg,0xffffffff);assert dev.rd(reg)==0
    print('5A23_FAST_CAP_RO=PASS')
finally:dev.close()
