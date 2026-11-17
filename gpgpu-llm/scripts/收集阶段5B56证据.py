#!/usr/bin/env python3
"""冻结5B-5/6限定证据。所有门禁先验证再创建输出目录；保留raw字节、失败、
各轮真实artifact和父HEAD，不回填历史身份，不把仍运行的日志当成通过。
大型模型/根盘/ELF/module留在build，Git只保存来源、SHA、原始日志与报告。
"""
import argparse,datetime,hashlib,importlib.util,json,pathlib,re,shutil,statistics,subprocess,sys,tempfile
WORK=pathlib.Path(__file__).resolve().parents[3];STACK=WORK/'gpgpu-software-stack';LLM=STACK/'gpgpu-llm'
sys.path.insert(0,str(LLM/'tools'))
from qwen_performance_report import build,percentile

def sha(path):
 h=hashlib.sha256()
 with path.open('rb') as f:
  for block in iter(lambda:f.read(4<<20),b''):h.update(block)
 return h.hexdigest()
def load_module(path,name):
 spec=importlib.util.spec_from_file_location(name,path);m=importlib.util.module_from_spec(spec);spec.loader.exec_module(m);return m
RUNNER=load_module(LLM/'scripts/运行阶段5B56验收.py','runner')
def checked(stem,suite,diagnostic=False):
 p=pathlib.Path('/tmp')/(stem+'.log');meta=json.loads(p.with_suffix('.json').read_text());raw=p.read_bytes()
 assert meta['suite']==suite and meta['diagnostic']==diagnostic and sha(p)==meta['log_sha256']
 assert meta['lock_sha256']==sha(LLM/'config/qwen-performance-managed-v2.json')
 timeout=7200 if suite=='perf' else 1800;assert 0<meta['seconds']<timeout
 text=raw.decode().replace('\r','');summary=RUNNER.validate(text,suite,diagnostic)
 # 根盘本身始终只做快照；可直接核对启动时保存的不可变文件。
 for name,identity in meta['artifacts'].items():
  if '/runs/' in name or name.startswith('linux-7.2/') or name.endswith('qemu-system-x86_64'):
   source=WORK/name;assert source.stat().st_size==identity['bytes'] and sha(source)==identity['sha256'],name
 # 验证root里真正加载的ELF/module，而不是比对后来已被重编覆盖的build文件。
 program={'perf':'gpgpu-qwen-bench','managed':'gpgpu-qwen-managed','life':'gpgpu-prefetch-start-life','regression':'gpgpu-runtime-regression','tiny':'gpgpu-direct-tiny-test'}[suite]
 root_image=next(WORK/k for k in meta['artifacts'] if '/runs/' in k)
 with tempfile.TemporaryDirectory(prefix='gpgpu-5b56-identity-',dir='/tmp') as folder:
  for inside,suffix in ((program,program+('-debug' if diagnostic else '')),('gpgpu_accel.ko','gpgpu_accel.ko')):
   target=pathlib.Path(folder)/inside
   result=subprocess.run(['debugfs','-R',f'dump /{inside} {target}',str(root_image)],capture_output=True,text=True)
   expected=next(v for k,v in meta['artifacts'].items() if pathlib.Path(k).name==suffix)
   assert result.returncode==0 and target.stat().st_size==expected['bytes'] and sha(target)==expected['sha256'],inside
 return {'name':stem,'checked':summary,'run':meta},text

def main():
 p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args();assert not a.output.exists()
 # 此清单是本轮实际入口，不接受任意旧PASS填充缺失的本轮门禁。
 runs=[];texts={}
 specs=[('gpgpu-5b56-perf-debug-first','perf',True),('gpgpu-5b56-perf-normal-final','perf',False),
  *[(f'gpgpu-5b56-managed-isolated-{i}','managed',False) for i in range(3)],
  ('gpgpu-5b56-managed-residency-debug-final','managed',True),('gpgpu-5b56-life-gate-normal','life',False),
  ('gpgpu-5b56-life-gate-debug','life',True),('gpgpu-5b56-regression-normal-first','regression',False),
  ('gpgpu-5b56-regression-debug','regression',True),('gpgpu-5b56-direct-tiny-normal','tiny',False),
  ('gpgpu-5b56-direct-tiny-debug','tiny',True)]
 for name,suite,diagnostic in specs:
  run,text=checked(name,suite,diagnostic);runs.append(run);texts[name]=text
 performance=build(pathlib.Path('/tmp/gpgpu-5b56-perf-normal-final.log').read_bytes(),runs[1]['run'])
 identity=runs[1]['run']['identity'];assert identity['guest_vcpu']==2 and identity['guest_ram_bytes']==2<<30
 assert identity['guest_application_threads']==identity['device_numeric_execution_threads']==1
 assert 'tcg,thread=multi' in runs[1]['run']['command']
 model_identity=runs[1]['run']['model_identity'];assert model_identity['image_sha256']==sha(STACK/'gpgpu-accel/build/5b34/model-mixed.ext2')
 # 独占managed样本包括完整输入/权重CPU核对；只读栈无须回迁后再释放。
 managed=[]
 for i in range(3):
  text=texts[f'gpgpu-5b56-managed-isolated-{i}']
  assert re.findall(r'^5B56_RESIDENCY mode=(\d+) resident=0 PASS$',text,re.M)==list(map(str,range(6)))
  final=re.findall(r'^5B56_MANAGED_FINAL mode=(\d+) jobs=(\d+) lifecycle_ns=(\d+) h2d=(\d+) d2h=(\d+) PASS$',text,re.M)
  assert len(final)==6 and [int(x[0]) for x in final]==list(range(6))
  for row,done in zip(runs[2+i]['checked']['rows'],final):
   assert int(done[1])==(2 if row[0]==1 else 1) and int(done[2])>=row[7]+row[8]
   assert int(done[3])>=row[9] and int(done[4])>=row[10]
   managed.append({'round':i,'mode':row[0],'m':row[1],'faults':row[2],'prepared':row[3],'prep_ns':row[4],
      'private_ptes':row[5],'setup_ns':row[6],'compute_and_wait_ns':row[7],'cpu_check_c_ns':row[8],
      'h2d_until_c':row[9],'d2h_until_c':row[10],'peak_pin_since_probe':row[11],'retries':row[12],
      'jobs_in_lifecycle':int(done[1]),'lifecycle_ns':int(done[2]),'final_h2d':int(done[3]),'final_d2h':int(done[4])})
 host=json.loads((LLM/'build/5b56/host-phases/host-phases.json').read_text());assert len(host['records'])==3 and host['threads']==1
 assert host['source_sha256']==sha(LLM/'tools/qwen_host_phases.py')
 for i,row in enumerate(host['records']):
  assert row['round']==i and row['ns']>0 and row['model_sha256']=='de2323bcd3eaad2df5b243169a8d163c711f6e20df3bd0ca2583b45599c9a6aa'
 decode=json.loads((LLM/'build/5b56/gpu-text-decode.json').read_text());assert len(decode['records'])==6
 assert decode['source_log_sha256']==performance['log_sha256'] and decode['source_sha256']==sha(LLM/'tools/qwen_decode_performance.py')
 actual=[11,358,1079,4460,311,1855,264,729];assert all(r['gpu_ids']==actual and r['decode_ns']>0 for r in decode['records'])
 fragment=json.loads((LLM/'build/5b56/fragment-v2/fragment.json').read_text());assert fragment['arena_pages']==46 and fragment['stack_page']==45
 assert fragment['generator_sha256']==sha(LLM/'tools/qwen_managed_fragment.py') and fragment['fixture']['sha256']==sha(LLM/'build/5b56/fragment-v2/fragment.bin')
 # 历史证据不可变；不把本轮代码hash写回5B34。
 assert sha(STACK/'docs/实验记录/阶段5B34/manifest.json')=='fa68c9ecc5f196f170e0daf838475d98799867ae2b76b3bc2178f16c6b518b81'
 qtest=pathlib.Path('/tmp/gpgpu-5b56-qtest-final.log').read_text()
 for marker in ('17/17 tests passed','14/14 tests passed','49/49 tests passed','35/35 tests passed','6/6 tests passed','8/8 tests passed'):assert marker in qtest
 for stem,marker in [('runtime-reviewed','runtime CPU值快照'),('lifetime-host-reviewed','Ran 3 tests'),('host-final-check','FIXTURE_COUNTS accepted=3 rejected=85 executions=88'),('parser-final9','Ran 3 tests'),('runtime-final-backends','5B56_LEGACY_EXTENSIONS=PASS symbols=3 unsupported=explicit')]:
  text=pathlib.Path('/tmp/gpgpu-5b56-'+stem+'.log').read_text();assert marker in text and not re.search(r'^FAILED|^make: \*\*\*',text,re.M),stem
 # 验证完再拷贝，日志始终按字节保存CRLF；collector自己的stdout请用另一个前缀。
 a.output.mkdir(parents=True);(a.output/'logs').mkdir();files={}
 def copy(source,target):
  dest=a.output/target;dest.parent.mkdir(parents=True,exist_ok=True);shutil.copyfile(source,dest)
  assert source.read_bytes()==dest.read_bytes();files[target]={'bytes':dest.stat().st_size,'sha256':sha(dest)}
 for path in sorted(pathlib.Path('/tmp').glob('gpgpu-5b56-*')):
  if path.is_file() and not path.is_symlink() and path.suffix in ('.log','.json'):copy(path,'logs/'+path.name)
 for name in ('qwen-performance-managed-v1.json','qwen-performance-managed-v2.json'):copy(LLM/'config'/name,name)
 for name in ('fragment','fragment-v2'):copy(LLM/f'build/5b56/{name}/fragment.json',name+'.json')
 copy(LLM/'build/5b56/host-phases/host-phases.json','host-phases.json')
 for i in range(3):copy(LLM/f'build/5b56/host-phases/export-{i}/model.json',f'host-export-{i}.json')
 copy(LLM/'build/5b56/gpu-text-decode.json','gpu-text-decode.json')
 copy(LLM/'build/5b56/performance-final/raw.csv','raw.csv')
 (a.output/'performance.json').write_text(json.dumps(performance,ensure_ascii=False,indent=2)+'\n')
 (a.output/'managed.json').write_text(json.dumps(managed,ensure_ascii=False,indent=2)+'\n')
 with (a.output/'managed.csv').open('w',newline='') as f:
  import csv
  writer=csv.DictWriter(f,fieldnames=list(managed[0]));writer.writeheader();writer.writerows(managed)
 # 当前源码清单与每轮启动源码清单分开；较早完整诊断不虚构启动时源码hash。
 source={}
 for folder in ('gpgpu-accel','gpgpu-runtime','gpgpu-ops','gpgpu-llm','include'):
  for path in (STACK/folder).rglob('*'):
   if path.is_file() and 'build' not in path.relative_to(STACK).parts and '__pycache__' not in path.parts and (path.suffix in ('.c','.h','.py','.sh','.json') or path.name=='Makefile'):source[str(path.relative_to(STACK))]=sha(path)
 # primary必须对应最终产品源码；追加说明/host工具不伪装成已编译入ELF。
 for name in ('gpgpu-runtime/gpgpu_runtime.c','gpgpu-ops/operators.c','gpgpu-llm/llm.c','gpgpu-llm/qwen_storage.c','gpgpu-accel/gpgpu_userptr.c','gpgpu-accel/gpgpu_fault.c'):
  assert runs[1]['run']['source_identity'][name]==source[name],name
 parents={repo:subprocess.check_output(['git','rev-parse','HEAD'],cwd=WORK/repo,text=True).strip() for repo in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy')}
 failures=[{'id':'missing-stack','raw':'gpgpu-5b56-managed-first.log','reason':'首版45数据页未提供正式包栈，contract执行前拒绝；v2补为46页，门禁不变'},
  {'id':'snapshot-environment','raw':['gpgpu-5b56-managed-second.log','gpgpu-5b56-managed-third.log'],'reason':'var/tmp快照临时文件只读，guest未启动'},
  {'id':'gate-window','raw':'gpgpu-5b56-life-final-debug.log','reason':'8项输出PASS但fallback=1，strict host拒绝；修复新gate6并补单页超时2项'},
  {'id':'serial-echo','raw':'gpgpu-5b56-managed-residency-debug.log','reason':'命令回显含else分支DIAGNOSTIC_FAIL，host子串检查误拒绝；实际符号与resident检查通过。关闭回显独立握手并按输出行检查后复测'},
  {'id':'lsan-environment','raw':'gpgpu-5b56-lifetime-host-first.log','reason':'ptrace环境限制；最终ASan/UBSan/LSan均开启重跑通过'},
  {'id':'qtest-environment','raw':'gpgpu-5b56-qtest-all.log','reason':'本地Unix socket受限导致0/17；摘要保留，构建目录逐题失败日志后被重跑覆盖，不伪造原日志'},
  {'id':'legacy-link','raw':'gpgpu-5b56-legacy-link-before.log','reason':'旧legacy实现缺新公共API的三个符号；独立链接复现后，补明确INVALID拒绝stub并纳入host check'},
  {'id':'shared-register-macro','raw':'gpgpu-5b56-deploy-third.log','reason':'CAPS宏原在drv.c局部，debugfs编译不可见；移入共同头文件，未补第二个魔数'}]
 notes=['初版完整诊断ELF使用同一参数/数学路径、最初观察器；其启动源码hash未保存，明确为null，不回填最终源码。实际kernel/module/ELF/root身份均保留。',
  '之后仅补verify/BO分配/方向等观测与未被普通模型使用的gate6超时边界；最终产物另通过正常/实际KASAN-lockdep完整tiny及managed生命周期。普通六轮A/B全部采用最终产物。',
  '公共头的新符号在legacy后端补齐明确INVALID的拒绝stub；未链接进accel模型ELF，独立链接回归不计模型性能。',
  '三轮managed-isolated在普通A/B结束后独占顺序运行；早期与诊断guest并发的功能样本仅作补充，不混作受控性能。',
  '阶段4.5跳过，5B-7/8未完成；不替换历史5B34父HEAD、日志或资产。']
 manifest={'format':'gpgpu-5b56-evidence-v1','created_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),'parent_heads':parents,
  'runs':runs,'primary_normal_fast':124944,'full_debug_fast':20824,'fragment_mac_per_guest':559104,'qtest':129,
  'source':source,'files':files,'failures':failures,'notes':notes,'full_debug_start_source_identity':None}
 # 派生报告也纳入hash；manifest不自包含，避免自指SHA。
 for name in ('performance.json','managed.json','managed.csv'):manifest['files'][name]={'bytes':(a.output/name).stat().st_size,'sha256':sha(a.output/name)}
 lines=['# 阶段5B-5/6冻结证据','','[原始六轮CSV](raw.csv) · [性能JSON](performance.json) · [managed三轮](managed.json) · [版本/来源清单](manifest.json) · [实际GPU文本解码](gpu-text-decode.json)',
  '','同一完整原24层mixed模型、Hello输入、固定8步。普通六轮为snapshot/direct/direct/snapshot/snapshot/direct，双方各三轮；KASAN/lockdep数据另分组。',
  '','|策略|warm 8步 median秒|p95秒|7次decode median秒|参数submit median秒|wait median秒|BO分配 median|COPY median|',
  '|---|---:|---:|---:|---:|---:|---:|---:|']
 for strategy in ('snapshot','direct'):
  group=performance['summary'][strategy];warm=[r['prefill_ns']+r['decode_ns'] for r in performance['records'] if r['strategy']==strategy]
  lines.append(f"|{strategy}|{statistics.median(warm)/1e9:.3f}|{percentile(warm,.95)/1e9:.3f}|{group['decode_ns']['median']/1e9:.3f}|{group['submit_ns']['median']/1e9:.3f}|{group['wait_ns']['median']/1e9:.3f}|{group['allocations']['median']:.0f}|{group['copies']['median']:.0f}|")
 lines+=['',f"总时延median snapshot/direct={performance['snapshot_over_direct']:.4f}，本机结果为{performance['result']}；保留全部原始轮次，不据此外推真实GPU。Create与CPU导出/解码见各JSON，Create只做一次、没有偏算给A。",
  '','|模式|三轮fault|准备页|PRIVATE PTE|计算+Wait median ms|', '|---|---|---|---|---:|']
 for mode in range(6):
  rows=[r for r in managed if r['mode']==mode]
  lines.append(f"|{mode}|{[r['faults'] for r in rows]}|{[r['prepared'] for r in rows]}|{[r['private_ptes'] for r in rows]}|{statistics.median(r['compute_and_wait_ns'] for r in rows)/1e6:.3f}|")
 lines+=['','peak_pin_since_probe是实验整体高水位，不冒称每个PRIVATE模式都GUP了46页。mode1生命周期含第二任务，不能与单任务样本直接比总耗时。栈页释放可直接丢弃，所以H2D46页、A/W/C回迁45页是正确结果。',
  '', '失败分类、初版完整诊断与最终观察器的版本差异见manifest.notes/failures；没有把不同ELF或旧父HEAD混成最终源码通过。普通模型无HMM依赖，片段才启用受控PRIVATE实验。']
 (a.output/'README.md').write_text('\n'.join(lines)+'\n')
 manifest['files']['README.md']={'bytes':(a.output/'README.md').stat().st_size,'sha256':sha(a.output/'README.md')}
 (a.output/'manifest.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
 print('5B56_FREEZE=PASS',a.output,'primary_fast=124944 debug_fast=20824 qtest=129',flush=True)
if __name__=='__main__':main()
