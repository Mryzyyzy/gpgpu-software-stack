#!/usr/bin/env python3
"""仅测试日志解析防漏，不伪装成真实GPU模型运行；真实门禁另起guest。"""
import pathlib,subprocess,unittest,warnings
from acceptance import validate_tiny,CASES,GREEDY

def sample():
    lines=['5A78_BACKEND=2']
    for l in (1,2,4):
        for case in CASES:lines.append(f'5A78_TRACE layers={l} case={case} tensors={3+17*l} elements=1 max_abs=0 PASS')
        for tag in ('KV','STATE','RESOURCE','ALLOC','NUMERIC_ERROR'):lines.append(f'5A78_{tag} layers={l} fixture PASS')
        for r in range(3):
            tokens=','.join(map(str,GREEDY[l]));lines.append(f'5A78_GREEDY layers={l} round={r} tokens={tokens} PASS')
            lines.append(f'5A78_BENCH layers={l} round={r} total_ns=123 dispatches={8*(4+20*l)} peak_vram=4096 PASS')
    lines+=['5A78_COUNTS=0x157b,0x0','5A78_GUEST=PASS','5A78_GUEST_RESULT=0']
    return '\n'+'\n'.join(lines)+'\n'
class TestAcceptance(unittest.TestCase):
    def test_script_syntax(self):
        root=pathlib.Path(__file__).resolve().parents[1]
        with warnings.catch_warnings():
            warnings.simplefilter('error',SyntaxWarning)
            for folder in ('scripts','tools','tests'):
                for path in (root/folder).glob('*.py'):compile(path.read_text(),str(path),'exec')
        for path in (root/'scripts').glob('*.sh'):subprocess.run(['bash','-n',str(path)],check=True)
    def test_guest_cli(self):
        # host只执行解析/--help分支，不把缺设备报错当模型测试成功。
        binary=pathlib.Path(__file__).resolve().parents[1]/'build/gpgpu-tiny-test'
        help=subprocess.run([str(binary),'--help'],capture_output=True,text=True)
        self.assertEqual(help.returncode,0);self.assertIn('guest用法',help.stdout)
        for value in ('0','3','junk','1junk','4294967297'):
            bad=subprocess.run([str(binary),'--layers',value],capture_output=True,text=True)
            self.assertNotEqual(bad.returncode,0);self.assertIn('check=',bad.stderr)
    def test_complete(self):validate_tiny(sample(),[1,2,4],2)
    def test_missing(self):
        for line in sample().splitlines():
            if line.startswith('5A78_TRACE'):
                with self.assertRaises(AssertionError):validate_tiny(sample().replace(line+'\n',''),[1,2,4],2)
    def test_duplicate(self):
        line=next(x for x in sample().splitlines() if x.startswith('5A78_BENCH'))
        with self.assertRaises(AssertionError):validate_tiny(sample()+line+'\n',[1,2,4],2)
    def test_wrong_token(self):
        with self.assertRaises(AssertionError):validate_tiny(sample().replace('tokens=1,','tokens=2,',1),[1,2,4],2)
    def test_wrong_backend(self):
        with self.assertRaises(AssertionError):validate_tiny(sample(),[1,2,4],1)
    def test_fallback(self):
        with self.assertRaises(AssertionError):validate_tiny(sample().replace('0x157b,0x0','0x157b,0x1'),[1,2,4],2)
    def test_exit_code(self):
        with self.assertRaises(AssertionError):validate_tiny(sample().replace('RESULT=0','RESULT=1'),[1,2,4],2)
if __name__=='__main__':unittest.main()
