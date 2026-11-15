#!/usr/bin/env python3
"""复审门禁的失败反例；仅解析文本和临时目录，不启动QEMU或覆盖旧实验。"""
import itertools
import os
from pathlib import Path
import runpy
import subprocess
import tempfile
import unittest
import test_4b56_perf as base
SCRIPTS=Path(__file__).resolve().parents[1]/'scripts'
P=runpy.run_path(str(SCRIPTS/'汇总阶段4AB复审.py'))
R=base.R

def trace_fixture():
    rows=[]
    for phase in (1,6,2,5,3,8,4):
        ctx=0 if phase==6 else 1
        rows.append(f' task [000] ... 1.000: gpgpu_accel_memory: devfn=20 phase={phase} ctx={ctx} epoch=1 seq={10 if ctx else 0} token={11 if ctx else 0} gen=1 gpuva=100000 status=0')
    return '4AB_TRACE_BEGIN\n# entries-in-buffer/entries-written: 7/7 #P:2\n'+'\n'.join(rows)+'\n4AB_TRACE_END\n'

def review(debug=False):
    text=trace_fixture()+''.join(f'4AB_REVIEW {i:02d} PASS 真实行为\n' for i in range(1,5))+'4AB_REVIEW_TOTAL=4 PASS\n'
    if debug: return text+'4AB_REVIEW_PERF_MODE=diagnostic-skip\n'
    for fast,round_ in itertools.product((0,1),range(3)):
        text+=(f'4AB_REVIEW_PERF fast={fast} round={round_} jobs=16 wall_ns=100 cpu_ns=50 '+
               f'attempts={0 if fast else 16} h2d=0 d2h=0 refs=0\n')
    return text+'4AB_REVIEW_PERF_TOTAL=6 PASS\n'

class Parser(unittest.TestCase):
    def test_complete_and_diagnostic(self):
        self.assertEqual(len(P['parse'](review())),6)
        self.assertEqual(P['parse'](review(True),True),[])
        self.assertEqual(len(P['summarize'](P['parse'](review()))),2)
    def test_missing_duplicate_and_wrong_attempts(self):
        good=review();line=next(x for x in good.splitlines() if x.startswith('4AB_REVIEW_PERF '))
        for bad in (good.replace(line+'\n',''),good+line+'\n',good.replace('attempts=16','attempts=0',1)):
            with self.assertRaises(ValueError): P['parse'](bad)
    def test_resources_and_real_residency(self):
        for key in ('h2d','d2h','refs'):
            with self.assertRaises(ValueError):P['parse'](review().replace(key+'=0',key+'=1',1))
    def test_diagnostic_rejects_normal_timing(self):
        with self.assertRaises(ValueError):P['parse'](review()+review(True),True)
    def test_review_output_requires_both_old_and_new(self):
        for debug in (False,True):
            text=base.Applications().log(debug)+review(debug)+'GPGPU_4REVIEW_RESULT=0\n'
            out=R['ReviewOutput'](debug);out.feed(text.encode());self.assertTrue(out.passed(0));self.assertFalse(out.passed(1))
            out=R['ReviewOutput'](debug);out.feed((text+'GPGPU_4REVIEW_RESULT=1\n').encode());self.assertFalse(out.passed(0))
    def test_old_total_cannot_replace_review(self):
        out=R['ReviewOutput'](True);out.feed((base.Applications().log(True)+'GPGPU_4REVIEW_RESULT=0\n').encode());self.assertFalse(out.passed(0))
    def test_device_features_are_explicit(self):
        args=base.old.SimpleNamespace(qemu='qemu',kernel='bzImage',image='rootfs',gpuvm=True,phase='4review')
        devices=[x for x in R['qemu_command'](args) if x.startswith('gpgpu,addr=')];self.assertEqual(len(devices),1)
        for key in ('gpuvm','replay','maintenance','access'):self.assertIn('experimental-'+key+'=on',devices[0])

class Trace(unittest.TestCase):
    def test_valid_boundary_order(self): self.assertEqual(len(P['parse_trace'](trace_fixture())),7)
    def test_release_before_revoke(self):
        with self.assertRaises(ValueError):P['parse_trace'](trace_fixture().replace('phase=3','phase=4',1))
    def test_resume_requires_its_own_token(self):
        line=next(x for x in trace_fixture().splitlines() if 'phase=5 ' in x)
        with self.assertRaises(ValueError):P['parse_trace'](trace_fixture().replace(line,line.replace('token=11','token=12')))
    def test_missing_real_migration(self):
        with self.assertRaises(ValueError):P['parse_trace'](trace_fixture().replace('phase=6','phase=7',1))
    def test_trace_loss_or_truncation(self):
        for bad in (trace_fixture().replace('7/7','7/8'),trace_fixture().replace('4AB_TRACE_END','')):
            with self.assertRaises(ValueError):P['parse_trace'](bad)

class Delivery(unittest.TestCase):
    def test_used_run_dir_is_rejected_before_make(self):
        with tempfile.TemporaryDirectory() as name:
            root=Path(name);run=root/'run';run.mkdir();sentinel=run/'host.log';sentinel.write_bytes(b'old frozen bytes\r\n')
            # make替身即使被错误调用也只写临时目录并退出，不启动真实构建/guest。
            bin_=root/'bin';bin_.mkdir();fake=bin_/'make'
            fake.write_text('#!/bin/sh\ntouch "$RUN_DIR/prohibited"\nexit 99\n');fake.chmod(0o755)
            env={**os.environ,'RUN_DIR':str(run),'PATH':str(bin_)+os.pathsep+os.environ['PATH']}
            result=subprocess.run(['bash',str(SCRIPTS/'运行阶段4B56全门禁.sh')],env=env,capture_output=True,timeout=5)
            self.assertEqual(result.returncode,1);self.assertFalse((run/'prohibited').exists())
            self.assertEqual(sentinel.read_bytes(),b'old frozen bytes\r\n')
    def test_frozen_manifest_cannot_be_replaced(self):
        with tempfile.TemporaryDirectory() as name:
            root=Path(name);frozen=root/'manifest.json';frozen.write_bytes(b'{"snapshot":"old"}\n')
            result=subprocess.run(['python3','-B',str(SCRIPTS/'保存阶段4B56证据.py'),str(root/'missing'),str(root)],capture_output=True,timeout=5)
            self.assertEqual(result.returncode,2);self.assertEqual(frozen.read_bytes(),b'{"snapshot":"old"}\n')

if __name__=='__main__':unittest.main()
