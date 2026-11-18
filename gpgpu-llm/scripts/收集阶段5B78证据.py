#!/usr/bin/env python3
"""冻结5B-7/8新证据及阶段5覆盖索引，拒绝覆盖旧证据。

每轮再次验证原始串口，检查启动快照的SHA与根盘内真实ELF/module。
历史9阶段按独立锁只读审计，保留旧版本/失败，不把后来的源hash倒填过去。
大模型、根盘、内核和模块不复制进Git；只保存身份、日志和有界数值报告。
"""
import argparse
import datetime
import hashlib
import json
import os
from pathlib import Path
import re
import runpy
import shutil
import subprocess
import sys
import tempfile

LLM = Path(__file__).resolve().parents[1]
STACK = LLM.parent
WORK = STACK.parent
sys.path.insert(0, str(LLM / 'tools'))
from qwen_stage5_evidence import audit, sha
VALIDATE = runpy.run_path(str(LLM / 'scripts/运行阶段5B78验收.py'))['validate']
SUITES = ('recovery', 'core-life', 'start-life', 'managed', 'regression', 'tiny', 'full')


def check_run(path, suite, diagnostic):
    """成功JSON不是信任根；原始日志、启动attempt与根盘字节需相互一致。"""
    log = path.with_suffix('.log')
    result = json.loads(path.with_suffix('.json').read_text())
    attempt = json.loads(path.with_suffix('.attempt.json').read_text())
    if result['suite'] != suite or result['diagnostic'] != diagnostic:
        raise ValueError(f'验收身份不一致：{path}')
    if result['log_sha256'] != sha(log) or attempt['log_sha256'] != sha(log):
        raise ValueError(f'串口记录被修改：{path}')
    if attempt['exit_code'] != 0 or not attempt['inspection_ready'] or attempt.get('error') or attempt.get('validation_error'):
        raise ValueError(f'guest未正常完成：{path}')
    text = log.read_bytes().decode(errors='replace').replace('\r', '')
    checked = VALIDATE(text, suite, diagnostic)
    for key, value in checked.items():
        if result.get(key) != value:
            raise ValueError(f'日志与结果不符：{path}: {key}')
    if result['seconds'] > (7200 if suite == 'full' else 1800):
        raise ValueError(f'超出预先冻结的整体验收预算：{path}')
    # immutable run根盘是-snapshot的只读基底。后来的部署会覆盖外层ELF，
    # 因而从本轮根盘dump核对，不能拿当前build文件冒充较早跑过的版本。
    artifacts = result['artifacts']
    root = next(WORK / n for n in artifacts if '/runs/' in n and n.endswith('/rootfs.ext2'))
    if sha(root) != artifacts[str(root.relative_to(WORK))]['sha256']:
        raise ValueError(f'启动根盘被改动：{root}')
    binary = {'recovery': 'gpgpu-llm-recovery', 'core-life': 'gpgpu-lifecycle-test',
              'start-life': 'gpgpu-prefetch-start-life', 'managed': 'gpgpu-qwen-managed',
              'regression': 'gpgpu-runtime-regression', 'tiny': 'gpgpu-direct-tiny-test',
              'full': 'gpgpu-qwen-bench'}[suite]
    suffix = '-debug' if diagnostic else ''
    verified = {}
    for guest, key in [(binary, f'gpgpu-software-stack/gpgpu-accel/build/5b78/{binary}{suffix}'),
                       ('gpgpu_accel.ko', f'gpgpu-software-stack/gpgpu-accel/build/5b78/module{suffix}/gpgpu_accel.ko')]:
        with tempfile.TemporaryDirectory(prefix='gpgpu-5b78-dump-') as temp:
            output = Path(temp) / 'payload'
            subprocess.run(['debugfs', '-R', f'dump /{guest} {output}', str(root)],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            if not output.is_file() or sha(output) != artifacts[key]['sha256']:
                raise ValueError(f'根盘未部署该轮程序/模块：{path} {guest}')
            verified[guest] = sha(output)
    return {'name': path.name, 'checked': checked, 'run': result, 'root_payload_sha256': verified}


def source_snapshot():
    result = {}
    for folder in ('gpgpu-accel', 'gpgpu-runtime', 'gpgpu-ops', 'gpgpu-llm', 'include'):
        for p in (STACK / folder).rglob('*'):
            if p.is_file() and not {'build', '__pycache__'} & set(p.parts) and (p.suffix in ('.c','.h','.py','.sh','.json') or p.name == 'Makefile'):
                result[str(p.relative_to(WORK))] = sha(p)
    for p in (WORK / 'qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu').iterdir():
        if p.is_file() and p.suffix in ('.c', '.h'):
            result[str(p.relative_to(WORK))] = sha(p)
    return result


def freeze(run_dir, output):
    if output.exists():
        raise ValueError('拒绝覆盖已有证据目录')
    history = audit()
    runs = [check_run(run_dir / f'{s}-{mode}-final', s, mode == 'debug')
            for mode in ('normal', 'debug') for s in SUITES]
    # 不把首版较早runner的身份缺项回填。本轮源码/每轮快照与变化另存。
    source = source_snapshot()
    for run in runs:
        old = {f'gpgpu-software-stack/{n}': h for n,h in run['run']['source_identity'].items()}
        old.update(run['run'].get('device_source_identity', {}))
        run['source_changed_since_launch'] = [n for n,h in old.items() if source.get(n) != h]
        run['device_source_captured_at_launch'] = 'device_source_identity' in run['run']
        # 与该suite链接的产品代码不能在启动后偷偷改变；单独测试/打包工具
        # 的补充另列差异，不能拿它们的变化要求重跑未使用它们的模型数学。
        product=[n for n in run['source_changed_since_launch'] if Path(n).suffix in ('.c','.h') and
                 not {'tests','scripts','tools','build'} & set(Path(n).parts)]
        if product:
            raise ValueError(f'运行后产品源码改变，需要重跑：{run["name"]}: {product}')
        run['product_source_unchanged_since_launch']=True
    # 较早普通组只捕获QEMU ELF、未捕获设备源码；不回填缺项。相同ELF
    # 又在后续诊断/恢复组启动前配对完整设备源码，记录这种互证关系。
    qemu_shas={r['run']['artifacts']['qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64']['sha256'] for r in runs}
    if len(qemu_shas)!=1 or not any(r['device_source_captured_at_launch'] for r in runs):
        raise ValueError('本轮QEMU产物不唯一或缺少启动源码互证')
    # host项要求具体结果，而不是全局搜索PASS。缺项、编译错误或sanitizer报错均失败。
    required = {
        'runtime-final.log': ['RUNTIME_BIND_FAILURE=PASS cases=8', '5B56_LEGACY_EXTENSIONS=PASS'],
        'llm-host-final.log': ['LLM_HOST_ALLOC_FAILURE=PASS', 'Ran 6 tests'],
        'full-assets-final.log': ['5B34_ASSET_GATE=PASS c_accept=7 malformed=142'],
        'sanitizer-final.log': ['ASan=on UBSan=on LSan=on', 'QWEN_PLAN_HOST=PASS simulations=17', 'QWEN_STORAGE_HOST=PASS cases=30', 'QWEN_UNMAP_HOST=PASS cases=4'],
        'ops-host-final.log': ['5A1_CONTRACT=PASS', '5A23_REGISTRY=PASS'],
        'kmd-host-final.log': ['test_4ab_review.py', 'OK'],
        'device-final.log': ['5B78_DEVICE case=exec-alloc-builtin same_process_reset=1 PASS', '5B78_DEVICE case=exec-alloc-fast same_process_reset=1 PASS', '5B78_DEVICE case=exec-alloc-after-one-builtin same_process_reset=1 PASS', '5B78_DEVICE case=exec-alloc-after-one-fast same_process_reset=1 PASS', 'REPLAY bad-dma-output PASS', 'REPLAY timeout PASS', 'REPLAY revoke-permission stale-token PASS', '5B78_DEVICE_TOTAL=PASS'],
    }
    for name, markers in required.items():
        text = (run_dir / name).read_text()
        if any(marker not in text for marker in markers) or re.search(r'(^FAILED|AddressSanitizer:|runtime error:|Error [1-9])', text, re.M):
            raise ValueError(f'host门禁不完整：{name}')
    qtest = (run_dir / 'qtest-final.log').read_text()
    if len(re.findall(r'^ok \d+ ', qtest, re.M)) != 98 or re.search(r'^not ok ', qtest, re.M):
        raise ValueError('129项官方与扩展QTest不完整')
    # 98题分四组，编号必须连续且case路径唯一；重复行不能凑足总数。
    tap=re.findall(r'^ok (\d+) (\S+)$',qtest,re.M)
    for group,count in [('gpgpu-gpuvm',49),('gpgpu-replay',35),('gpgpu-maint',6),('gpgpu-access',8)]:
        rows=[(int(n),case) for n,case in tap if f'/{group}/' in case]
        if [n for n,_ in rows]!=list(range(1,count+1)) or len({case for _,case in rows})!=count:
            raise ValueError(f'QTest组缺项或重复：{group}')
    # Makefile的camp17题和stage1的14题正文写在build逐题日志，stdout只有汇总。
    # 其余49+35+6+8=98题在总日志中，必须同时保存和核对两部分才能说129题。
    leaves = json.loads((run_dir/'qtest-leaves/index.json').read_text())
    names=runpy.run_path(str(LLM/'tools/qwen_qtest_evidence.py'))
    expected={f'gpgpu-{n}.log' for n in names['OFFICIAL']}|{f'gpgpu-stage1-{n}.log' for n in names['EXTENSION']}
    if set(leaves['cases'])!=expected or len({m['case'] for m in leaves['cases'].values()})!=31:
        raise ValueError('官方/阶段1逐题ID集合缺项或重复')
    if leaves['count'] != 31 or len(leaves['cases']) != 31:
        raise ValueError('官方/阶段1逐题集合不完整')
    for name,meta in leaves['cases'].items():
        p=run_dir/'qtest-leaves'/name
        if p.stat().st_size!=meta['bytes'] or sha(p)!=meta['sha256']:
            raise ValueError(f'逐题证据已改动：{name}')
        text=p.read_bytes().decode(errors='replace').replace('\r','')
        if re.findall(r'^ok \d+ (\S+)$',text,re.M)!=[meta['case']] or re.search(r'not ok|Bail out|# SKIP',text):
            raise ValueError(f'逐题TAP未通过：{name}')
    parents = {n: {'head': subprocess.check_output(['git','rev-parse','HEAD'],cwd=WORK/n,text=True).strip(),
                   'dirty': subprocess.check_output(['git','status','--porcelain'],cwd=WORK/n,text=True).splitlines()}
               for n in ('GPU-guide','gpgpu-software-stack','qemu-camp-2026-exper-Mryzyyzy')}
    # 先把全部门禁检查完再创建最终目录；保存原始bytes，绝不统一换行格式。
    output.mkdir(parents=True)
    logs = output / 'logs';logs.mkdir()
    # 统一入口可能把本collector的stdout重定向到RUN/freeze.log。
    # 不能把仍在写的stdout复制成一个空证据；失败留下的空日志照常保留。
    stdout_stat=os.fstat(sys.stdout.fileno())
    excluded=[]
    for p in sorted(run_dir.rglob('*')):
        if p.is_file() and not p.is_relative_to(output) and p.suffix in ('.log','.json','.csv'):
            stat=p.stat()
            if (stat.st_dev,stat.st_ino)==(stdout_stat.st_dev,stdout_stat.st_ino):
                excluded.append(str(p.relative_to(run_dir)));continue
            target=logs/p.relative_to(run_dir);target.parent.mkdir(parents=True,exist_ok=True)
            shutil.copyfile(p,target)
    (output/'history.json').write_text(json.dumps(history,ensure_ascii=False,indent=2)+'\n')
    manifest = {'format':'gpgpu-5b78-evidence-v1','created_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),
        'excluded_active_stdout':excluded,
        'parent_repositories':parents,'source':source,'runs':runs,'qtest':129,
        'history':history,'vortex':'skipped by user; no pass claim',
        'qemu_elf_sha256':next(iter(qemu_shas)),
        'scope':'当前普通/诊断14组，完整模型各8步；历史527份证据只读校验，不冒称所有历史版本用最终ELF重跑。',
        'notes':['VM_BIND已接受后的TIMEOUT也使runtime LOST；准入前ENOMEM保留可重试。',
                 'QEMU执行scratch使用g_try_new0，分配失败经原错误IRQ/撤销终态；注入只属宿主x-property。',
                 '5B56性能为历史六轮A/B，本轮完整单轮用于当前产物数值/资源回归，不作为三样本性能结果。',
                 '详细失败见logs中的失败记录及实现文档；缺项或重复不生成总PASS。',
                 '早期普通组没有QEMU设备源码启动快照，明确保留缺项；14组使用同一QEMU ELF SHA，后续诊断/恢复组捕获的设备源码与最终快照一致。',
                 '每轮的源差异仅独立测试/构建/验收工具，已拒绝启动后产品C/H源码改变。']}
    (output/'README.md').write_text('# 阶段5B-7/8总验收证据\n\n'
        '[版本、实际产物与逐轮结果](manifest.json) · [历史9阶段只读审计](history.json)\n\n'
        '当前普通/真实KASAN-lockdep各7组：模型恢复与128-token压力、旧生命周期、准备撤销、真实managed片段、旧MM链路、tiny及完整24层8token。\n\n'
        '原始串口、失败及host日志见logs/；manifest保留启动源码、实际根盘内ELF/module SHA和最终源码差异，旧版本缺项不回填。\n')
    manifest['files']={str(p.relative_to(output)):{'bytes':p.stat().st_size,'sha256':sha(p)}
                       for p in sorted(output.rglob('*')) if p.is_file()}
    (output/'manifest.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
    print(f'5B78_FREEZE=PASS runs={len(runs)} qtest=129 history_files={history["evidence_files"]} output={output}')


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run-dir',type=Path,required=True)
    p.add_argument('--output',type=Path,required=True)
    a=p.parse_args();freeze(a.run_dir.resolve(),a.output.resolve())


if __name__=='__main__':
    main()
