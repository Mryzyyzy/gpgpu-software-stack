#!/usr/bin/env python3
"""复现独立Instruct资产。下载、校准、导出、参考分步显式执行。
默认只核对本地源；联网下载不是产品启动路径，已有容器不覆盖。
"""
import argparse
from pathlib import Path
import sys

STACK=Path(__file__).resolve().parents[2]
LLM=STACK/'gpgpu-llm';sys.path.insert(0,str(LLM/'tools'))
from qwen_assets import download,verify_source


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('step',choices=['download','verify','calibrate','export','reference'])
    args=parser.parse_args()
    root=LLM/'build/6-chat';source=root/'source'
    lock=LLM/'config/qwen2.5-0.5b-instruct-v1.json'
    if args.step=='download':download(source,lock)
    elif args.step=='verify':verify_source(source,lock)
    elif args.step=='calibrate':
        from qwen_precision import calibrate
        # 新机器的校准结果写build，不自动覆盖已冻结的72矩阵排名。
        calibrate(source,root/'precision-ranking-recheck.json',lock)
    elif args.step=='export':
        from qwen_full_assets import export
        for profile in ('fp32','mixed'):
            target=root/profile/'model.gpq'
            if target.exists():
                print('保留已有容器：'+str(target));continue
            export(source,target,256,int(profile=='mixed'),4,24,
                   LLM/'config/qwen-instruct-precision-v1.json',lock)
    else:
        # CPU参考可耗数分钟，只有显式reference步骤才导入官方模型库。
        from prepare_reference import main as reference
        reference()


if __name__=='__main__':main()
