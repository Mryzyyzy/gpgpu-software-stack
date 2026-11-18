#!/usr/bin/env python3
"""新总验收器的反例：缺例、重复、泄漏、错误终态都必须拒绝。

这里检验的是日志协议，不假装运行了GPU；真实数值和取消证据另有guest。
不把一条PASS当完成证明，任何门禁变更都必须同步修改明确的用例集合。
"""
import pathlib
import runpy
import unittest

ROOT = pathlib.Path(__file__).resolve().parents[1]
validate = runpy.run_path(str(ROOT / 'scripts/运行阶段5B78验收.py'))['validate']
NAMES = ['invalid-token-shape', 'vram-exhaustion', 'drop-irq-poll', 'bad-descriptor',
         'scheduler-timeout', 'pending-reset', 'pending-unbind', 'real-emfile',
         'callback-after-kv', 'process-isolation', 'model-sigkill']
RESOURCES = ['contexts', 'jobs', 'images', 'mappings', 'system_bos', 'vram_bos',
             'vram_bytes', 'attachments', 'dma_maps', 'pt_bytes', 'userptr_ranges',
             'userptr_pins', 'userptr_dma_maps', 'userptr_private_refs']


def valid():
    lines = ['5B78_SUITE_RESULT=0', '5B78_COUNTS=0x100,0x0']
    lines += [f'{key} 0' for key in RESOURCES]
    for i, name in enumerate(NAMES):
        failed = 3 <= i <= 8
        status = 1 if failed or i < 2 else 0
        lines.append(f'5B78_RECOVERY case={name} status={status} poisoned={int(failed)} reopen=1 PASS')
    lines += [f'5B78_STRESS round={i} steps=8 resources_stable=1 PASS' for i in range(16)]
    lines += ['5B78_RECOVERY_TOTAL=PASS cases=11 stress_rounds=16 stress_tokens=128']
    return '\n'.join(lines) + '\n'


class RecoveryAcceptance(unittest.TestCase):
    def test_positive(self):
        self.assertEqual(validate(valid(), 'recovery', False)['stress_tokens'], 128)
        diagnostic = valid() + '5B78_DIAGNOSTIC=KASAN_LOCKDEP\n'
        self.assertEqual(validate(diagnostic, 'recovery', True)['cases'], 11)
        self.assertEqual(validate(valid() + '# 5B78_DIAGNOSTIC=KASAN_LOCKDEP\n', 'recovery', True)['cases'], 11)

    def test_reject_bad_evidence(self):
        good = valid()
        rows = good.splitlines(keepends=True)
        variants = {
            'missing-case': ''.join(x for x in rows if 'case=real-emfile ' not in x),
            'duplicate-case': good + next(x for x in rows if 'case=real-emfile ' in x),
            'missing-round': ''.join(x for x in rows if 'round=15 ' not in x),
            'duplicate-round': good + next(x for x in rows if 'round=0 ' in x),
            'leak': good.replace('userptr_pins 0', 'userptr_pins 1'),
            'duplicate-zero': good + 'jobs 0\n',
            'false-success': good.replace('case=scheduler-timeout status=1', 'case=scheduler-timeout status=0'),
            'missing-poison': good.replace('case=pending-reset status=1 poisoned=1', 'case=pending-reset status=1 poisoned=0'),
            'wrong-exit': good.replace('SUITE_RESULT=0', 'SUITE_RESULT=1'),
            'fallback': good.replace('COUNTS=0x100,0x0', 'COUNTS=0x100,0x1'),
            'kasan': good + 'BUG: KASAN: use-after-free\n',
        }
        for name, text in variants.items():
            with self.subTest(name=name), self.assertRaises(AssertionError):
                validate(text, 'recovery', False)
        with self.assertRaises(AssertionError):
            validate(good, 'recovery', True)


if __name__ == '__main__':
    unittest.main(verbosity=2)
