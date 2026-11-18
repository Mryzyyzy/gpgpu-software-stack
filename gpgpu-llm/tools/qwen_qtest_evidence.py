#!/usr/bin/env python3
"""收集camp/阶段1逐题TAP：Makefile把这31题正文留在build日志中。

总make日志只显示17/17、14/14，不应该把缺少正文误判为未执行，也不能仅凭
汇总行判断通过。逐题核对唯一期望路径、无skip/失败、并保存原始字节和SHA。
"""
import argparse
import hashlib
import json
from pathlib import Path
import re

WORK = Path(__file__).resolve().parents[3]
OFFICIAL = 'device-id vram-size global-ctrl dispatch-regs vram-access dma-regs irq-regs simt-thread-id simt-block-id simt-warp-lane simt-thread-mask simt-reset kernel-exec fp-kernel-exec lp-convert lp-convert-e5m2-e2m1 lp-convert-saturate'.split()
EXTENSION = 'abi-queue ring-nop-fence dma-paths compute msix-events irq-mask-ack-poll ring-edges lifecycle isa-integer-control softfloat-rv32f vector-add-multidim relu gemm-8x8 compute-faults'.split()


def collect(output):
    if output.exists():
        raise ValueError('拒绝覆盖逐题证据')
    rows = {}
    for stage, names in [('gpgpu', OFFICIAL), ('gpgpu-stage1', EXTENSION)]:
        group = 'gpgpu-tests' if stage == 'gpgpu' else 'gpgpu-stage1-tests'
        for name in names:
            path = WORK / 'qemu-camp-2026-exper-Mryzyyzy/build' / f'{stage}-{name}.log'
            raw = path.read_bytes()
            text = raw.decode(errors='replace').replace('\r', '')
            expected = f'/riscv64/virt/generic-pcihost/pci-bus-generic/pci-bus/{stage}/{group}/{name}'
            if re.findall(r'^ok \d+ (\S+)$', text, re.M) != [expected] or re.search(r'not ok|Bail out|# SKIP', text):
                raise ValueError(f'逐题TAP缺项/失败：{path}')
            rows[path.name] = {'case': expected, 'bytes':len(raw), 'sha256':hashlib.sha256(raw).hexdigest()}
    output.mkdir(parents=True)
    for name in rows:
        raw = (WORK / 'qemu-camp-2026-exper-Mryzyyzy/build' / name).read_bytes()
        (output / name).write_bytes(raw)
    (output / 'index.json').write_text(json.dumps({'cases':rows,'count':31},ensure_ascii=False,indent=2)+'\n')
    print('5B78_QTEST_LEAVES=PASS official=17 extension=14')


if __name__ == '__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output-dir',type=Path,required=True)
    collect(p.parse_args().output_dir)
