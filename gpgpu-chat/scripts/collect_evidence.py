#!/usr/bin/env python3
"""归档已结束实验的文本证据，拒绝复制权重/根盘/套接字或覆盖旧结果。

只搬运事实，不根据QEMU exit_code=0推断数值PASS：超时后SIGTERM也可能
使QEMU返回0。最终result.json/预算错误与原始TAP、事件必须一起检查。
"""
import argparse
from collections import Counter
import hashlib
import json
from pathlib import Path
import shutil


def sha(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--destination',type=Path,required=True)
    parser.add_argument('sources',type=Path,nargs='+')
    args=parser.parse_args()
    if len({p.resolve() for p in args.sources})!=len(args.sources):raise ValueError('重复的证据源')
    names=Counter(p.name for p in args.sources)
    args.destination.mkdir(parents=True,exist_ok=False)
    records={}
    for source in args.sources:
        if not source.exists():raise FileNotFoundError(source)
        paths=[source] if source.is_file() else sorted(source.rglob('*'))
        for path in paths:
            if not path.is_file() or path.suffix not in ('.log','.json','.jsonl','.csv','.txt'):continue
            # 模型JSON只含元数据但可能很大；依然设独立文本证据上限，
            # 不把误传GB二进制读入内存后才发现不该入Git。
            if path.stat().st_size>32<<20:raise ValueError('证据超过32MiB：'+str(path))
            # mixed/fp32都有chat-model.json，单凭basename会发生碰撞。
            # 只对重名源加入父目录与路径摘要；现有归档命名和SHA不回填。
            label=source.name
            if names[label]>1:
                label=source.parent.name+'-'+label+'-'+hashlib.sha256(str(source.resolve()).encode()).hexdigest()[:8]
            relative=Path(label)/(path.name if source.is_file() else path.relative_to(source))
            target=args.destination/relative;target.parent.mkdir(parents=True,exist_ok=True)
            if target.exists():raise FileExistsError(target)
            shutil.copyfile(path,target)
            records[str(relative)]={'bytes':target.stat().st_size,'sha256':sha(target),'original_path':str(path.resolve())}
    (args.destination/'manifest.json').write_text(json.dumps({'format':'gpgpu-chat-evidence-v1',
        'interpretation':'仅归档文本；实际通过/失败以每组result、预算及原始输出为准',
        'files':records},ensure_ascii=False,indent=2)+'\n')
    print('6_EVIDENCE_COPIED='+str(len(records)))


if __name__=='__main__':main()
