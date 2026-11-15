#!/usr/bin/env python3
"""测试日志门禁自身：半截/重复/伪造资源归零都不能生成正式性能成果。"""
import itertools
import re
from pathlib import Path
import runpy
import unittest
import test_guest_runner as old
M=runpy.run_path(str(Path(__file__).resolve().parents[1]/"scripts/汇总阶段4B56性能.py"))
R=old.RUNNER_MODULE

def matrix():
    # 固定字段顺序；set受PYTHONHASHSEED影响，不能让负例替换依赖尾部空格。
    lines=[]
    for values in itertools.product(*M['DIMENSIONS']):
        row=dict.fromkeys(sorted(M['FIELDS']),0);row.update(zip(M['KEYS'],values))
        row.update(wall_ns=10,cpu_ns=5,faults=1,hmm=1)
        lines.append('4B56_PERF '+' '.join(f'{k}={v}' for k,v in row.items()))
    return '\n'.join(lines)+'\n4B56_PERF_TOTAL=972 PASS\n4B56_PERF_MODE=normal\n'

def extra():
    lines=[]
    for kind in range(3):
        items=((1,2),(16,2),(256,2)) if kind==0 else ((3,2),(26,2),(256,2)) if kind==1 else ((1,10),(1,100))
        for (p,i),m,w,c,r in itertools.product(items,range(3),(1,4,16),(0,100) if kind==2 else (100,),range(3)):
            row=dict.fromkeys(sorted(M['EXTRA_FIELDS']),0);row.update(kind=kind,pages=p,iterations=i,mode=m,window=w,cooldown=c,round=r,wall_ns=10,faults=1,hmm=1)
            lines.append('4B56_EXTRA '+' '.join(f'{k}={v}' for k,v in row.items()))
    return '\n'.join(lines)+'\n4B56_EXTRA_TOTAL=270 PASS\n'

class Performance(unittest.TestCase):
    def test_complete_and_three_round_summary(self):
        rows=M['parse'](matrix());self.assertEqual(len(rows),972)
        self.assertEqual(len(M['summarize'](rows)),324)
        self.assertEqual(len(M['parse_extra'](extra())),270)
    def test_missing_duplicate_and_unknown_dimension(self):
        good=matrix(); first=good.splitlines()[0]
        for bad in (good[len(first)+1:],good+first+'\n',re.sub(r'\bwindow=1\b','window=2',good,count=1)):
            with self.assertRaises(ValueError): M['parse'](bad)
    def test_leaks_false_system_and_warning(self):
        good=matrix()
        for bad in (good.replace('refs=0','refs=1',1),good.replace('h2d=0','h2d=4096',1),good+'WARNING: lock order\n'):
            with self.assertRaises(ValueError): M['parse'](bad)
    def test_extra_missing_duplicate_and_no_gpu_work(self):
        good=extra();first=good.splitlines()[0]
        for bad in (good[len(first)+1:],good+first+'\n',good.replace('faults=1','faults=0',1)):
            with self.assertRaises(ValueError): M['parse_extra'](bad)

class Applications(unittest.TestCase):
    def log(self,debug=True):
        return ('4B56_OPERATORS mode=1 PASS\n4B56_OPERATORS mode=2 PASS\n'+
            ''.join(f'4B56_LIFE {i:02d} PASS 真实撤根\n' for i in range(1,8))+'4B56_LIFE_TOTAL=7 PASS\n'+
            ('4B56_PERF_MODE=diagnostic-skip\n' if debug else matrix()+extra())+
            old.Phase4B34Test().log(debug)+'阶段 4B56 guest 自动验收通过\nGPGPU_4B56_RESULT=0\n')
    def test_complete_chunked_utf8_and_exit_status(self):
        for debug in (False,True):
            out=R['ApplicationsOutput'](debug);raw=self.log(debug).encode()
            chunk=71 if debug else 16381
            for off in range(0,len(raw),chunk):out.feed(raw[off:off+chunk])
            self.assertTrue(out.passed(0));self.assertFalse(out.passed(1))
    def test_missing_lifetime_and_negative_result(self):
        good=self.log()
        for bad in (good.replace('4B56_LIFE 06 PASS 真实撤根\n',''),good+'GPGPU_4B56_RESULT=1\n',good+'WARNING: regression\n'):
            out=R['ApplicationsOutput'](True);out.feed(bad.encode());self.assertFalse(out.passed(0))
    def test_diagnostic_cannot_smuggle_timing_or_skip_normal(self):
        for debug,log in ((True,self.log()+matrix()),(False,self.log())):
            out=R['ApplicationsOutput'](debug);out.feed(log.encode());self.assertFalse(out.passed(0))
    def test_explicit_device_features(self):
        args=old.SimpleNamespace(qemu='qemu',kernel='bzImage',image='rootfs',gpuvm=True,phase='4b56')
        devices=[x for x in R['qemu_command'](args) if x.startswith('gpgpu,addr=')]
        self.assertEqual(len(devices),1)
        for feature in ('gpuvm','replay','maintenance','access'): self.assertIn('experimental-'+feature+'=on',devices[0])

if __name__=='__main__': unittest.main()
