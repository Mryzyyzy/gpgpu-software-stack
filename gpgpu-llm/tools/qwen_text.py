#!/usr/bin/env python3
"""host离线文本编解码，和GPU数学分开。只接受冻结tokenizer；没有网络请求。

encode输出空格分隔token ID，可复制进guest普通CLI的token文件。
decode只把GPU返回的ID转换为文本，不替换生成结果或挑选CPU token。
"""
import argparse
import pathlib
from qwen_reference import AutoTokenizer, verify_source, ROOT

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('action',choices=['encode','decode'])
    p.add_argument('value',help='encode时是原文本，decode时是逗号或空格分隔的整数ID')
    p.add_argument('--source',type=pathlib.Path,default=ROOT/'build/qwen-source')
    a=p.parse_args()
    verify_source(a.source)
    tokenizer=AutoTokenizer.from_pretrained(a.source,local_files_only=True)
    if a.action=='encode':
        print(' '.join(map(str,tokenizer.encode(a.value,add_special_tokens=False))))
    else:
        words=a.value.replace(',',' ').split()
        if not words or any(not w.isascii() or not w.isdecimal() for w in words):
            p.error('token ID必须是非负十进制整数')
        ids=list(map(int,words))
        if any(t>=151936 for t in ids):p.error('token ID超出完整词表')
        print(tokenizer.decode(ids,skip_special_tokens=False))

if __name__=='__main__':main()
