#!/usr/bin/env python3
"""复审日志门禁反例：只检验记录可信度，不冒充真实GPU数值执行。

缺少256行、重复一例、NaN误差、资源泄漏以及伪造诊断身份都必须被拒绝。
真正的逐元素公式在guest C程序中运行；这里不从PASS字符串推断正确性。
"""
from pathlib import Path
import runpy
import unittest

ROOT = Path(__file__).resolve().parents[1]
validate = runpy.run_path(str(ROOT / 'scripts/运行阶段5复审.py'))['validate']


def sample():
    resources = ('contexts jobs images mappings system_bos vram_bos vram_bytes '
                 'attachments dma_maps pt_bytes userptr_ranges userptr_pins '
                 'userptr_dma_maps userptr_private_refs').split()
    lines = ['5B78_SUITE_RESULT=0', '5B78_COUNTS=0x00000028,0x00000000']
    lines += [f'{name} 0' for name in resources]
    for rows, position, calls in [(17, 0, 2), (31, 225, 2), (256, 0, 16)]:
        lines.append(f'5REVIEW_PRIMITIVE rows={rows} position={position} '
                     f'norm_calls={calls} rope_calls={calls} '
                     'norm_max_abs=1e-6 rope_max_abs=1e-7 PASS')
    lines.append('5REVIEW_PRIMITIVES_TOTAL=PASS cases=3 resources_zero=1')
    return '\n'.join(lines) + '\n'


class ReviewAcceptance(unittest.TestCase):
    def test_complete_and_actual_diagnostic_marker(self):
        self.assertEqual(validate(sample(), 'primitives', False)['fast'], 40)
        text = sample() + '5B78_DIAGNOSTIC=KASAN_LOCKDEP\n'
        self.assertEqual(validate(text, 'primitives', True)['cases'], 3)
        with self.assertRaises(AssertionError):
            validate(sample(), 'primitives', True)

    def test_reject_missing_duplicate_and_corrupt_records(self):
        good = sample()
        for row in good.splitlines():
            for text in (good.replace(row + '\n', '', 1), good + row + '\n'):
                with self.subTest(row=row), self.assertRaises(AssertionError):
                    validate(text, 'primitives', False)
        for old, new in [('position=225', 'position=224'),
                         ('norm_calls=16', 'norm_calls=1'),
                         ('userptr_pins 0', 'userptr_pins 1'),
                         ('norm_max_abs=1e-6', 'norm_max_abs=nan'),
                         ('rope_max_abs=1e-7', 'rope_max_abs=inf'),
                         ('norm_max_abs=1e-6', 'norm_max_abs=-1'),
                         ('0x00000028,0x00000000', '0x00000028,0x00000001')]:
            with self.subTest(new=new), self.assertRaises(AssertionError):
                validate(good.replace(old, new), 'primitives', False)
        with self.assertRaises(AssertionError):
            validate(good + 'BUG: KASAN: use-after-free\n', 'primitives', False)


if __name__ == '__main__':
    unittest.main(verbosity=2)
