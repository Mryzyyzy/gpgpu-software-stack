#!/usr/bin/env python3
"""host：让已有QOS测试程序测试新的-O2 QEMU，不修改官方测题。
和完整模型性能共用独占锁，逐题留TAP与退出码，失败不覆盖旧证据。
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import shlex
import subprocess


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run-dir',type=Path,required=True)
    p.add_argument('--eager',action='store_true',help='对所有被测GPGPU显式开启有界立即续跑')
    a=p.parse_args();root=a.run_dir.resolve();root.mkdir(parents=True,exist_ok=False)
    chat=Path(__file__).resolve().parents[1];work=chat.parents[1]
    qemu=work/'qemu-camp-2026-exper-Mryzyyzy'
    binary=qemu/'build-inference/qemu-system-riscv64'
    qos=qemu/'build/tests/qtest/qos-test'
    executable=binary
    if a.eager:
        # QOS仍按qemu-system-riscv64文件名识别架构；包装器只添加宿主
        # 属性，题目代码、MMIO序列和成功条件完全不改。
        executable=root/'qemu-system-riscv64'
        executable.write_text('#!/bin/sh\nexec '+shlex.quote(str(binary))+\
                              ' -global gpgpu.x-queue-eager=on "$@"\n')
        executable.chmod(0o755)
    env={**os.environ,'QTEST_QEMU_BINARY':str(executable),'TMPDIR':'/tmp'}
    results=[]
    with (chat/'build/6-chat/measurement.lock').open('a') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX)
        listed=subprocess.run([str(qos),'-l'],env=env,capture_output=True,text=True,timeout=30,check=True)
        (root/'enumeration.log').write_text(listed.stdout+listed.stderr)
        # 此GLib版本把-l列表也包在TAP注释里；排除图自动生成的6个PCI nop，
        # 只计原17题和五组自有扩展，不能把空枚举当成“全部通过”。
        families={'gpgpu-tests','gpgpu-stage1-tests','gpgpu-gpuvm-tests',
                  'gpgpu-replay-tests','gpgpu-maint-tests','gpgpu-access-tests'}
        paths=[line.removeprefix('# ').strip() for line in listed.stdout.splitlines()]
        paths=[path for path in paths if path.startswith('/riscv64/') and path.split('/')[-2] in families]
        if len(paths)!=129:raise RuntimeError(f'预期129道GPU题，实际{len(paths)}，请核对测试枚举')
        for index,path in enumerate(paths):
            name=str(index).zfill(3)+'-'+path.split('/')[-1]+'.log'
            result=subprocess.run([str(qos),'-p',path,'--tap'],env=env,capture_output=True,timeout=30)
            data=result.stdout+result.stderr;(root/name).write_bytes(data)
            passed=result.returncode==0 and bool(re.search(rb'^ok ',data,re.M)) and b'# SKIP' not in data
            results.append(dict(path=path,log=name,exit_code=result.returncode,passed=passed,
                                sha256=hashlib.sha256(data).hexdigest()))
        report=dict(status='PASS' if all(r['passed'] for r in results) else 'FAIL',
            queue_scheduling='eager' if a.eager else 'idle',
            qemu=str(binary),qemu_sha256=hashlib.sha256(binary.read_bytes()).hexdigest(),
            count=len(results),results=results)
        (root/'result.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    print(f"优化QEMU回归：{sum(r['passed'] for r in results)}/{len(results)} {report['status']}",flush=True)
    return int(report['status']!='PASS')


if __name__=='__main__':raise SystemExit(main())
