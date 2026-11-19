#!/usr/bin/env python3
"""读取实际run的profile与源码快照，把算子编号还原成名字，拒绝猜测顺序。
submit/wait是软件边界计时，不作为纯GPU硬件执行时间；单step定位组专用。
"""
import argparse
import hashlib
import json
from pathlib import Path
import re
import tarfile


def report(run):
    identity=json.loads((run/'attempt.json').read_text())
    archive=run/'source.tar.gz'
    assert hashlib.sha256(archive.read_bytes()).hexdigest()==identity['source_archive_sha256']
    names={}
    with tarfile.open(archive) as bundle:
        headers={}
        for header in ('gpgpu_kernel_abi.h','gpgpu_operator_abi.h','gpgpu_stream_abi.h'):
            source='include/compute/'+header
            raw=bundle.extractfile('gpgpu-software-stack/'+source).read()
            assert hashlib.sha256(raw).hexdigest()==identity['source'][source]
            headers[header]=raw.decode()
        # HEADER偏移、ADDRESS_MASK等宏可能与算子ID数值相同。只取schema
        # switch中的算子及stream头里的增量ID，不能把所有小整数都当ID。
        symbols=set(re.findall(r'case GPGPU_KERNEL_(\w+)\s*:',headers['gpgpu_kernel_abi.h']+headers['gpgpu_operator_abi.h']))
        symbols.update(re.findall(r'^#define GPGPU_KERNEL_(\w+)\s+\d+U\b',headers['gpgpu_stream_abi.h'],re.M))
        for header in ('gpgpu_kernel_abi.h','gpgpu_stream_abi.h'):
            for symbol,value in re.findall(r'^#define GPGPU_KERNEL_(\w+)[ \t]+(\d+)U\b',headers[header],re.M):
                if symbol not in symbols:continue
                number=int(value)
                if not 1<=number<20:continue
                assert number not in names,'算子编号有歧义：'+symbol
                names[number]=symbol
    text=(run/'guest.log').read_text(errors='replace')
    assert '6_NUMERIC_TOTAL=PASS' in text
    rows=[];seen=set()
    for number,calls,submit,wait in re.findall(r'6_OPERATOR id=(\d+) calls=(\d+) submit_ns=(\d+) wait_ns=(\d+)',text):
        number=int(number);assert number not in seen and number in names
        seen.add(number)
        rows.append(dict(id=number,name=names[number],calls=int(calls),submit_seconds=int(submit)/1e9,
                         wait_seconds=int(wait)/1e9,submit_wait_seconds=(int(submit)+int(wait))/1e9))
    assert rows
    rows.sort(key=lambda row:row['submit_wait_seconds'],reverse=True)
    return {'format':'gpgpu-chat-profile-v1','run':str(run.resolve()),'source_archive_sha256':identity['source_archive_sha256'],
            'mode':identity['mode'],'host_affinity':identity['host_affinity'],
            'causal_bounds':'6_CAUSAL_BOUNDS=1' in text,'operators':rows,
            'submit_seconds':sum(r['submit_seconds'] for r in rows),'wait_seconds':sum(r['wait_seconds'] for r in rows),
            'meaning':'单step软件提交/等待定位；不冒称纯GPU计时或正式独占性能A/B。'}


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('run',type=Path);parser.add_argument('--output',type=Path,required=True)
    args=parser.parse_args();result=report(args.run)
    with args.output.open('x') as out:out.write(json.dumps(result,ensure_ascii=False,indent=2)+'\n')
    for row in result['operators']:
        print(row['name'],row['calls'],f"submit={row['submit_seconds']:.3f}s wait={row['wait_seconds']:.3f}s")


if __name__=='__main__':main()
