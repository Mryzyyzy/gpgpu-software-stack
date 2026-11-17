#!/usr/bin/env python3
"""从成功guest的实际GPU token序列测host文本解码，不从golden伪造GPU输出。
每条序列独立计时；打开tokenizer和源资产验证不混入decode调用耗时。
"""
import argparse,json,pathlib,re,time,hashlib
from qwen_assets import ROOT,verify_source,sha

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--log',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args()
 assert not a.output.exists();raw=a.log.read_bytes();meta=json.loads(a.log.with_suffix('.json').read_text())
 assert hashlib.sha256(raw).hexdigest()==meta['log_sha256'] and meta['suite']=='perf' and not meta['diagnostic']
 rows=re.findall(r'^5B56_ROUND round=(\d+) strategy=(snapshot|direct) tokens=([0-9,]+) PASS$',raw.decode().replace('\r',''),re.M);assert len(rows)==6
 verify_source(ROOT/'build/qwen-source')
 from transformers import AutoTokenizer
 begin=time.monotonic_ns();tokenizer=AutoTokenizer.from_pretrained(ROOT/'build/qwen-source',local_files_only=True);open_ns=time.monotonic_ns()-begin
 results=[]
 for index,(r,strategy,tokens) in enumerate(rows):
  assert int(r)==index;ids=list(map(int,tokens.split(',')));assert len(ids)==8 and all(0<=i<151936 for i in ids)
  begin=time.monotonic_ns();text=tokenizer.decode(ids,skip_special_tokens=False);elapsed=time.monotonic_ns()-begin
  results.append({'round':index,'strategy':strategy,'gpu_ids':ids,'text':text,'decode_ns':elapsed})
 assert len({r['text'] for r in results})==1
 a.output.write_text(json.dumps({'tokenizer_open_ns':open_ns,'records':results,'source_log_sha256':meta['log_sha256'],
   'tokenizer_sha256':sha(ROOT/'build/qwen-source/tokenizer.json'),'source_sha256':sha(pathlib.Path(__file__))},ensure_ascii=False,indent=2)+'\n')
 print('5B56_GPU_TEXT_DECODE=PASS sequences=6')
if __name__=='__main__':main()
