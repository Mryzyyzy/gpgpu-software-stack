#!/usr/bin/env python3
"""5B-7设备错误：真实PCI队列/页表/DMA，故障与恢复均由外部协议完成。

仅对执行对象分配增加宿主一次性注入；负例不调用内部数学helper，不修改
旧数值容限。失败输出填哨兵，reset后同一QEMU进程重新计算，排除崩溃重启
或CPU代写的假恢复。其他非法访问/真DMA/repair timeout复用已审查的设备测试。
"""
import pathlib
import sys
from unittest.mock import patch

OPS = pathlib.Path(__file__).resolve().parents[2] / 'gpgpu-ops'
sys.path.insert(0, str(OPS / 'tests'))
import device_compute as base


def allocation_failure(after=0):
    original = base.subprocess.Popen

    def inject(command, **kwargs):
        # 只改变本测试的device property；不借guest可写寄存器控制宿主分配。
        command = command.copy()
        index = command.index('-device') + 1
        command[index] += f',x-exec-alloc-fail-after={after}'
        return original(command, **kwargs)

    for backend in ('builtin', 'fast'):
        with patch.object(base.subprocess, 'Popen', side_effect=inject):
            d = base.Compute(backend)
        try:
            d.va_put(base.A, base.floats([1]))
            d.va_put(base.B, base.floats([2]))
            if after:
                # 大于0的边界：先真实成功一次，再失败，不能把计数写成总失败。
                d.launch(base.package(13), [base.A, base.B, base.C, 1, 0, 0, 0, 0])
                d.done()
                assert d.va_get(base.C, 4) == base.floats([3])
            before_fast, before_fallback = d.rd64(0x8e0), d.rd64(0x8e8)
            sentinel = bytes.fromhex('a5a5a5a5')
            d.va_put(base.C, sentinel)
            d.launch(base.package(13), [base.A, base.B, base.C, 1, 0, 0, 0, 0])
            d.poll(lambda: d.rd(0x528) != 0)
            assert d.rd(0x528) == 0x40, '必须进入原kernel错误终态'
            assert d.va_get(base.C, 4) == sentinel
            assert (d.rd64(0x8e0), d.rd64(0x8e8)) == (before_fast, before_fallback), '分配失败不进入任何后端'
            assert d.p.poll() is None, '宿主QEMU应继续运行'
            # 全局reset会清队列/上下文/FQ；重装协议，不复用旧epoch或token。
            d.wr(0x100, 2)
            d.wr(0x600, 1)
            d.wr64(0x604, d.root)
            d.wr(0x60c, 1)
            d.epoch = d.rd64(0x620)
            d.reset_epoch = d.rd64(0x634)
            d.tail = d.seq = 0
            d.wr(0x100, 1)
            d.wr64(0x504, d.ring)
            d.wr(0x50c, 4)
            d.wr(0x518, 1)
            d.wr64(0x700, d.fq)
            d.wr(0x708, 16)
            d.wr(0x714, 1)
            d.launch(base.package(13), [base.A, base.B, base.C, 1, 0, 0, 0, 0])
            d.done()
            assert d.va_get(base.C, 4) == base.floats([3])
            name = f'exec-alloc-{backend}' if not after else f'exec-alloc-after-one-{backend}'
            print(f'5B78_DEVICE case={name} same_process_reset=1 PASS', flush=True)
        finally:
            d.close()


if __name__ == '__main__':
    allocation_failure()
    allocation_failure(after=1)
    # 原测试包含坏SYSTEM DMA读/写、只读写入/非法VA、修复超时和旧token。
    # 保持其独立的输出名称，汇总器核对完整集合，不能只匹配最后一行。
    base.replay()
    base.revoke_and_reuse()
    print('5B78_DEVICE_TOTAL=PASS', flush=True)
