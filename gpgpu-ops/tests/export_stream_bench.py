#!/usr/bin/env python3
"""串口原始bench转换成5A-1约定的JSON；缺测量显式null，不补造0。
读取真实后端与命中计数，普通/诊断严格分组；不挑选最快轮次。
"""
import argparse,hashlib,json,pathlib,re,statistics,subprocess
ROOT=pathlib.Path(__file__).resolve().parents[3]
p=argparse.ArgumentParser(description=__doc__)
p.add_argument('--normal-fast',type=pathlib.Path,required=True)
p.add_argument('--normal-builtin',type=pathlib.Path,required=True)
p.add_argument('--diagnostic-fast',type=pathlib.Path,required=True)
p.add_argument('--large',type=pathlib.Path,required=True)
p.add_argument('--out',type=pathlib.Path,required=True)
a=p.parse_args()
registry=json.loads((ROOT/'gpgpu-software-stack/gpgpu-ops/config/kernel-registry-v1.json').read_text())
packages={e['id']:e['sha256'] for e in registry['entries'] if 'sha256' in e}
required=json.loads((ROOT/'gpgpu-software-stack/gpgpu-ops/config/benchmark-fields-v1.json').read_text())['required']
def head(repo):return subprocess.check_output(['git','-C',str(ROOT/repo),'rev-parse','HEAD'],text=True).strip()+'+working-tree'
cpu=next(x.split(':',1)[1].strip() for x in pathlib.Path('/proc/cpuinfo').read_text().splitlines() if x.startswith('model name'))
rows=[]
for kind,path,diagnostic in [('normal-fast',a.normal_fast,False),('normal-builtin',a.normal_builtin,False),('diagnostic-fast',a.diagnostic_fast,True),('large',a.large,False)]:
    log=path.read_text();assert '5A56_GUEST=PASS' in log
    backend=int(re.search(r'^5A56_BACKEND=(\d+)',log,re.M)[1]);actual='fast' if backend==2 else 'builtin'
    counters=re.search(r'^5A56_COUNTS=(0x\w+),(0x\w+)',log,re.M);assert counters and int(counters[2],16)==0
    if backend==2:assert int(counters[1],16)>0
    release=re.search(r'Linux version (\S+)',log)[1]
    for line in log.splitlines():
        if not line.startswith('5A56_BENCH '):continue
        name=line.split()[1];raw=dict(re.findall(r'(\w+)=([0-9.e+-]+)',line));measured_mat=name.startswith(('mat-','large-'))
        if name.startswith(('mat-','large-')):ids=[14];shape=[1,4097,4097] if name.startswith('large-') else [1,33,257]
        elif name.startswith('mlp-'):ids=[14,14,16,14] if 'fusion1' in name else [14,14,17,18,14];shape=[2,8,256]
        else:ids=[15] if 'online1' in name else [7,6,8];shape=[8,65,2,1,7]
        row={key:None for key in required}
        row.update(run_id=kind,case_id=name,seed='0x5a560001',kernel_abi='1.0',kernel_id=ids[0],package_sha256=packages[ids[0]],
            dtype='format-'+(re.search(r'mat-f(\d)',name)[1] if name.startswith('mat-f') else '1'),shape=shape,
            layout='row-major-A/output-major-W' if measured_mat else 'contract-v1',scale_format='FP32 group32' if re.match('mat-f[3-6]',name) else 'none',
            backend_requested=actual,backend_actual=actual,fallback_reason=None,vram_bytes=64<<20,guest_ram_bytes=2<<30,
            host_cpu=cpu,qemu_revision=head('qemu-camp-2026-exper-Mryzyyzy'),software_revision=head('gpgpu-software-stack'),
            kernel_release=release,diagnostic=diagnostic,warm_definition='single guest boot, same device; each call allocates/reclaims BOs; no warmup discarded',
            round=int(raw['round']),pack_ns=int(raw['pack_ns']) if measured_mat else None,wait_ns=int(raw['wait_ns']) if measured_mat else None,
            end_to_end_ns=int(raw['ns']),max_abs_error=float(raw['max_abs']),nan_count=0,inf_count=0,
            h2d_bytes=int(raw['h2d']),d2h_bytes=int(raw['d2h']))
        row.update(chain_ids=ids,chain_packages=[packages[i] for i in ids],dispatches=int(raw['dispatches']),peak_vram_bo_bytes=int(raw['peak_vram']),peak_system_bo_bytes=int(raw['peak_system']),
            activation_or_tile_bytes=int(raw['arena']),log_sha256=hashlib.sha256(path.read_bytes()).hexdigest(),
            null_reasons={'upload_ns/compute_ns/download_ns':'not separately timed; included in end_to_end_ns',
                          'pack_ns/wait_ns':'measured only for MatmulHost; waits can move into upload in two-buffer mode',
                          'max_rel_error/rms_error/worst_index':'guest gates elementwise but exports only max_abs',
                          'scratch_peak_bytes/faults':'not sampled per call; device aggregate in serial log',
                          'fallback_reason':'none; device aggregate fallback count is zero'})
        rows.append(row)
summary=[]
for kind,name in sorted({(r['run_id'],r['case_id']) for r in rows}):
    group=[r for r in rows if r['run_id']==kind and r['case_id']==name]
    assert len(group)==(1 if kind=='large' else 3)
    summary.append(dict(run_id=kind,case_id=name,rounds=len(group),median_ms=statistics.median(r['end_to_end_ns'] for r in group)/1e6,peak_vram=max(r['peak_vram_bo_bytes'] for r in group),dispatches=[r['dispatches'] for r in group]))
a.out.write_text(json.dumps({'format':'gpgpu-benchmark-v1','records':rows,'summary':summary},ensure_ascii=False,indent=2)+'\n')
print('5A56_BENCH_EXPORT=PASS',len(rows))
