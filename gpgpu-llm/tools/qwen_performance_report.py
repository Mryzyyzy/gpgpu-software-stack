#!/usr/bin/env python3
"""严格汇总5B56原始性能样本。缺轮次、重复层/step、非有限值或相异工作量
都拒绝出报告；p95采用排序后的线性插值，小样本只描述本机测量，不推断总体。
"""
import argparse,csv,hashlib,importlib.util,json,math,pathlib,re,statistics
ROOT=pathlib.Path(__file__).resolve().parents[1]
COLUMNS='round strategy prefill_ns decode_ns total_ns verify_ns observer_ns submit_ns wait_ns move_ns allocations vm_binds copies h2d_bytes d2h_bytes kv_bytes weight_upload_bytes'.split()
KEYS='wall_ns weight_ns fast_jobs fallback_jobs copy_bytes pt_allocs pt_build_ns queue_ns run_ns sync_objects sync_ns fast_macs fast_bytes bo_allocs h2d_bytes d2h_bytes'.split()
def percentile(values,p):
 values=sorted(values);x=(len(values)-1)*p;i=int(x);return values[i]+(values[min(i+1,len(values)-1)]-values[i])*(x-i)
def parse(raw,diagnostic=False):
 text=raw.decode(errors='strict').replace('\r','');rounds=1 if diagnostic else 6
 # 复用入口的数值、终态和资源门禁；报告器再做详细样本一致性。
 spec=importlib.util.spec_from_file_location('runner',ROOT/'scripts/运行阶段5B56验收.py');runner=importlib.util.module_from_spec(spec);spec.loader.exec_module(runner)
 runner.validate(text,'perf',diagnostic)
 csv_lines=re.findall(r'^5B56_CSV ([^\n]+)$',text,re.M);assert len(csv_lines)==rounds
 records=[]
 for index,line in enumerate(csv_lines):
  words=next(csv.reader([line]));assert len(words)==len(COLUMNS)
  r={k:(v if k=='strategy' else int(v)) for k,v in zip(COLUMNS,words)}
  assert r['round']==index and r['strategy']==('direct' if diagnostic else ['snapshot','direct','direct','snapshot','snapshot','direct'][index])
  assert all(v>=0 for v in r.values() if isinstance(v,int))
  assert r['prefill_ns']>0 and r['decode_ns']>0 and r['total_ns']>=r['prefill_ns']+r['decode_ns']+r['verify_ns']
  assert r['weight_upload_bytes']==0 and r['kv_bytes']==8*24*128*2*4
  r['warm_tokens_per_second']=8e9/(r['prefill_ns']+r['decode_ns']);r['end_to_end_tokens_per_second']=8e9/r['total_ns']
  records.append(r)
 layers=[];ops=[];seen=set()
 for line in re.findall(r'^5B56_LAYER (.+)$',text,re.M):
  r=dict(re.findall(r'(\w+)=([^ ]+)',line));assert set(r)==set(['round','strategy','bucket']+KEYS)
  r={k:(v if k=='strategy' else int(v)) for k,v in r.items()};key=(r['round'],r['bucket']);assert key not in seen;seen.add(key)
  assert r['round']<rounds and r['bucket']<26 and r['strategy']==records[r['round']]['strategy']
  assert not r['fallback_jobs'] and r['wall_ns']>0 and all(v>=0 for v in r.values() if isinstance(v,int));layers.append(r)
 assert seen=={(r,b) for r in range(rounds) for b in range(26)}
 seen=set()
 for line in re.findall(r'^5B56_OP (.+)$',text,re.M):
  r={k:int(v) for k,v in re.findall(r'(\w+)=(\d+)',line)};assert set(r)=={'round','bucket','op','calls','submit_ns','wait_ns'}
  key=(r['round'],r['bucket'],r['op']);assert key not in seen;seen.add(key)
  assert r['round']<rounds and r['bucket']<26 and 2<=r['op']<20 and r['calls']>0;ops.append(r)
 for i in range(rounds):
  group=[r for r in layers if r['round']==i];assert sum(r['fast_jobs'] for r in group)==20824
  og=[r for r in ops if r['round']==i];assert sum(r['calls'] for r in og)==20824
  assert sum(r['submit_ns'] for r in og)==records[i]['submit_ns'] and sum(r['wait_ns'] for r in og)==records[i]['wait_ns']
  # 同一K/V工作量和正式算子次数，拒绝少跑head/层使速度看似变好。
  if i:
   for k in ('fast_jobs','fast_macs','fast_bytes'):
    assert sum(r[k] for r in group)==sum(r[k] for r in layers if r['round']==0)
   assert {(r['bucket'],r['op'],r['calls']) for r in og}=={(r['bucket'],r['op'],r['calls']) for r in ops if r['round']==0}
 logits=re.findall(r'^5B34_LOGITS case=(\d+) round=(\d+) kind=(\w+) step=(\d+) count=(\d+) next=(\d+) (.*) PASS$',text,re.M)
 assert {(int(r),int(s)) for c,r,k,s,n,_,_ in logits}=={(r,s) for r in range(rounds) for s in range(8)}
 for c,r,k,s,n,t,metrics in logits:
  assert (c,k,n)==('0','greedy','151936')
  values=dict(re.findall(r'(\w+)=([^ ]+)',metrics))
  for key in ('max_abs','max_rel','rms','cosine','margin'):assert key in values and math.isfinite(float(values[key]))
  assert float(values['cosine'])>=.999 and int(values['top5'])>=4 and values['nan']==values['inf']=='0'
 return records,layers,ops

def build(raw,identity):
 records,layers,ops=parse(raw)
 groups={}
 for strategy in ('snapshot','direct'):
  rows=[r for r in records if r['strategy']==strategy];assert len(rows)==3
  groups[strategy]={k:{'median':statistics.median(r[k] for r in rows),'p95':percentile([r[k] for r in rows],.95)} for k in COLUMNS[2:]}
 text=raw.decode().replace('\r','')
 create_rows=re.findall(r'^5B56_CREATE (.+)$',text,re.M);assert len(create_rows)==1
 create=dict(re.findall(r'(\w+)=([^ ]+)',create_rows[0]));assert create['shared_once']=='1' and create['cache']=='resident_weights'
 for key in ('open_ns','create_ns','pack_ns','upload_ns','map_ns','upload_bytes','verify_ns'):create[key]=int(create[key]);assert create[key]>0
 assert sum(create[k] for k in ('pack_ns','upload_ns','map_ns','verify_ns'))<=create['create_ns']
 # 普通模型Create只上传包/权重；推理各桶完整覆盖COPY，Destroy只解除映射。
 # 差分保留小norm/bias及code的首次H2D字节，不把provider矩阵计量冒充全部。
 copy_total=re.findall(r'^copy_bytes (\d+)$',text,re.M);assert len(copy_total)==1
 create['all_initial_h2d_bytes']=int(copy_total[0])-sum(r['copy_bytes'] for r in layers)
 assert create['all_initial_h2d_bytes']>=create['upload_bytes']
 numerical=[]
 for line in re.findall(r'^5B34_LOGITS (.+) PASS$',text,re.M):
  row=dict(re.findall(r'(\w+)=([^ ]+)',line));numerical.append({k:(v if k=='kind' else float(v) if k in ('max_abs','max_rel','rms','cosine','margin') else int(v)) for k,v in row.items()})
 ratio=groups['snapshot']['total_ns']['median']/groups['direct']['total_ns']['median']
 return {'format':'gpgpu-qwen-performance-v1','identity':identity,'create':create,'records':records,'numerical':numerical,'layers':layers,'operators':ops,'summary':groups,'snapshot_over_direct':ratio,
         'result':'positive' if ratio>1 else 'negative','log_sha256':hashlib.sha256(raw).hexdigest(),'guest_memory':{k:int(v) for k,v in re.findall(r'(\w+)=(\d+)',re.findall(r'^5B56_MEMORY (.+)$',text,re.M)[0])},
         'notes':['同一guest共享首次Create/驻留权重；每轮重做prefill并重置逻辑KV；不丢弃首轮',
                  'Hello prefill只有1 token，不能外推长prompt；每轮生成8 token、7次decode',
                  'total包含独立CPU数值核对与观测器；另列prefill/decode/同步，不能相加重叠计数',
                  'run_ns是发布到完成墙钟，fast_macs/bytes是工作量；未测纯数学循环独占时间',
                  '三轮p95为线性插值描述统计，不能当作生产SLA；TCG未绑核、不代表真实GPU']}
def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--log',type=pathlib.Path,required=True);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args()
 raw=a.log.read_bytes();meta=json.loads(a.log.with_suffix('.json').read_text());assert hashlib.sha256(raw).hexdigest()==meta['log_sha256']
 result=build(raw,meta);a.output.mkdir(parents=True,exist_ok=False)
 (a.output/'performance.json').write_text(json.dumps(result,ensure_ascii=False,indent=2)+'\n')
 with (a.output/'raw.csv').open('w',newline='') as f:
  w=csv.DictWriter(f,fieldnames=COLUMNS,extrasaction='ignore');w.writeheader();w.writerows(result['records'])
 print('5B56_PERFORMANCE=PASS',result['snapshot_over_direct'],result['result'])
if __name__=='__main__':main()
