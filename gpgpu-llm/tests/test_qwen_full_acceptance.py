#!/usr/bin/env python3
"""host：验收器拒绝缺题/重复/漏轮次/错误token/回退/泄漏。

以下构造文本只测试日志门禁，不是GPU证据。期望dispatch数独立冻结为
Hello单token每步1538、8步12304；不调用被测执行器算出期望。
"""
import importlib.util
import pathlib
import unittest

ROOT=pathlib.Path(__file__).resolve().parents[1]
spec=importlib.util.spec_from_file_location('full_acceptance',ROOT/'scripts/运行阶段5B34验收.py')
module=importlib.util.module_from_spec(spec);spec.loader.exec_module(module)
REFERENCE={'profile':'fp32','cases':[{'tokens':[9707],'generated':[11,358,2776,4460,311,1855,264,729]}]}

def sample():
    tokens=REFERENCE['cases'][0]['generated'];rows=[]
    for s,t in enumerate(tokens):
        rows.append(f'5B34_STEP_BEGIN case=0 round=0 kind=greedy step={s} position={s}')
        rows.append(f'5B34_LOGITS case=0 round=0 kind=greedy step={s} count=151936 next={t} max_abs=0 max_rel=0 rms=0 worst=0 cosine=1 top5=5 margin=1 nan=0 inf=0 PASS')
    rows+=['5B34_SEQUENCE case=0 round=0 kind=greedy tokens='+','.join(map(str,tokens))+' PASS',
           '5B34_GUEST=PASS sequences=1 calls=8 logits=8 dispatches=12304 resources_zero=1',
           '5B34_GUEST_RESULT=0','5B34_COUNTS=0x3010,0x0']
    rows += [k+' 0' for k in ('contexts','jobs','images','mappings','system_bos','vram_bos','vram_bytes','attachments','dma_maps','pt_bytes')]
    return '\n'+'\n'.join(rows)+'\n'

def validate(s):return module.validate(s,'greedy',1,[0],REFERENCE)

class FullAcceptance(unittest.TestCase):
    def test_complete(self):self.assertEqual(validate(sample())['fast_dispatches'],12304)
    def test_remove_every_record(self):
        for line in sample().splitlines():
            if line:
                with self.subTest(line=line),self.assertRaises(AssertionError):validate(sample().replace(line+'\n','',1))
    def test_duplicate_every_record(self):
        for line in sample().splitlines():
            if line:
                with self.subTest(line=line),self.assertRaises(AssertionError):validate(sample()+line+'\n')
    def test_wrong_values(self):
        for old,new in [('count=151936','count=4096'),('next=11 ','next=12 '),('0x3010,0x0','0x3010,0x1'),
                        ('0x3010,0x0','0x300f,0x0'),('round=0','round=1'),('calls=8','calls=7'),
                        ('GUEST_RESULT=0','GUEST_RESULT=1'),('pt_bytes 0','pt_bytes 4096'),
                        ('nan=0','nan=1'),('11,358,2776','12,358,2776')]:
            # nan字段的否定由下面显式数值/非有限标记检查覆盖。
            with self.subTest(old=old),self.assertRaises(AssertionError):validate(sample().replace(old,new))
    def test_missing_rounds(self):
        with self.assertRaises(AssertionError):module.validate(sample(),'greedy',3,[0],REFERENCE)
    def test_missing_teacher(self):
        with self.assertRaises(AssertionError):module.validate(sample(),'both',1,[0],REFERENCE)
    def test_wrong_order(self):
        rows=sample().splitlines()
        a=next(i for i,line in enumerate(rows) if line.startswith('5B34_LOGITS ') and 'step=1 ' in line)
        b=next(i for i,line in enumerate(rows) if line.startswith('5B34_LOGITS ') and 'step=2 ' in line)
        rows[a],rows[b]=rows[b],rows[a]
        with self.assertRaises(AssertionError):validate('\n'.join(rows)+'\n')
    def test_kernel_warning(self):
        with self.assertRaises(AssertionError):validate(sample()+'WARNING: test-only\n')

if __name__=='__main__':unittest.main()
