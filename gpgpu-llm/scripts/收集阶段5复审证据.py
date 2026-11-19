#!/usr/bin/env python3
"""冻结本轮限定复审证据；旧总验收只读审计，不冒充本轮全部重跑。

host用法：python3 收集阶段5复审证据.py --run-dir /tmp --output-dir 新目录
输入文件采用gpgpu-5review-前缀，成功/失败分开保存；拒绝覆盖已有目录。
真实根盘中的ELF/module必须与启动身份一致，当前产品源码不得事后替换。
"""
import argparse
import datetime
import json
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
from qwen_stage5_evidence import audit, sha, verify_files

VALIDATE = runpy.run_path(str(LLM / 'scripts/运行阶段5复审.py'))['validate']
SNAPSHOT = runpy.run_path(str(LLM / 'scripts/收集阶段5B78证据.py'))['source_snapshot']
HISTORY_SHA = '8e3dadb4726fd5d4ec366c8f3cfcaf5a5b115a5fd8322e924285b235c1b1f93e'
SUITES = [('primitives', False), ('primitives', True), ('tiny', False),
          ('tiny', True), ('recovery', False), ('recovery', True), ('full', False)]


def check_run(stem, suite, diagnostic, source):
    """JSON不是信任根；重新检查原始串口、wait4退出、真实部署和源码身份。"""
    result = json.loads(stem.with_suffix('.json').read_text())
    attempt = json.loads(stem.with_suffix('.attempt.json').read_text())
    assert result['suite'] == suite and result['diagnostic'] == diagnostic
    assert attempt['exit_code'] == 0 and attempt['inspection_ready']
    assert not attempt.get('error') and not attempt.get('validation_error')
    assert result['log_sha256'] == attempt['log_sha256'] == sha(stem.with_suffix('.log'))
    for key in ('artifacts', 'source_identity', 'device_source_identity'):
        assert result[key] == attempt[key], key
    text = stem.with_suffix('.log').read_bytes().decode(errors='replace').replace('\r', '')
    checked = VALIDATE(text, suite, diagnostic)
    assert all(result.get(k) == v for k, v in checked.items())
    assert 0 < result['seconds'] <= (7200 if suite == 'full' else 1800)
    old = {'gpgpu-software-stack/' + n: h for n, h in result['source_identity'].items()}
    old.update(result['device_source_identity'])
    changes = [n for n, h in old.items() if source.get(n) != h]
    # 独立测试/部署脚本的补充明确列出；它们不能给已运行程序回填新版身份。
    product = [n for n in changes if Path(n).suffix in ('.c', '.h') and
               not {'tests', 'scripts', 'tools'} & set(Path(n).parts)]
    assert not product, f'产品源码在运行后改变，必须重跑：{product}'
    artifacts = result['artifacts']
    root_name = next(n for n in artifacts if '/runs/' in n and n.endswith('/rootfs.ext2'))
    assert sha(WORK / root_name) == artifacts[root_name]['sha256']
    # -snapshot只写临时覆盖层，此处基底在运行期间及运行后均不可变。
    binary = {'primitives': 'gpgpu-llm-primitives', 'tiny': 'gpgpu-direct-tiny-test',
              'recovery': 'gpgpu-llm-recovery', 'full': 'gpgpu-qwen-bench'}[suite]
    suffix = '-debug' if diagnostic else ''
    payloads = {}
    for guest, key in [(binary, f'gpgpu-accel/build/5-review/{binary}{suffix}'),
                       ('gpgpu_accel.ko', f'gpgpu-accel/build/5-review/module{suffix}/gpgpu_accel.ko')]:
        with tempfile.TemporaryDirectory(prefix='gpgpu-5review-dump-') as tmp:
            out = Path(tmp) / 'payload'
            subprocess.run(['debugfs', '-R', f'dump /{guest} {out}', str(WORK / root_name)],
                           check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            assert out.is_file() and sha(out) == artifacts['gpgpu-software-stack/' + key]['sha256']
            payloads[guest] = sha(out)
    for name, value in artifacts.items():
        if name.startswith(('linux-7.2/', 'qemu-camp-')):
            assert sha(WORK / name) == value['sha256'], name
    config = WORK / f'linux-7.2/build-gpgpu-4b0{suffix}/.config'
    assert sha(config) == result['kernel_config_sha256']
    return {'run': result, 'checked': checked, 'root_payload_sha256': payloads,
            'product_source_unchanged': True, 'test_tool_changes_since_launch': changes,
            'sources_added_since_launch': sorted(set(source) - set(old))}


def freeze(run_dir, output):
    if output.exists():
        raise ValueError('拒绝覆盖已有证据目录')
    history = audit()
    directory = STACK / 'docs/实验记录/阶段5B78'
    assert sha(directory / 'manifest.json') == HISTORY_SHA
    previous = json.loads((directory / 'manifest.json').read_text())
    history['stage5b78'] = {'manifest_sha256': HISTORY_SHA,
                           'files': verify_files(directory, previous['files']),
                           'current_source_claimed': False}
    source = SNAPSHOT()
    runs = []
    files = []
    for suite, diagnostic in SUITES:
        stem = run_dir / f'gpgpu-5review-{"debug" if diagnostic else "normal"}-{suite}'
        runs.append(check_run(stem, suite, diagnostic, source))
        files += [stem.with_suffix(ext) for ext in ('.log', '.json', '.attempt.json')]
        files.append(stem.with_name(stem.name + '-host.log'))
    required = {
        'host-runtime.log': ['RUNTIME_BIND_FAILURE=PASS cases=8', '5B56_LEGACY_EXTENSIONS=PASS'],
        'host-operators.log': ['5A1_CONTRACT=PASS', '5A23_REGISTRY=PASS'],
        'host-model-complete.log': ['LLM_CONTROL_TOTAL=PASS', 'rows=256 fail=2 paired=2', 'FIXTURE_COUNTS accepted=3 rejected=85 executions=88'],
        'sanitizers-verified.log': ['ASan=on UBSan=on LSan=on', 'Ran 4 tests', 'LLM_CONTROL_TOTAL=PASS', 'QWEN_PLAN_HOST=PASS simulations=17', 'QWEN_STORAGE_HOST=PASS cases=30', 'QWEN_UNMAP_HOST=PASS cases=4'],
        'assets.log': ['5B34_ASSET_GATE=PASS c_accept=7 malformed=142'],
        'kmd-host.log': ['test_4ab_review.py', 'OK'],
        'gate-final.log': ['Ran 2 tests', 'OK'],
    }
    for tail, markers in required.items():
        p = run_dir / ('gpgpu-5review-' + tail)
        text = p.read_text()
        assert all(m in text for m in markers), p
        assert not re.search(r'^FAILED|^FAIL:|ERROR: AddressSanitizer|runtime error:', text, re.M), p
        files.append(p)
    qtest = run_dir / 'gpgpu-5review-qtest.log'
    text = qtest.read_text()
    passed = re.findall(r'^ok \d+ (\S+)$', text, re.M)
    assert len(passed) == 98 and not re.search(r'^not ok|^Bail out|# SKIP', text, re.M)
    for group, count in [('gpgpu-gpuvm', 49), ('gpgpu-replay', 35), ('gpgpu-maint', 6), ('gpgpu-access', 8)]:
        assert sum('/' + group + '/' in p for p in passed) == count
    leaves = run_dir / 'gpgpu-5review-qtest-leaves'
    index = json.loads((leaves / 'index.json').read_text())
    assert index['count'] == 31 and len(index['cases']) == 31
    assert verify_files(leaves, index['cases']) == 31
    files += [qtest, leaves / 'index.json'] + [leaves / n for n in index['cases']]
    # 真实失败原文单独保留，不能被最终PASS抹掉，也不混为产品漏洞。
    for tail in ('profile-before.log', 'long-before.log', 'host-model-final.log',
                 'sanitizers-final.log', 'deploy-normal.log', 'deploy-debug.log',
                 'deploy-normal-final.log', 'deploy-normal-with-cli.log',
                 'deploy-debug-with-cli.log', 'control-final.log', 'preflight.log'):
        files.append(run_dir / ('gpgpu-5review-' + tail))
    assert all(p.is_file() for p in files), '日志缺项，拒绝发布不完整证据'
    output.mkdir(parents=True)
    for p in files:
        target = output / 'logs' / p.relative_to(run_dir)
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(p, target)
    (output / 'history.json').write_text(json.dumps(history, ensure_ascii=False, indent=2) + '\n')
    rows = '\n'.join(f'| {r["run"]["suite"]} | {"KASAN/lockdep" if r["run"]["diagnostic"] else "正常"} | {r["run"]["seconds"]:.2f} | {r["run"].get("fast", "见原记录")} |'
                     for r in runs)
    (output / 'README.md').write_text(
        '# 阶段5整阶段复审证据\n\n'
        '[逐项核对及问题复盘](../../03-实现与复审/阶段5-算子与模型/阶段5A-5B复审记录.md) · [源码/真实产物/原始记录](manifest.json) · [历史只读审计](history.json)\n\n'
        '| 当前组 | 内核 | 总秒数（含启动/装载） | fast |\n| --- | --- | ---: | ---: |\n' + rows + '\n\n'
        '7组定向guest独立于原5B78的14组；129QTest本轮重跑。primitives每组验证17/31/256行，'
        'tiny每组5499fast/12个模型，recovery每组11例和16×8 token。完整mixed组为context=256容量、'
        '原短prompt、24层8步，不宣称256-token完整长prompt已运行。\n\n'
        '日志保留CRLF和启动SHA；收集时再从该轮不可变root dump ELF/module。'
        '失败原文与最终成功分别保留；源码变化仅测试/工具补充，产品C/H在7组运行后均未改变。'
        '历史性能及完整诊断是旧版本证据，不冒称本轮重跑。\n')
    manifest = {'format': 'gpgpu-stage5-review-v1',
                'created_utc': datetime.datetime.now(datetime.timezone.utc).isoformat(),
                'scope': '7 current targeted guests; historical full diagnostic and performance audited separately',
                'full_256_token_prefill_claimed': False, 'qtest': 129,
                'parents': {name: subprocess.check_output(['git', '-C', str(WORK / name), 'rev-parse', 'HEAD'], text=True).strip()
                            for name in ('GPU-guide', 'gpgpu-software-stack', 'qemu-camp-2026-exper-Mryzyyzy')},
                'source': source, 'runs': runs}
    manifest['evidence'] = {str(p.relative_to(output)): {'sha256': sha(p), 'bytes': p.stat().st_size}
                            for p in sorted(output.rglob('*')) if p.is_file()}
    (output / 'manifest.json').write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + '\n')
    print(f'5REVIEW_FREEZE=PASS guests={len(runs)} qtest=129 source={len(source)} evidence={len(manifest["evidence"])}')


if __name__ == '__main__':
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--run-dir', type=Path, required=True)
    p.add_argument('--output-dir', type=Path, required=True)
    args = p.parse_args()
    freeze(args.run_dir, args.output_dir)
