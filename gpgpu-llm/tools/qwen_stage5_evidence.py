#!/usr/bin/env python3
"""只读审计阶段5历史证据，不把旧源码/旧ELF改写成当前版本。

所有历史manifest在本轮开始时锁SHA，文件逐字节验证（含串口CRLF和空失败日志）。
这里只证明冻结证据没有变化；当前产物的通过必须由5B78新guest单独提供。
不重新下载模型、不重写旧manifest，也不因文件缺失而跳过某个阶段。
"""
import argparse
import hashlib
import json
from pathlib import Path

LLM = Path(__file__).resolve().parents[1]
STACK = LLM.parent


def sha(path):
    h = hashlib.sha256()
    with path.open('rb') as f:
        for block in iter(lambda: f.read(4 << 20), b''):
            h.update(block)
    return h.hexdigest()


def verify_files(directory, entries):
    """兼容旧三种记录格式；不是把旧源码hash与今天源码混比。"""
    checked = 0
    for name, metadata in entries.items():
        path = (directory / name).resolve()
        if not path.is_relative_to(directory.resolve()):
            raise ValueError(f'证据路径越界：{name}')
        expected = metadata['sha256'] if isinstance(metadata, dict) else metadata
        if not path.is_file() or sha(path) != expected:
            raise ValueError(f'历史证据缺失/哈希不一致：{path}')
        if isinstance(metadata, dict) and 'bytes' in metadata:
            if path.stat().st_size != metadata['bytes']:
                raise ValueError(f'证据字节数不一致：{path}')
        checked += 1
    return checked


def audit():
    lock_path = LLM / 'config/stage5-evidence-lock-v1.json'
    lock = json.loads(lock_path.read_text())
    expected = ('阶段5P','阶段5A1','阶段5A2-5A3','阶段5A4','阶段5A56','阶段5A78','阶段5B12','阶段5B34','阶段5B56')
    if tuple(lock['stages']) != expected:
        raise ValueError('历史阶段集合缺项、增项或顺序改变')
    result = {'format': 'gpgpu-stage5-history-audit-v1', 'lock_sha256': sha(lock_path),
              'stages': {}, 'current_artifacts_claimed': False, 'vortex': 'skipped by user'}
    for name, expected in lock['stages'].items():
        directory = STACK / 'docs/实验记录' / name
        path = directory / 'manifest.json'
        if sha(path) != expected:
            raise ValueError(f'历史manifest被改动：{path}')
        manifest = json.loads(path.read_text())
        key = next((k for k in ('evidence', 'evidence_sha256', 'files') if k in manifest), None)
        if key is None or not manifest[key]:
            raise ValueError(f'历史阶段没有可验证的证据集合：{name}')
        count = verify_files(directory, manifest[key])
        result['stages'][name] = {'manifest_sha256': expected, 'evidence_files': count}
        # 明确保留原完整模型及性能组的数学规模；tiny不替代真实24层。
        if name == '阶段5B34':
            assert (manifest['steps'], manifest['fast_dispatches'], manifest['fallback']) == (160, 362408, 0)
            result['full_model_historical'] = {'steps': 160, 'fast': 362408, 'fallback': 0}
        if name == '阶段5B56':
            assert (manifest['primary_normal_fast'], manifest['full_debug_fast'], manifest['qtest']) == (124944, 20824, 129)
            result['performance_historical'] = {'normal_fast': 124944, 'debug_fast': 20824,
                'initial_debug_source_identity': manifest['full_debug_start_source_identity']}
    result['evidence_files'] = sum(s['evidence_files'] for s in result['stages'].values())
    return result


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--output', type=Path, required=True)
    a = p.parse_args()
    if a.output.exists():
        raise ValueError('拒绝覆盖已有审计')
    result = audit()
    a.output.parent.mkdir(parents=True, exist_ok=True)
    with a.output.open('x') as f:
        f.write(json.dumps(result, ensure_ascii=False, indent=2) + '\n')
    print(f"5B78_HISTORY_AUDIT=PASS stages={len(result['stages'])} files={result['evidence_files']}")


if __name__ == '__main__':
    main()
