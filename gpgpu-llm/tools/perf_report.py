#!/usr/bin/env python3
"""首版模型/算子性能报告。只读取已经验收的原始串口，不制造计时数据。
普通与诊断分组，完整三轮保留；prefill包含首token argmax/下载，decode
是后续7次调用总时间，不宣称纯设备时间，也不把tiny token/s当Qwen速度。
"""
import argparse,hashlib,json,pathlib,re,statistics,subprocess
ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--run-dir',type=pathlib.Path,required=True)
a=p.parse_args()
required=json.loads((ROOT/'gpgpu-software-stack/gpgpu-ops/config/benchmark-fields-v1.json').read_text())['required']
registry=json.loads((ROOT/'gpgpu-software-stack/gpgpu-ops/config/kernel-registry-v1.json').read_text())['entries']
ids=[4,5,6,7,8,10,11,12,13,16];hashes={str(e['id']):e.get('sha256') for e in registry if e['id'] in ids}
cpu=next(line.split(':',1)[1].strip() for line in pathlib.Path('/proc/cpuinfo').read_text().splitlines() if line.startswith('model name'))
def head(repo):return subprocess.check_output(['git','-C',str(ROOT/repo),'rev-parse','HEAD'],text=True).strip()+'+working-tree'
rows=[];summary=[]
for kind,name,diagnostic in [('normal-fast','tiny-fast.log',False),('normal-builtin','tiny-builtin.log',False),('diagnostic-fast','tiny-debug.log',True)]:
    path=a.run_dir/name;raw=path.read_bytes();text=raw.decode(errors='replace').replace('\r','')
    backend=int(re.search(r'^5A78_BACKEND=(\d+)$',text,re.M)[1]);actual='fast' if backend==2 else 'builtin'
    assert '\n5A78_GUEST=PASS\n' in text
    release=re.search(r'Linux version (\S+)',text)[1]
    for line in text.splitlines():
        if not line.startswith('5A78_BENCH '):continue
        data=dict(re.findall(r'(\w+)=([0-9.e+-]+)',line));layer=int(data['layers']);round=int(data['round'])
        row={key:None for key in required}
        row.update(run_id=kind,case_id=f'tiny-{layer}-greedy',seed='0x5a780001',kernel_abi='1.0',kernel_id=None,
            package_sha256=None,dtype='FP32',shape={'layers':layer,'H':8,'F':12,'V':17,'Hq':2,'Hkv':1,'D':4,'prompt':3,'new_tokens':8},
            layout='output-major weights; token/head/dim KV',scale_format='none',backend_requested=actual,backend_actual=actual,
            vram_bytes=64<<20,guest_ram_bytes=2<<30,host_cpu=cpu,qemu_revision=head('qemu-camp-2026-exper-Mryzyyzy'),
            software_revision=head('gpgpu-software-stack'),kernel_release=release,diagnostic=diagnostic,
            warm_definition='resident weights and persistent sessions; logical KV reset before every round; no round discarded',
            round=round,end_to_end_ns=int(data['total_ns']),max_abs_error=float(data['max_abs']),nan_count=0,inf_count=0,
            h2d_bytes=int(data['h2d']),d2h_bytes=int(data['d2h']))
        row.update(kernel_ids=ids,package_sha256_by_id=hashes,prefill_ns=int(data['prefill_ns']),decode_total_ns=int(data['decode_total_ns']),decode_calls=7,
            dispatches=int(data['dispatches']),peak_vram_bo_bytes=int(data['peak_vram']),peak_system_bo_bytes=int(data['peak_system']),
            arena_bytes=int(data['arena']),kv_written_bytes=int(data['kv_bytes']),log_sha256=hashlib.sha256(raw).hexdigest(),
            null_reasons={'kernel_id/package_sha256':'composite graph, see kernel_ids/package_sha256_by_id',
                          'pack/upload/compute/wait/download':'not separately timed in layer executor; included in end-to-end',
                          'max_rel_error/rms_error/worst_index':'generation exports max_abs only; trace cases export separate relative/RMS',
                          'scratch_peak_bytes/faults':'not sampled per round; aggregate diagnostic counters in serial',
                          'fallback_reason':'none: fast counts5499/fallback0; builtin explicit baseline'})
        assert row['prefill_ns']+row['decode_total_ns']==row['end_to_end_ns']
        assert row['dispatches']==8*(4+20*layer)
        rows.append(row)
    for layer in (1,2,4):
        group=[r for r in rows if r['run_id']==kind and r['shape']['layers']==layer]
        assert sorted(r['round'] for r in group)==[0,1,2]
        summary.append({'run_id':kind,'layers':layer,'rounds':3,'median_prefill_ms':statistics.median(r['prefill_ns'] for r in group)/1e6,
            'median_decode_call_ms':statistics.median(r['decode_total_ns']/7 for r in group)/1e6,
            'median_e2e_ms':statistics.median(r['end_to_end_ns'] for r in group)/1e6,'peak_vram_bo_bytes':max(r['peak_vram_bo_bytes'] for r in group)})
assert len(rows)==27
old=(a.run_dir/'old-ops.log').read_text();operator=[]
for line in old.splitlines():
    if line.startswith('5A56_BENCH '):operator.append({'case_id':line.split()[1],**dict(re.findall(r'(\w+)=([0-9.e+-]+)',line))})
assert len(operator)==72
report={'format':'gpgpu-5a-performance-v1','records':rows,'summary':summary,'operator_ab':operator,
        'notes':['normal guest runs sequentially in complete gate; host unpinned','tiny synthetic tokens, not trained language quality','null fields are unmeasured, not zero','operator A/B raw units inherited from 5A56 bench; full original log retained']}
(a.run_dir/'performance.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
lines=['# 阶段5A首版性能报告','','所有三轮原始样本见[performance.json](performance.json)，普通/诊断严格分组。TCG/宿主未绑核；不能外推真实GPU或Qwen吞吐。',
       '', '|组|层数|prefill中位ms|每decode调用中位ms|端到端中位ms|VRAM BO峰值B|','|---|---:|---:|---:|---:|---:|']
for r in summary:lines.append(f"|{r['run_id']}|{r['layers']}|{r['median_prefill_ms']:.3f}|{r['median_decode_call_ms']:.3f}|{r['median_e2e_ms']:.3f}|{r['peak_vram_bo_bytes']}|")
lines += ['','prefill包含整个3-token前缀、head/argmax与下载；decode为后7次调用，端到端包含CPU结果检查/少量输出。权重/session常驻，Reset逻辑KV后复用。Create耗时未计入，不伪造TTFT。',
          '','另有本轮72条算子A/B样本，保留cache/单双buffer、融合/arena、全score/online；不因无收益删掉记录。其物理BO高水位不是宿主RSS，也不包括所有KMD页表。']
(a.run_dir/'性能报告.md').write_text('\n'.join(lines)+'\n')
print('5A78_PERFORMANCE=PASS tiny=27 operator=72')
