#!/usr/bin/env python3
"""host分阶段计时：三轮真实完整导出/pack，tokenizer打开与GPU ID文本解码。
不下载、不重新校准、不覆盖5B34。导出文件逐字节SHA对照冻结mixed资产，
每轮保留独立清单；该CPU成本不算到GPU compute或warm tokens/s里。
"""
import argparse,hashlib,json,pathlib,time,os,platform
from qwen_full_assets import export,ROOT,POLICIES
from qwen_assets import sha

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args()
 a.output.mkdir(parents=True,exist_ok=False)
 import torch
 from transformers import AutoTokenizer
 torch.set_num_threads(1)
 lock=json.loads((ROOT/'config/qwen-full-v1.json').read_text());expected=lock['profiles']['mixed']['files']['model.gpq']
 records=[]
 for i in range(3):
  target=a.output/f'export-{i}'/'model.gpq';begin=time.monotonic_ns()
  export(ROOT/'build/qwen-source',target,256,1,POLICIES['ranked'])
  elapsed=time.monotonic_ns()-begin
  assert target.stat().st_size==expected['bytes'] and sha(target)==expected['sha256']
  records.append({'round':i,'phase':'export_pack_full','ns':elapsed,'model_sha256':expected['sha256'],'bytes':expected['bytes']})
  # 结果身份和.json已保留；移除本轮可重建大文件，避免证据目录复制GB权重。
  target.unlink()
 begin=time.monotonic_ns();tokenizer=AutoTokenizer.from_pretrained(ROOT/'build/qwen-source',local_files_only=True);open_ns=time.monotonic_ns()-begin
 # 真正GPU生成序列必须由另一参数显式提供，不能只解冻reference冒称实测。
 # 此处仅测固定接口开销；最终汇总再从成功guest拿实际tokens逐轮解码。
 result={'records':records,'tokenizer_open_ns':open_ns,'threads':torch.get_num_threads(),
         'host':platform.platform(),'pid':os.getpid(),'export_includes':'source SHA verification, pack, disk write, final SHA; excludes Python import',
         'source_sha256':sha(pathlib.Path(__file__))}
 (a.output/'host-phases.json').write_text(json.dumps(result,ensure_ascii=False,indent=2)+'\n')
 print('5B56_HOST_PHASES=PASS',flush=True)
if __name__=='__main__':main()
