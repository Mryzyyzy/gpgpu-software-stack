#!/usr/bin/env python3
"""报告器的合成输入测试：只验证拒绝坏证据，不充当真实GPU性能样本。"""
import copy,importlib.util,json,pathlib,unittest
ROOT=pathlib.Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('performance',ROOT/'tools/qwen_performance_report.py');m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m)
TOKENS=json.loads((ROOT/'config/qwen-full-v1.json').read_text())['profiles']['mixed']['reference']['cases'][0]['generated']
def fixture():
 lines=['5B56_CREATE open_ns=1 create_ns=10 pack_ns=1 upload_ns=1 map_ns=1 upload_bytes=748224512 verify_ns=1 shared_once=1 cache=resident_weights','5B56_SUITE_RESULT=0','5B56_COUNTS=0x0001e7f0,0x00000000']
 # 20824*6=124944。资源行是报告协议模拟输入，不代表驱动实测。
 lines[2]=f'5B56_COUNTS=0x{20824*6:08x},0x00000000'
 for key in ('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes','userptr_ranges','userptr_pins','userptr_dma_maps','userptr_private_refs'):lines.append(f'{key} 0')
 for r,strategy in enumerate(['snapshot','direct','direct','snapshot','snapshot','direct']):
  lines.append(f'5B56_ROUND round={r} strategy={strategy} tokens='+','.join(map(str,TOKENS))+' PASS')
  values=[r,strategy,10,70,100,5,3,26,26,1,100,100,100,100,100,196608,0]
  lines.append('5B56_CSV '+','.join(map(str,values)))
  for step in range(8):lines.append(f'5B34_LOGITS case=0 round={r} kind=greedy step={step} count=151936 next={TOKENS[step]} max_abs=0 max_rel=0 rms=0 worst=0 cosine=1 top5=5 margin=1 nan=0 inf=0 PASS')
  for b in range(26):
   calls=800 if b<25 else 824
   fields={k:1 for k in m.KEYS};fields.update(fast_jobs=calls,fallback_jobs=0,fast_macs=calls,fast_bytes=calls)
   lines.append(f'5B56_LAYER round={r} strategy={strategy} bucket={b} '+' '.join(f'{k}={v}' for k,v in fields.items()))
   lines.append(f'5B56_OP round={r} bucket={b} op=14 calls={calls} submit_ns=1 wait_ns=1')
 lines.extend(['copy_bytes 748224668','5B56_MEMORY maxrss_kib=1000000 min_available_kib=200000']);lines.append('5B56_BENCH_TOTAL=PASS rounds=6 resources_zero=1');return '\n'.join(lines)+'\n'
class Protocol(unittest.TestCase):
 def test_valid_and_percentiles(self):
  raw=fixture().encode();r=m.build(raw,{});self.assertEqual(len(r['records']),6);self.assertEqual(r['snapshot_over_direct'],1);self.assertEqual(m.percentile([1,2,3],.95),2.9)
 def test_command_echo_is_not_failure(self):
  # 串口回显是输入，不能把else分支字面量误判成实际执行结果。
  raw=('\n# if true; then echo PASS; else echo 5B56_DIAGNOSTIC_FAIL; fi\n'+fixture()).encode()
  self.assertEqual(len(m.parse(raw)[0]),6)
 def test_rejects_bad_evidence(self):
  valid=fixture()
  mutations=[valid.replace('5B56_CSV 0,','5B56_CSV 1,',1),valid.replace('fallback_jobs=0','fallback_jobs=1',1),
   valid.replace('cosine=1','cosine=nan',1),valid.replace('resources_zero=1','resources_zero=0'),
   valid.replace('jobs 0\n','jobs 1\n',1),valid.replace('fast_macs=800','fast_macs=801',1),
   valid.replace('5B56_OP round=0 bucket=0 op=14 calls=800 submit_ns=1 wait_ns=1\n',''),
   valid+next(x for x in valid.splitlines() if x.startswith('5B56_LAYER'))+'\n',
   valid+'5B56_DIAGNOSTIC_FAIL\n',
   valid.replace('step=0 count=151936','step=1 count=151936',1),valid.replace(',196608,0\n',',196608,4096\n',1)]
  for index,bad in enumerate(mutations):
   with self.subTest(index=index),self.assertRaises((AssertionError,ValueError)):m.parse(bad.encode())
if __name__=='__main__':unittest.main(verbosity=2)
