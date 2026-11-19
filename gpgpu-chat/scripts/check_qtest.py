#!/usr/bin/env python3
"""只读调用原129个QTest，逐题保存TAP，不改camp测试或沿用旧PASS文件。"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess

WORK=Path(__file__).resolve().parents[3]
QEMU=WORK/'qemu-camp-2026-exper-Mryzyyzy'
BASE='/riscv64/virt/generic-pcihost/pci-bus-generic/pci-bus/'


def main():
    parser=argparse.ArgumentParser(description=__doc__);parser.add_argument('--run-dir',type=Path,required=True)
    args=parser.parse_args();args.run_dir.mkdir(parents=True,exist_ok=False)
    env=dict(os.environ,QTEST_QEMU_BINARY=str(QEMU/'build/qemu-system-riscv64'))
    binary=str(QEMU/'build/tests/qtest/qos-test')
    makefile=(QEMU/'Makefile.camp').read_text().replace('\\\n',' ')
    cases={}
    for variable,group in [('GPGPU_SUBTESTS','gpgpu'),('GPGPU_STAGE1_SUBTESTS','gpgpu-stage1')]:
        names=re.search(r'^'+variable+r' := (.+)$',makefile,re.M).group(1).split()
        for name in names:cases[group+'-'+name]=(BASE+group+'/'+group+'-tests/'+name,1)
    for group,count in [('gpgpu-gpuvm',49),('gpgpu-replay',35),('gpgpu-maint',6),('gpgpu-access',8)]:
        cases[group]=(BASE+group+'/'+group+'-tests',count)
    assert sum(n for _,n in cases.values())==129
    records={}
    for name,(node,expected) in cases.items():
        result=subprocess.run([binary,'--tap','-p',node],env=env,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,timeout=600)
        raw=result.stdout;(args.run_dir/(name+'.log')).write_bytes(raw)
        output=raw.decode(errors='replace');passed=re.findall(r'^ok \d+ (\S+)$',output,re.M)
        if result.returncode or len(passed)!=expected or re.search(r'^not ok|^Bail out|#[ \t]*(?:SKIP|TODO)',output,re.M|re.I):
            raise RuntimeError(name+' TAP失败，原始日志已保留')
        records[name]={'count':len(passed),'sha256':hashlib.sha256(raw).hexdigest()}
    (args.run_dir/'index.json').write_text(json.dumps({'count':129,'cases':records},indent=2)+'\n')
    print('6_QTEST=PASS count=129')


if __name__=='__main__':main()
