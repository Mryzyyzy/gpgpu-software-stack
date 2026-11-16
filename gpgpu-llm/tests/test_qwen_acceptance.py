#!/usr/bin/env python3
"""日志解析器的防假阳性单测；这里的构造日志绝不作为GPU运行证据。"""
import unittest
from qwen_acceptance import validate
CASE={'file':'qwen-1-0.gold','layers':1,'tokens':[9707],'incremental':False}
def sample():
    lines=['5B12_CASE file=/model/qwen-1-0.gold original_layers=24 selected_layers=1 H=896 F=4864 V=151936 TRUNCATED_REAL_MODEL']
    # 手工冻结单token原始形状；不是用被测解析器生成正确答案。
    records=[(4294967295,0,896),(0,1,896),(0,2,896),(0,3,128),(0,4,128),
             (0,5,896),(0,6,128),(0,7,14),(0,8,14),(0,9,896),(0,10,896),
             (0,11,896),(0,12,896),(0,13,4864),(0,14,4864),(0,15,4864),
             (0,16,896),(0,17,896),(4294967295,18,896),(4294967295,19,151936)]
    lines += [f'5B12_TENSOR layer={l} stage={s} count={n} max_abs=0 PASS' for l,s,n in records]
    lines += ['5B12_CALL pos=0 t=1 dispatches=349 arena=1163264 PASS','5B12_COUNTS=0x15d,0x0']
    return '\n'+'\n'.join(lines)+'\n'
class Acceptance(unittest.TestCase):
    def test_good(self):self.assertEqual(validate(sample(),[CASE]),349)
    def test_missing(self):
        for line in sample().splitlines():
            if line.startswith('5B12_TENSOR'):
                with self.assertRaises(AssertionError):validate(sample().replace(line+'\n',''),[CASE])
    def test_duplicate(self):
        line=sample().splitlines()[2]
        with self.assertRaises(AssertionError):validate(sample()+line+'\n',[CASE])
    def test_wrong_shape(self):
        with self.assertRaises(AssertionError):validate(sample().replace('count=151936','count=64'),[CASE])
    def test_wrong_case(self):
        with self.assertRaises(AssertionError):validate(sample().replace('qwen-1-0.gold','qwen-1-2.gold'),[CASE])
    def test_wrong_dispatch(self):
        with self.assertRaises(AssertionError):validate(sample().replace('dispatches=349','dispatches=348'),[CASE])
    def test_fallback(self):
        with self.assertRaises(AssertionError):validate(sample().replace('0x15d,0x0','0x15d,0x1'),[CASE])
if __name__=='__main__':unittest.main()
