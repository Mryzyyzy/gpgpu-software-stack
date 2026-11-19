#!/usr/bin/env python3
"""所有完整门禁结束后一次冻结证据；缺任意运行则失败，不从部分日志凑PASS。

仅复制文本/小清单，不提交权重、镜像或二进制。原始日志按字节保存；本脚本
不会改写历史阶段。每轮已运行ELF取启动时manifest，不能拿当前重编产物替代。
"""
import argparse
import ast
import csv
import datetime
import hashlib
import importlib.util
import io
import json
import math
import pathlib
import re
import shlex
import shutil
import subprocess
import tempfile

ROOT=pathlib.Path(__file__).resolve().parents[3]
STACK=ROOT/'gpgpu-software-stack'
LLM=STACK/'gpgpu-llm'
spec=importlib.util.spec_from_file_location('full_runner',LLM/'scripts/运行阶段5B34验收.py')
runner=importlib.util.module_from_spec(spec);spec.loader.exec_module(runner)
PARENTS={'GPU-guide':'a935150cffa7530a53648c8447bf5e057867bd4a',
         'gpgpu-software-stack':'edd913c01157240054629e1d38cc24a2a21ef0ae',
         'qemu-camp-2026-exper-Mryzyyzy':'d4bcb1dbb7993a73c38f5a4cc7acd5edb4d303fc'}
# 每项是独立启动、真实生成并退出的guest；诊断项另外覆盖64MiB FP32。
RUNS=[('fp32-case0','fp32',0,'both',3,False,'resident','4G'),
      ('fp32-resident-case1','fp32',1,'both',3,False,'resident','4G'),
      ('fp32-resident-case2','fp32',2,'both',3,False,'resident','4G'),
      *[(f'mixed-cost-case{i}','mixed',i,'both',1,False,'stream','64M') for i in range(3)],
      ('fp32-stream-debug-final','fp32',0,'greedy',1,True,'stream','64M'),
      ('mixed-debug-window-final','mixed',2,'greedy',1,True,'resident','4G')]

def command(*args,cwd=None):
    return subprocess.check_output(args,cwd=cwd,text=True).strip()

def raw_text(path,validated):
    """校验时留存原始字节的摘要，复制时再次核对；文本解析不改写原文件。"""
    raw=path.read_bytes();digest=hashlib.sha256(raw).hexdigest()
    if path in validated:assert validated[path]==digest,('校验期间证据变化',str(path))
    validated[path]=digest
    return raw.decode(errors='strict').replace('\r','')

def no_errors(text,name):
    assert not any(word in text for word in ('Traceback','FAILED (','AssertionError','make: ***','make[1]: ***')),(name,'辅助证据含失败')

def one_value(pattern,text,name):
    values=re.findall(pattern,text,re.M)
    assert len(values)==1,(name,values)
    return values[0]

def collect_run(raw,lock,specification,validated):
    """主集合和额外资源补测均重跑相同 validate，不为资源记录降低生成门禁。"""
    name,profile,ci,mode,rounds,diagnostic,residency,vram=specification
    path=raw/f'gpgpu-5b34-{name}.log'
    manifest=json.loads(raw_text(path.with_suffix('.json'),validated))
    text=raw_text(path,validated)
    checked=runner.validate(text,mode,rounds,[ci],lock['profiles'][profile]['reference'])
    for k,v in checked.items():assert manifest[k]==v,(name,k)
    for k,v in dict(profile=profile,diagnostic=diagnostic,residency=residency,vram=vram).items():assert manifest[k]==v,(name,k)
    assert manifest['lock_sha256']==runner.sha(LLM/'config/qwen-full-v1.json')
    assert manifest['log_sha256']==validated[path]
    assert 0<manifest['seconds']<lock['guest_run_timeout_seconds'] and manifest['qom']['native-rne-vectors']>0
    memory_rows=re.findall(r'^5B34_MEMORY profile=(\d+) maxrss_kib=(\d+) min_available_kib=(\d+) peak_vram=(\d+) peak_system=(\d+) h2d=(\d+) d2h=(\d+)$',text,re.M)
    assert len(memory_rows)==1,name
    memory=dict(zip(('profile','maxrss_kib','min_available_kib','peak_vram','peak_system','h2d','d2h'),map(int,memory_rows[0])))
    assert memory['profile']==int(profile=='mixed') and memory['peak_vram']<=(4<<30 if vram=='4G' else 64<<20)
    if profile=='mixed':
        assert memory['maxrss_kib']<lock['guest_mixed_rss_max_kib']
        assert memory['min_available_kib']>=lock['guest_mixed_available_min_kib']
    numeric=re.findall(r'^5B34_LOGITS .* max_abs=(\S+) max_rel=(\S+) rms=(\S+) worst=\d+ cosine=(\S+) top5=(\d+) margin=(\S+) nan=0 inf=0 PASS$',text,re.M)
    assert len(numeric)==checked['steps'] and all(math.isfinite(float(v)) for row in numeric for v in row)
    errors={'max_abs':max(float(row[0]) for row in numeric),'max_rel':max(float(row[1]) for row in numeric),
            'max_rms':max(float(row[2]) for row in numeric),'min_cosine':min(float(row[3]) for row in numeric),
            'min_top5_overlap':min(int(row[4]) for row in numeric),'min_top1_margin':min(float(row[5]) for row in numeric)}
    events=[line for line in text.splitlines() if any(s in line for s in ('Marking clocksource tsc unstable','Switched to clocksource acpi_pm','Watchdog remote CPU'))]
    return dict(name=name,checked=checked,run=manifest,memory=memory,errors=errors,clocksource_events=events,
                selection={'case':ci,'mode':mode,'rounds':rounds})

def export_reproduction(raw,lock,validated):
    path=raw/'gpgpu-5b34-export-reproduce.json'
    record=json.loads(raw_text(path,validated))
    text=raw_text(raw/'gpgpu-5b34-export-reproduce-final.log',validated)
    no_errors(text,'export-reproduce')
    assert set(record)=={'fp32','mixed'},'复现报告必须同时包含两个profile'
    rows=re.findall(r'^5B34_EXPORT_REPRODUCE_PROFILE=PASS (fp32|mixed) (.+)$',text,re.M)
    assert [profile for profile,_ in rows]==['fp32','mixed'],'复现profile缺失、重复或顺序错误'
    assert text.splitlines()==[f'5B34_EXPORT_REPRODUCE_PROFILE=PASS {profile} {literal}' for profile,literal in rows]+['5B34_EXPORT_REPRODUCE=PASS profiles=2']
    for profile,literal in rows:
        item=record[profile];expected=lock['profiles'][profile]['container']
        assert set(item)=={'bytes','sha256','manifest_equal','manifest_byte_equal'}
        assert item['manifest_equal'] is True and item['manifest_byte_equal'] is True,(profile,'manifest必须逐字节相同')
        assert type(item['bytes']) is int and item['bytes']==expected['bytes'] and item['sha256']==expected['sha256'],profile
        assert ast.literal_eval(literal)==item,(profile,'复现raw log与JSON不一致')
    return {'status':'PASS','profiles':record,'log':'export-reproduce-final.log','report':'export-reproduce.json'}

def reproduction_gate(raw,lock,validated):
    """收集实际双导出脚本的既有PASS报告，不在collector中重新导出模型。"""
    report_path=raw/'gpgpu-5b34-repro-gate-final/report.json'
    report=json.loads(raw_text(report_path,validated))
    text=raw_text(raw/'gpgpu-5b34-repro-gate-final.log',validated)
    no_errors(text,'repro-gate-final')
    assert report['format']=='gpgpu-qwen-full-repro-v1' and report['status']=='PASS' and report['errors']==[]
    assert one_value(r'^\S+ 5B34_FULL_REPRO=PASS profiles=2 report=(.+)$',text,'实际双导出总marker')==str(report_path)
    assert '5B34_FULL_REPRO=FAIL' not in text
    assert [row['profile'] for row in report['profiles']]==['fp32','mixed']
    for row in report['profiles']:
        profile=row['profile'];frozen=lock['profiles'][profile]
        assert row['status']=='PASS' and row['errors']==[] and row['export_returncode']==0
        assert all(row[key] is True for key in ('manifest_bytes_equal','container_bytes_equal','container_sha256_equal'))
        assert row['container_expected']==frozen['container']
        assert row['container_actual']=={key:frozen['container'][key] for key in ('bytes','sha256')}
        expected_manifest=frozen['files']['model.json']
        assert row['manifest_actual']==expected_manifest
        assert {key:row['manifest_expected'][key] for key in ('bytes','sha256')}==expected_manifest
        assert pathlib.Path(row['output']).name=='model.gpq'
    return report,report_path

def host_resources(raw,lock,results,validated):
    # 新旧FP32资源补测均独立validate，全部排除于primary总数之外。
    fp32_runs={}
    for name in ('fp32-host-memory-final','fp32-host-memory-window-final'):
        fp32=collect_run(raw,lock,(name,'fp32',0,'greedy',1,False,'resident','4G'),validated)
        assert fp32['checked']==dict(sequences=1,steps=8,fast_dispatches=12304,fallback=0)
        manifest=fp32['run']
        for key in ('host_maxrss_kib','host_user_seconds','host_system_seconds'):
            assert type(manifest[key]) in (int,float) and math.isfinite(manifest[key]) and manifest[key]>0,key
        assert type(manifest['host_maxrss_kib']) is int
        # 旧测量保留原精确值；新版只取其已完成manifest，不把历史值当成预期或补入新JSON。
        if name=='fp32-host-memory-final':
            for key,expected in (('host_maxrss_kib',4367900),('host_user_seconds',517.486952),('host_system_seconds',30.124609)):
                assert manifest[key]==expected,key
        assert manifest['guest_ram']=='4G'
        cmd=manifest['qemu_command']
        assert cmd[cmd.index('-m')+1]=='4G' and '-snapshot' in cmd and 'q35,hpet=off' in cmd
        assert any(arg.startswith('gpgpu,') and 'vram_size=4G,' in arg and 'compute-backend=fast,' in arg for arg in cmd)
        artifacts=manifest['artifacts']
        expected_artifacts={'gpgpu-software-stack/gpgpu-accel/build/5b34/gpgpu-qwen-full',
                            'gpgpu-software-stack/gpgpu-accel/build/5b34/module/gpgpu_accel.ko',
                            'gpgpu-software-stack/gpgpu-accel/build/5b34/rootfs.ext2',
                            'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64',
                            'linux-7.2/build-gpgpu-4b0/arch/x86/boot/bzImage'}
        assert set(artifacts)==expected_artifacts
        for item in artifacts.values():
            assert type(item['bytes']) is int and item['bytes']>0 and re.fullmatch('[0-9a-f]{64}',item['sha256'])
        # 只认该轮启动时已记录的artifacts；不把当前build重编后的文件hash补进旧manifest。
        text=raw_text(raw/f'gpgpu-5b34-{name}-runner.log',validated)
        no_errors(text,name+'-runner')
        payload=one_value(r'^5B34_RUNNER=PASS (.+)$',text,'FP32资源补测runner marker')
        assert json.loads(payload)==manifest,'FP32资源补测runner raw与manifest不同'

        fp32_runs[name]=fp32

    reference_runner=raw_text(raw/'gpgpu-5b34-reference-memory-runner.log',validated)
    no_errors(reference_runner,'reference-memory-runner')
    assert reference_runner.splitlines()==['5B34_REFERENCE_MEMORY_REBUILD=PASS exact-reference-json-and-fixture']
    timing=raw_text(raw/'gpgpu-5b34-reference-memory-time.log',validated)
    no_errors(timing,'reference-memory-time')
    assert one_value(r'^\s*Exit status: (\d+)$',timing,'reference exit')=='0'
    peak=int(one_value(r'^\s*Maximum resident set size \(kbytes\): (\d+)$',timing,'reference RSS'))
    assert peak==3214208
    assert not any(mark in timing for mark in ('terminated by signal','non-zero status'))
    ref_command=shlex.split(one_value(r'^\s*Command being timed: "(.+)"$',timing,'reference command'))
    ref_assets=LLM/'build/5b34-reproduce-fixed/fp32'
    assert ref_command==[str(LLM/'build/reference-venv/bin/python'),str(LLM/'tools/qwen_full_reference.py'),
                         '--assets',str(ref_assets),'--original',str(LLM/'build/5b34-reference-memory-original')]
    ref_log=raw_text(raw/'gpgpu-5b34-reference-memory.log',validated)
    no_errors(ref_log,'reference-memory')
    assert one_value(r'^5B34_REFERENCE=(.+)$',ref_log,'reference success')=='PASS 1.0 5.0 0.0'
    greedy=re.findall(r'^(ORIGINAL_GREEDY|PROFILE_GREEDY fp32) (\d+) (\[.+\])$',ref_log,re.M)
    assert [(kind,int(ci)) for kind,ci,_ in greedy]==[(kind,ci) for kind in ('ORIGINAL_GREEDY','PROFILE_GREEDY fp32') for ci in range(3)]
    for _,ci,tokens in greedy:assert ast.literal_eval(tokens)==lock['profiles']['fp32']['reference']['cases'][int(ci)]['generated']
    reference_files={}
    for name in ('reference.json','reference.bin'):
        path=ref_assets/name;expected=lock['profiles']['fp32']['files'][name]
        assert path.stat().st_size==expected['bytes'] and runner.sha(path)==expected['sha256'],name
        reference_files[name]={'bytes':path.stat().st_size,'sha256':expected['sha256']}
    assert json.loads((ref_assets/'reference.json').read_text())==lock['profiles']['fp32']['reference']

    # 新primary必须有本轮自动记录的wait4数据；运行未完成、缺manifest时直接失败。
    window=[row for row in results if row['name']=='mixed-debug-window-final']
    assert len(window)==1 and window[0]['checked']==dict(sequences=1,steps=8,fast_dispatches=26008,fallback=0),'window诊断必须本轮真实通过'
    window_run=window[0]['run']
    assert window_run['guest_ram']=='2G'
    assert type(window_run['host_maxrss_kib']) is int and window_run['host_maxrss_kib']>0
    for key in ('host_user_seconds','host_system_seconds'):
        assert type(window_run[key]) in (int,float) and math.isfinite(window_run[key]) and window_run[key]>0
    window_cmd=window_run['qemu_command']
    assert window_cmd[window_cmd.index('-m')+1]=='2G'
    assert any(arg.startswith('gpgpu,') and 'vram_size=4G,' in arg for arg in window_cmd)
    window_runner=raw_text(raw/'gpgpu-5b34-mixed-debug-window-final-runner.log',validated)
    no_errors(window_runner,'mixed-debug-window-final-runner')
    assert json.loads(one_value(r'^5B34_RUNNER=PASS (.+)$',window_runner,'window runner marker'))==window_run
    # 正常mixed的small-window是新策略补测，不追加进8轮primary或其总dispatch。
    normal=collect_run(raw,lock,('mixed-resident-small-window','mixed',2,'greedy',1,False,'resident','4G'),validated)
    assert normal['checked']==dict(sequences=1,steps=8,fast_dispatches=26008,fallback=0)
    normal_runner=raw_text(raw/'gpgpu-5b34-mixed-resident-small-window-runner.log',validated)
    no_errors(normal_runner,'mixed-resident-small-window-runner')
    assert json.loads(one_value(r'^5B34_RUNNER=PASS (.+)$',normal_runner,'small-window runner marker'))==normal['run']
    return {'fp32_qemu_wait4':{'measurement':'本轮QEMU PID的os.wait4最终rusage','excluded_from_primary_totals':True,'result':fp32_runs['fp32-host-memory-window-final']},
            'fp32_qemu_wait4_history':{'measurement':'历史QEMU PID的os.wait4最终rusage','excluded_from_primary_totals':True,'result':fp32_runs['fp32-host-memory-final']},
            'cpu_reference_time':{'status':'PASS','measurement':'GNU time -v进程退出峰值','exit_status':0,
                                  'maxrss_kib':peak,'command':ref_command,'reference_files':reference_files,
                                  'runner_log':'reference-memory-runner.log','time_log':'reference-memory-time.log'},
            'mixed_diagnostic_window_wait4':{'run':'mixed-debug-window-final','measurement':'本轮QEMU PID的os.wait4最终rusage',
                                             'host_maxrss_kib':window_run['host_maxrss_kib'],
                                             'host_user_seconds':window_run['host_user_seconds'],
                                             'host_system_seconds':window_run['host_system_seconds']},
            'mixed_resident_small_window':{'excluded_from_primary_totals':True,'result':normal},
            'accounting':'新旧FP32各8步/12304 dispatch及普通mixed small-window的8步/26008 dispatch均不加入primary的160步/362408 dispatch；旁路采样不冒充wait4峰值'}

def resident_observation(raw,validated):
    """采样结束只表示观测完整，不代表被观测的resident生成实验通过。"""
    path=raw/'gpgpu-5b34-mixed-debug-resident-hostmem.json'
    if not path.exists():
        assert not path.with_suffix('.csv').exists(),'resident采样有CSV却缺少结束报告'
        return {'status':'NOT_COLLECTED','primary_gate_required':False}
    observation=json.loads(raw_text(path,validated))
    assert observation['format']=='gpgpu-qemu-memory-observation-v1' and observation['unit']=='KiB'
    assert observation['complete'] is True,'存在的resident采样必须结束后才允许冻结'
    assert observation['scope']=='live /proc VmRSS/VmHWM samples; not final wait4 rusage'
    assert observation['stop_reason'] in ('process_exited','process_exited_or_zombie')
    assert type(observation['pid']) is int and observation['pid']>0 and observation['start_ticks'].isdigit()
    assert type(observation['samples']) is int and observation['samples']>0
    assert math.isfinite(observation['elapsed_seconds']) and observation['elapsed_seconds']>0
    assert .1<=observation['interval_seconds']<=60
    sample_text=raw_text(raw/'gpgpu-5b34-mixed-debug-resident-hostmem.csv',validated)
    reader=csv.DictReader(io.StringIO(sample_text))
    assert reader.fieldnames==['seconds','utc','rss_kib','kernel_hwm_kib']
    samples=list(reader);assert len(samples)==observation['samples']
    seconds=[float(row['seconds']) for row in samples]
    assert all(math.isfinite(value) and value>=0 for value in seconds)
    assert all(left<right for left,right in zip(seconds,seconds[1:])) and seconds[-1]<=observation['elapsed_seconds']
    for row in samples:
        assert datetime.datetime.fromisoformat(row['utc']).tzinfo is not None
        assert 0<int(row['rss_kib'])<=int(row['kernel_hwm_kib'])
    assert max(int(row['rss_kib']) for row in samples)==observation['max_sampled_rss_kib']
    assert max(int(row['kernel_hwm_kib']) for row in samples)==observation['max_observed_kernel_hwm_kib']
    return {'status':'OBSERVATION_COMPLETE','primary_gate_required':False,
            'measurement':'live /proc VmRSS/VmHWM采样，非最终wait4 rusage',
            'observation':observation,'raw_samples':'mixed-debug-resident-hostmem.csv'}

def interrupted_resident(raw,validated):
    record=json.loads(raw_text(raw/'gpgpu-5b34-mixed-debug-resident-interrupted.json',validated))
    assert record['status']=='INTERRUPTED_NOT_PASS'
    assert datetime.datetime.fromisoformat(record['time']).tzinfo is not None
    assert 'resident diagnostic large window page-table cost' in record['reason']
    assert record['qom']['native-rne-vectors']>0 and record['qom']['softfloat-rne-vectors']==0
    text=raw_text(raw/'gpgpu-5b34-mixed-debug-resident-final.log',validated)
    failure=raw_text(raw/'gpgpu-5b34-mixed-debug-resident-final-runner.log',validated)
    assert one_value(r'^5B34_MODEL residency=(\d+) storage_required=\d+ layers=24 context=64 profile=1$',text,'resident model')=='2'
    bars=re.findall(r'^(0x[0-9a-f]+) (0x[0-9a-f]+) (0x[0-9a-f]+)$',text,re.M)
    assert len(bars)==7 and int(bars[2][1],16)-int(bars[2][0],16)+1==4<<30
    assert re.findall(r'^5B34_STEP_BEGIN case=(\d+) round=(\d+) kind=(greedy|teacher) step=(\d+) position=\d+$',text,re.M)==[('2','0','greedy','0')]
    assert not re.search(r'^5B34_(?:LOGITS |GUEST=|GUEST_RESULT=|COUNTS=)',text,re.M)
    assert re.findall(r'^AssertionError$',failure,re.M)==['AssertionError'] and '5B34_RUNNER=PASS' not in failure
    assert not (raw/'gpgpu-5b34-mixed-debug-resident-final.json').exists(),'中断运行不应有成功manifest'
    return {'name':'mixed-debug-resident-final','status':'INTERRUPTED_NOT_PASS','profile':'mixed',
            'diagnostic':True,'residency':'resident','vram':'4G','case':2,'mode':'greedy','rounds':1,
            'completed_steps':0,'expected_steps':8,'included_in_primary_totals':False,
            'interruption_record':record,'raw_log':'mixed-debug-resident-final.log',
            'runner_log':'mixed-debug-resident-final-runner.log','annotation':'主控QMP quit停止；不补造成功manifest或退出wait4值',
            'host_observation':resident_observation(raw,validated)}

def failed_mixed_stream(raw,lock,validated):
    """保留已知失败矩阵单元；六步PASS不等于冻结八步配置通过。"""
    text=raw_text(raw/'gpgpu-5b34-mixed-debug-final.log',validated)
    failure=raw_text(raw/'gpgpu-5b34-mixed-debug-final-runner.log',validated)
    assert lock['guest_run_timeout_seconds']==7200
    assert one_value(r'^RuntimeError: (.+)$',failure,'mixed debug stream失败原因')=='冻结7200秒预算内未完成'
    assert one_value(r'^5B34_MODEL residency=(\d+) storage_required=\d+ layers=24 context=64 profile=1$',text,'失败运行model')=='1'
    bars=re.findall(r'^(0x[0-9a-f]+) (0x[0-9a-f]+) (0x[0-9a-f]+)$',text,re.M)
    assert len(bars)==7 and int(bars[2][1],16)-int(bars[2][0],16)+1==64<<20
    rows=re.findall(r'^5B34_LOGITS case=(\d+) round=(\d+) kind=(greedy|teacher) step=(\d+) count=151936 next=(\d+) .+ nan=0 inf=0 PASS$',text,re.M)
    assert len(rows)==len(re.findall(r'^5B34_LOGITS ',text,re.M))==6
    assert [(int(ci),int(rd),kind,int(step)) for ci,rd,kind,step,_ in rows]==[(2,0,'greedy',step) for step in range(6)]
    for ci,_,_,step,token in rows:assert int(token)==lock['profiles']['mixed']['reference']['cases'][int(ci)]['generated'][int(step)]
    assert re.findall(r'^5B34_STEP_BEGIN case=(\d+) round=(\d+) kind=(greedy|teacher) step=(\d+) position=\d+$',text,re.M)==[('2','0','greedy',str(step)) for step in range(7)]
    assert not re.search(r'^5B34_(?:GUEST=|GUEST_RESULT=|COUNTS=)',text,re.M),'不能把成功或另一轮输出拼到失败日志'
    return {'name':'mixed-debug-final','status':'FAILED','profile':'mixed','case':2,'mode':'greedy','rounds':1,
            'diagnostic':True,'residency':'stream','vram':'64M','budget_seconds':7200,'completed_steps':6,
            'expected_steps':8,'failure':'冻结7200秒预算内未完成','included_in_primary_totals':False,
            'raw_log':'mixed-debug-final.log','runner_log':'mixed-debug-final-runner.log',
            'artifact_note':'失败raw日志原样保留；没有成功manifest时不事后补入当前ELF或artifact hash'}

def interrupted_serial(raw,lock,validated):
    """串行stream只完成一步后QMP quit；单步PASS和停止采样均不是整轮PASS。"""
    record=json.loads(raw_text(raw/'gpgpu-5b34-mixed-debug-serial-interrupted.json',validated))
    assert record['status']=='INTERRUPTED_NOT_PASS' and record['completed_steps']==1
    stopped=datetime.datetime.fromisoformat(record['time']);assert stopped.tzinfo is not None
    assert record['qom']=={'native-rne-vectors':427012096,'softfloat-rne-vectors':0}
    text=raw_text(raw/'gpgpu-5b34-mixed-debug-serial-final.log',validated)
    failure=raw_text(raw/'gpgpu-5b34-mixed-debug-serial-final-runner.log',validated)
    assert one_value(r'^5B34_MODEL residency=(\d+) storage_required=\d+ layers=24 context=64 profile=1$',text,'serial中断model')=='1'
    rows=re.findall(r'^5B34_LOGITS case=2 round=0 kind=greedy step=0 count=151936 next=(\d+) .+ nan=0 inf=0 PASS$',text,re.M)
    assert len(rows)==len(re.findall(r'^5B34_LOGITS ',text,re.M))==1
    assert int(rows[0])==lock['profiles']['mixed']['reference']['cases'][2]['generated'][0]
    assert re.findall(r'^5B34_STEP_BEGIN case=(\d+) round=(\d+) kind=(greedy|teacher) step=(\d+) position=\d+$',text,re.M)==[('2','0','greedy','0'),('2','0','greedy','1')]
    assert not re.search(r'^5B34_(?:GUEST=|GUEST_RESULT=|COUNTS=)',text,re.M)
    assert re.findall(r'^AssertionError$',failure,re.M)==['AssertionError'] and '5B34_RUNNER=PASS' not in failure
    assert not (raw/'gpgpu-5b34-mixed-debug-serial-final.json').exists(),'中断serial不能有成功manifest'
    progress=raw_text(raw/'gpgpu-5b34-serial-progress.csv',validated)
    reader=csv.DictReader(io.StringIO(progress))
    assert reader.fieldnames==['utc','observation_seconds','native_rne_vectors','softfloat_rne_vectors','validated_steps']
    samples=list(reader);assert samples
    for row in samples:
        assert datetime.datetime.fromisoformat(row['utc'])<=stopped
        assert math.isfinite(float(row['observation_seconds'])) and float(row['observation_seconds'])>=0
        assert 0<int(row['native_rne_vectors'])<=427012096 and int(row['softfloat_rne_vectors'])==0
        assert int(row['validated_steps']) in (0,1)
    assert int(samples[-1]['validated_steps'])==1
    return {'name':'mixed-debug-serial-final','status':'INTERRUPTED_NOT_PASS','profile':'mixed',
            'diagnostic':True,'residency':'stream','vram':'64M','case':2,'mode':'greedy','rounds':1,
            'completed_steps':1,'expected_steps':8,'budget_seconds':7200,'included_in_primary_totals':False,
            'interruption_record':record,'raw_log':'mixed-debug-serial-final.log','runner_log':'mixed-debug-serial-final-runner.log',
            'progress_csv':'serial-progress.csv','sampling_status':'STOPPED_ON_INTERRUPTION',
            'measurement_note':'CSV为退出前进度采样；不是完整wait4或成功生成的资源报告，不补填退出峰值'}

def mixed_reference_resources(raw,lock,validated):
    """独立mixed CPU reference的真实退出测量；不启动CPUref，也不补填尚未测出的峰值。"""
    runner_log=raw_text(raw/'gpgpu-5b34-reference-mixed-memory-runner.log',validated)
    no_errors(runner_log,'reference-mixed-memory-runner')
    assert runner_log.splitlines()==['5B34_MIXED_REFERENCE_MEMORY_REBUILD=PASS exact-reference-json-and-fixture']
    timing=raw_text(raw/'gpgpu-5b34-reference-mixed-memory-time.log',validated)
    no_errors(timing,'reference-mixed-memory-time')
    assert one_value(r'^\s*Exit status: (\d+)$',timing,'mixed reference exit')=='0'
    peak=int(one_value(r'^\s*Maximum resident set size \(kbytes\): (\d+)$',timing,'mixed reference RSS'))
    assert peak>0,'mixed reference峰值必须来自实际完成的GNU time记录'
    assert not any(mark in timing for mark in ('terminated by signal','non-zero status'))
    assets=raw/'gpgpu-5b34-repro-gate-final/mixed-ranked40'
    ref_command=shlex.split(one_value(r'^\s*Command being timed: "(.+)"$',timing,'mixed reference command'))
    assert ref_command==[str(LLM/'build/reference-venv/bin/python'),str(LLM/'tools/qwen_full_reference.py'),
                         '--assets',str(assets),'--original',str(LLM/'build/5b34-reference-mixed-memory-original')]
    text=raw_text(raw/'gpgpu-5b34-reference-mixed-memory.log',validated)
    no_errors(text,'reference-mixed-memory')
    reference=lock['profiles']['mixed']['reference']
    metric_names=('mean_cosine','mean_top5_overlap','nll_mean_delta')
    metrics=[float(value) for value in one_value(r'^5B34_REFERENCE=PASS (.+)$',text,'mixed reference success').split()]
    assert len(re.findall(r'^5B34_REFERENCE=',text,re.M))==1
    assert len(metrics)==3 and all(math.isfinite(value) for value in metrics)
    assert metrics==[reference[key] for key in metric_names],'mixed CPU reference质量数值必须与冻结锁一致'
    rows=re.findall(r'^(ORIGINAL_GREEDY|PROFILE_GREEDY mixed-int4-bf16) (\d+) (\[.+\])$',text,re.M)
    assert len(rows)==len(re.findall(r'^(?:ORIGINAL_GREEDY|PROFILE_GREEDY) ',text,re.M))==6
    assert [(kind,int(ci)) for kind,ci,_ in rows]==[(kind,ci) for kind in ('ORIGINAL_GREEDY','PROFILE_GREEDY mixed-int4-bf16') for ci in range(3)]
    for kind,ci,tokens in rows:
        # ORIGINAL使用原FP32模型序列，PROFILE使用量化模型序列，不能把二者混同。
        expected=lock['profiles']['fp32']['reference'] if kind=='ORIGINAL_GREEDY' else reference
        assert ast.literal_eval(tokens)==expected['cases'][int(ci)]['generated']
    reference_files={}
    for name in ('reference.json','reference.bin'):
        # 这里只读fresh复现目录：不重建、不修改正式build/5b34或config冻结文件。
        # 约28MiB的reference.bin沿用runner.sha有界流式读取，不整份载入内存。
        path=assets/name;expected=lock['profiles']['mixed']['files'][name]
        actual={'bytes':path.stat().st_size,'sha256':runner.sha(path)}
        assert actual==expected,('mixed reference文件长度/摘要与锁不同',name)
        reference_files[name]=actual
    assert json.loads((assets/'reference.json').read_text())==reference
    return {'status':'PASS','measurement':'独立mixed CPU reference的GNU time -v进程退出峰值',
            'excluded_from_primary_totals':True,'exit_status':0,'maxrss_kib':peak,'command':ref_command,
            'metrics':dict(zip(metric_names,metrics)),'reference_files':reference_files,
            'runner_log':'reference-mixed-memory-runner.log','time_log':'reference-mixed-memory-time.log',
            'raw_log':'reference-mixed-memory.log'}

def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--raw',type=pathlib.Path,default=pathlib.Path('/tmp'))
    p.add_argument('--output',type=pathlib.Path,default=STACK/'docs/实验记录/阶段5B34')
    a=p.parse_args();assert not a.output.exists(), '冻结目录已存在，不能覆盖历史证据'
    validated={}
    lock=json.loads(raw_text(LLM/'config/qwen-full-v1.json',validated));results=[]
    for repo,head in PARENTS.items():assert command('git','rev-parse','HEAD',cwd=ROOT/repo)==head,repo
    for specification in RUNS:results.append(collect_run(a.raw,lock,specification,validated))
    assert sum(r['checked']['steps'] for r in results)==160
    assert sum(r['checked']['fast_dispatches'] for r in results)==362408
    reproduction=export_reproduction(a.raw,lock,validated)
    gate_report,gate_report_path=reproduction_gate(a.raw,lock,validated)
    supplement=host_resources(a.raw,lock,results,validated)
    supplement['mixed_cpu_reference_time']=mixed_reference_resources(a.raw,lock,validated)
    failed_stream=failed_mixed_stream(a.raw,lock,validated)
    resident_experiment=interrupted_resident(a.raw,validated)
    serial_experiment=interrupted_serial(a.raw,lock,validated)
    normal_window=supplement['mixed_resident_small_window']['result']
    # 通过集合只描述实际验证过的profile/VRAM/residency/诊断组合；失败矩阵单独保存。
    matrix=[{'name':row['name'],'status':'PASS','profile':row['run']['profile'],
             'diagnostic':row['run']['diagnostic'],'residency':row['run']['residency'],
             'vram':row['run']['vram'],'selection':row['selection'],'steps':row['checked']['steps']}
            for row in results]+[failed_stream,resident_experiment,serial_experiment,
            {'name':normal_window['name'],'status':'PASS','profile':'mixed','diagnostic':False,
             'residency':'resident','vram':'4G','selection':normal_window['selection'],
             'steps':8,'fast_dispatches':26008,'included_in_primary_totals':False}]
    # 已完成的host/QTest/旧路径回归也必须有明确成功，不以缺文件静默skip。
    required={
        'qtest-cache-final.log':['17/17','14/14','49/49','35/35','6/6','8/8'],
        'full-assets-final.log':['5B34_ASSET_GATE=PASS','malformed=142'],
        'fixture-final.log':['Ran 6 tests','OK'], 'acceptance-current.log':['Ran 8 tests','OK'],
        'acceptance-qmp-window-final.log':['Ran 8 tests','OK'],
        'lifetime-unsandboxed-final.log':['QWEN_PLAN_HOST=PASS','QWEN_STORAGE_HOST=PASS','QWEN_UNMAP_HOST=PASS','OK'],
        'lifetime-window-unsandboxed-final.log':['ASan=on UBSan=on LSan=on','QWEN_STORAGE_HOST=PASS cases=30','window_caps=64MiB,512KiB,2MiB','QWEN_UNMAP_HOST=PASS cases=4','OK'],
        'host-window-final.log':['FIXTURE_COUNTS accepted=3 rejected=85 executions=88','OK'],
        'device-cache-final.log':['5B34_DEVICE=PASS','5B34_PRODUCT_CYCLES_AUDIT=CONFIRMED'],
        'native-multirow-cache.log':['5B34_NATIVE_MULTIROW=PASS cases=6 implementations=18'],
        'old-device.log':['5A23_FAST_CAP_RO=PASS','5A23_DEVICE=PASS','5A4_DEVICE=PASS','5A56_DEVICE=PASS'],
        'tiny-regression-runner.log':['5A78_GUEST size=64M backend=fast diagnostic=False mode=tiny PASS'],
        'prefix-regression-runner.log':['5B12_RUNNER=PASS 12 640'],
        'final-host.log':['OK'], 'check-ops-current.log':['5A23_REGISTRY=PASS'],
        'runtime-final.log':['runtime完成单测通过'],
    }
    # old-device脚本各阶段marker可能含更多字段；下面使用真实稳定行。
    for suffix,markers in required.items():
        text=raw_text(a.raw/('gpgpu-5b34-'+suffix),validated)
        assert all(m in text for m in markers),(suffix,markers)
        assert not any(word in text for word in ('Traceback','FAILED (','AssertionError','make: ***','make[1]: ***')),suffix
    config_names=['qwen-full-v1.json','qwen-full-precision-v1.json','qwen-full-fp32-assets-v1.json','qwen-full-mixed-assets-v1.json']
    for name in config_names:raw_text(LLM/'config'/name,validated)
    a.output.parent.mkdir(parents=True,exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='5b34-freeze-',dir=a.output.parent) as tmp:
        target=pathlib.Path(tmp)/'阶段5B34';target.mkdir()
        (target/'.gitattributes').write_text('*.log -text\n')
        # 只收本阶段前缀，包含失败/中断尝试，既不清洗CRLF也不改旧记录。
        copied=set()
        for src in sorted(a.raw.glob('gpgpu-5b34-*')):
            if src.is_file() and src.suffix in ('.log','.json','.csv'):
                dst=target/src.name.removeprefix('gpgpu-5b34-')
                shutil.copyfile(src,dst);copied.add(src)
                if src in validated:assert runner.sha(dst)==validated[src],('复制时证据变化',str(src))
        for name in config_names:
            src=LLM/'config'/name;shutil.copyfile(src,target/name);copied.add(src)
            assert runner.sha(target/name)==validated[src],('复制时正式锁变化',name)
        # run-dir只取小JSON报告，不递归复制其中的model.gpq或其它大模型产物。
        shutil.copyfile(gate_report_path,target/'repro-gate-report.json');copied.add(gate_report_path)
        assert runner.sha(target/'repro-gate-report.json')==validated[gate_report_path]
        assert set(validated)<=copied,'已校验的raw辅助证据必须全部冻结，不能仅留报告结论'
        # 正式说明由实际完成的结果生成，不能提前写“全部通过”再补运行。
        readme=['# 阶段5B-3/4冻结证据','',
                '完整原24层、hidden896/intermediate4864、完整151936词表，固定Qwen2.5-0.5B base revision；未缩模型。',
                '', '小目录：[运行集合](#运行集合) · [质量和内存](#质量和内存) · [Host资源补测](#host资源补测) · [版本与失败记录](#版本与失败记录) · [复查](#复查)',
                '', '## 运行集合','',
                'primary为8轮独立guest，共160步完整logits，362408次fast dispatch、fallback=0。每轮均正常退出、资源归零；原始CRLF串口保留。新旧FP32宿主补测各8步/12304次dispatch、普通mixed small-window补测8步/26008次dispatch均单列，未重复累计。',
                '', '|运行|步数|fast dispatch|峰值RSS MiB|峰值VRAM MiB|本轮秒数|',
                '|---|---:|---:|---:|---:|---:|']
        for row in results:
            m=row['memory'];r=row['run'];c=row['checked']
            readme.append(f"|{row['name']}|{c['steps']}|{c['fast_dispatches']}|{m['maxrss_kib']/1024:.2f}|{m['peak_vram']/1048576:.2f}|{r['seconds']:.2f}|")
        quant=lock['profiles']['mixed']['reference']
        fp32_host=supplement['fp32_qemu_wait4']['result']['run']
        window_host=supplement['mixed_diagnostic_window_wait4']
        readme += ['', '秒数只用于核对每轮冻结7200秒预算。多guest共享宿主、TCG时钟源可能降级，不作受控吞吐报告。',
                   '', '## 质量和内存','',
                   f"混合方案：40个MLP矩阵INT4，其余敏感矩阵BF16。相对原模型固定历史质量均值cosine={quant['mean_cosine']:.12g}，top-5={quant['mean_top5_overlap']:.12g}/5，三条短语料平均NLL变化={quant['nll_mean_delta']:.12g}。没有降低0.98/3-of-5门禁。",
                   '', 'GPU实现另与同一量化权重CPU reference逐步比较。RSS为进程历史峰值，MemAvailable为Create后及step结束采样最小；VRAM/SYSTEM来自runtime，不混作guest RAM。2GiB量化guest只挂压缩模型盘，没有全模型FP32解压副本。',
                   '', '|配置矩阵|范围|结论|', '|---|---|---|',
                   '|普通FP32 / resident / 4GiB VRAM|三prompt各greedy三轮及teacher|PASS|',
                   '|普通mixed / stream / 64MiB VRAM / 2GiB guest|三prompt及teacher|PASS|',
                   '|FP32诊断 / stream / 64MiB VRAM|case0 greedy一轮8步|PASS|',
                   '|mixed-debug-final / stream / 64MiB VRAM|case2，与FP32诊断并发；7200秒仅完成6/8步|FAILED|',
                   '|mixed-debug-resident-final / resident / 4GiB VRAM|case2，首步未完成，主控QMP quit|INTERRUPTED_NOT_PASS|',
                   '|mixed-debug-serial-final / stream / 64MiB VRAM / 2GiB guest|串行case2，仅完成1/8步后QMP quit|INTERRUPTED_NOT_PASS|',
                   '|mixed-debug-window-final / resident / 4GiB VRAM / 2GiB guest|case2、greedy一轮8步、26008 dispatch、原7200秒预算|PASS（仅在本轮validate后生成）|',
                   '|mixed-resident-small-window / 普通resident / 4GiB VRAM|case2、8步/26008 dispatch，新策略补测，不计primary|PASS（仅在本轮validate后生成）|',
                   '', '普通mixed三个prompt在64MiB配置通过，不推出所有VRAM/诊断矩阵通过。旧并发stream诊断6/8步为FAILED，旧resident首步未完成和串行stream仅1/8步均为INTERRUPTED_NOT_PASS；停止采样不等于完整wait4。新window运行缺少完整结果时collector拒绝冻结，绝不预填成功。',
                   '', 'provider优化仅把mixed resident窗口上限改为max(512KiB,最大typed tile)，FP32仍为64MiB，stream不变；未改KMD、输入或7200秒预算。旧resident的大窗口PTE成本、stream共享t4重复H2D成本分别保留为排查背景，不拿新策略通过抹去旧配置失败。',
                   '', '## Host资源补测','',
                   f"新版fp32-host-memory-window-final独立补测：case0、greedy一轮、8步、12304 dispatch；QEMU退出wait4精确峰值={fp32_host['host_maxrss_kib']} KiB，user={fp32_host['host_user_seconds']}秒，system={fp32_host['host_system_seconds']}秒。数值只取已完成的raw JSON，不硬编码未测值；与raw log/lock/validate及runner输出逐项一致，不计primary。旧fp32-host-memory-final的4367900 KiB、user=517.486952秒、system=30.124609秒另保留为历史测量，绝不移植到新版。",
                   '', 'CPU reference重建：reference-memory-runner.log明确PASS，GNU time退出码0、峰值3214208 KiB；reference JSON和约28MiB fixture与冻结锁完全一致。',
                   '', f"mixed CPU reference独立重建：reference-mixed-memory-runner.log精确marker通过，GNU time退出码0、实测峰值={supplement['mixed_cpu_reference_time']['maxrss_kib']} KiB。三条原模型及三条量化模型greedy序列、质量数值、fresh reference JSON和约28MiB fixture均与对应冻结锁一致；此CPU补测不计primary步数/dispatch，峰值不使用FP32结果代填。",
                   '', f"mixed window诊断的host峰值来自本轮runner自动wait4：{window_host['host_maxrss_kib']} KiB，user={window_host['host_user_seconds']}秒，system={window_host['host_system_seconds']}秒。primary不依赖live observer。",
                   '', 'resident-hostmem JSON/CSV另作已停止实验的旁路观测；若收集则要求complete=true并与原始样本一致。VmHWM只是存活期间观测的内核历史峰值，不是退出wait4值，也不证明实验通过。',
                   '', '导出复现同时核对export-reproduce-final.log/JSON和实际双导出repro-gate-final.log/report：两个profile原始manifest字节、模型bytes/SHA均PASS。后者小报告归档为repro-gate-report.json，不复制run-dir内的大模型。',
                   '', '## 版本与失败记录','',
                   'manifest逐轮保留启动时已记录的artifact hash、命令、lock SHA、日志SHA。最早普通FP32 case0的旧runner没有artifact字段，不能事后拿当前ELF填进去；当时部署SHA见deploy-reviewed.log。不同构建阶段没有冒充同一个ELF，最终候选另有最终诊断和budget/cache-off专项。父HEAD固定为实施开始时值，不回填未来commit。',
                   '', '三种简单INT4策略的CPU质量失败、编译/夹具首次失败及中断尝试也保留。smoke、旧并发mixed诊断timeout、resident和serial中断均不计primary通过集合。不同VRAM/并发/provider配置按上表分别报告，不用一次成功抹去旧失败。',
                   '', '时钟source降级/remote CPU watchdog提示是已记录环境事件，见逐轮clocksource_events与raw日志；未关闭时钟或GPU watchdog。无GPGPU错误、WARN_ON、KASAN、lockdep；这不等于宣称所有kernel日志级别均无warning。',
                   '', '原129 QTest、新旧算子、旧tiny、12case/640tensor prefix、142资产负例、88fixture检查及ASan/UBSan/LSan通过。三轮大尺寸A/B 72条，另有8条特殊工作/缓存记录；CSV仅局部软件模拟器观测。',
                   '', '## 复查','',
                   '- [实现、真实问题与带注释命令](../../03-实现与复审/阶段5-算子与模型/阶段5B3-5B4实现记录.md)',
                   '- [完整资产/存储/KV/数值契约](../../02-接口协议/gpgpu-qwen-full-v1.md)',
                   '- `manifest.json`包含当前源码hash、各轮实际结果、memory/errors与本目录文件hash；大权重/模型盘/二进制留在忽略的build中。',
                   '- 日志`.gitattributes`禁用文本过滤，复查直接计算SHA，不改CRLF。', '']
        (target/'README.md').write_text('\n'.join(readme))
        sources={}
        for repo in ('gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy'):
            files=command('git','-c','core.quotepath=false','ls-files','-co','--exclude-standard',cwd=ROOT/repo).splitlines()
            for relative in set(files):
                # 显式关闭C-quote，中文脚本也必须纳入实际源码hash。
                include=(relative.startswith(('gpgpu-llm/','gpgpu-ops/','gpgpu-runtime/','include/compute/'))
                         if repo=='gpgpu-software-stack' else relative.startswith('hw/gpgpu/'))
                src=ROOT/repo/relative
                if include and src.is_file():sources[f'{repo}/{relative}']=runner.sha(src)
        files={x.name:runner.sha(x) for x in target.iterdir() if x.is_file()}
        report={'format':'gpgpu-5b34-evidence-v1','created_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),
                'parent_heads':PARENTS,'runs':results,'steps':160,'fast_dispatches':362408,'fallback':0,
                'host_resource_supplement':supplement,'export_reproduction':reproduction,
                'export_reproduction_gate':gate_report,'repro_gate_report':'repro-gate-report.json',
                'configuration_matrix':matrix,'failed_or_interrupted_experiments':[failed_stream,resident_experiment,serial_experiment],
                'scope':'完整24层、原hidden/词表；FP32三prompt各三轮8token和teacher；2GiB混合三prompt及teacher；诊断与64MiB回归',
                'attempts_note':'旧mixed并发stream诊断6/8步为FAILED，旧resident的0/8步、serial的1/8步均为INTERRUPTED_NOT_PASS。primary window诊断须同case同7200秒预算本轮真实通过。新旧FP32及普通mixed small-window补测不重复计数。不回填旧artifact或HEAD。',
                'performance_note':'共享宿主下功能验收，微基准为局部A/B，非5B-5受控模型性能报告',
                'sources_sha256':sources,'evidence_sha256':files}
        (target/'manifest.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
        target.rename(a.output)
    print('5B34_FREEZE=PASS',a.output,'steps=160 fast=362408 fallback=0')

if __name__=='__main__':main()
