"""真正编译的C worker配合fake计算边界；这里只证明协议和状态所有权。
完整GPU数学另在guest数值验收，绝不把此文件的递增token算作模型输出。
"""
import hashlib
import os
from pathlib import Path
import socket
import struct
import subprocess
import sys
import tempfile
import unittest

ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT))
from host import protocol as p
from host.client import Client,ChatError


class Protocol(unittest.TestCase):
    def test_every_split_and_coalesced_frames(self):
        data=p.frame(p.Type.INFO,1)+p.frame(p.Type.CANCEL,2,struct.pack('<Q',1))
        for split in range(len(data)+1):
            reader=p.Reader();events=reader.feed(data[:split])+reader.feed(data[split:]);reader.eof()
            self.assertEqual([e[:2] for e in events],[(p.Type.INFO,1),(p.Type.CANCEL,2)])
        reader=p.Reader();reader.feed(data[:3])
        with self.assertRaises(EOFError):reader.eof()

    def test_reject_headers_and_lengths(self):
        good=bytearray(p.frame(p.Type.INFO,1))
        for offset,value in [(0,0),(4,2),(12,1),(16,0)]:
            bad=good.copy();bad[offset]=value
            with self.assertRaises(ValueError):p.Reader().feed(bad)
        bad=good.copy();struct.pack_into('<I',bad,8,65537)
        with self.assertRaises(ValueError):p.Reader().feed(bad)
        for args in [(1,[],[],1),(1,[],[1],0),(1,[],[1]*256,2)]:
            with self.assertRaises(ValueError):p.generate(*args)
        self.assertEqual(p.HEADER.size,24);self.assertEqual(p.STATE.size,112)


class Worker(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory(prefix='gpgpu-chat-worker-')
        root=Path(self.temp.name)
        self.boot=b'GCHATM1\0'+struct.pack('<6I',1,256,151936,2,151645,151643)+bytes(96)
        self.identity=hashlib.sha256(self.boot).digest()
        (root/'boot.bin').write_bytes(self.boot)
        self.sock,child=socket.socketpair()
        # 测试可通过环境变量指定ASan/UBSan构建；产品不读取这些注入变量。
        binary=Path(os.environ.get('CHAT_TEST_WORKER',ROOT/'build/worker-fake'))
        self.proc=subprocess.Popen([str(binary),'--model',str(root/'fake-model'),
            '--manifest',str(root/'boot.bin'),'--fd',str(child.fileno())],pass_fds=[child.fileno()],
            stdout=subprocess.PIPE,stderr=subprocess.PIPE)
        child.close();self.client=Client(self.sock,self.identity)

    def tearDown(self):
        self.sock.close()
        if self.proc.poll() is None:
            try:self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:self.proc.kill();self.proc.wait()
        output,error=self.proc.communicate()
        self.assertEqual(output,b'')
        self.assertNotIn(b'AddressSanitizer',error)
        self.assertNotIn(b'runtime error:',error)
        self.temp.cleanup()

    def hello(self):
        self.client.hello(timeout=5)
        self.assertEqual(self.client.snapshot['creates'],1)

    def test_ledger_last_token_and_prefix_reuse(self):
        self.hello()
        r=self.client.generate([4,5],3,timeout=5)
        self.assertEqual(r['ids'],[6,7,8]);self.assertEqual(self.client.ledger,[4,5,6,7])
        r=self.client.generate([4,5,6,7,8,9],2,timeout=5)
        self.assertEqual(r['reused_tokens'],4);self.assertEqual(r['ids'],[10,11])
        r=self.client.generate([2],1,timeout=5)
        self.assertEqual(r['reused_tokens'],0);self.assertEqual(self.client.ledger,[2])
        self.assertEqual(self.client.snapshot['creates'],1)
        self.client.close();self.assertEqual(self.proc.wait(timeout=5),0)

    def test_eos_sample_not_committed(self):
        self.hello();r=self.client.generate([151644],8,timeout=5)
        self.assertEqual(r['ids'],[151645]);self.assertEqual(r['reason'],'eos')
        self.assertEqual(self.client.ledger,[151644])

    def test_stop_and_new_request(self):
        self.hello();epoch=self.client.snapshot['epoch']
        r=self.client.generate([2],64,stopped=lambda:True,timeout=5)
        self.assertEqual(r['reason'],'stopped');self.assertEqual(self.client.ledger,[])
        self.assertNotEqual(self.client.snapshot['epoch'],epoch)
        self.assertEqual(self.client.generate([8],1,timeout=5)['ids'],[9])

    def test_decoder_failure_drains_and_resets(self):
        self.hello()
        def broken(token):raise ValueError('decoder failed')
        # maximum=1覆盖取消恰好晚于DONE，4覆盖下一步仍在途。
        for maximum in (1,4):
            with self.assertRaisesRegex(ValueError,'decoder failed'):
                self.client.generate([1],maximum,on_token=broken,timeout=5)
            self.assertIsNone(self.client.active_request)
            self.assertEqual(self.client.ledger,[])
            self.assertEqual(self.client.snapshot['valid'],0)
            self.assertEqual(self.client.generate([8],1,timeout=5)['ids'],[9])
            self.client.reset()
        self.assertEqual(self.client.snapshot['creates'],1)

    def test_stop_callback_failure_is_safe(self):
        self.hello()
        def broken():raise ValueError('stop callback failed')
        with self.assertRaisesRegex(ValueError,'stop callback failed'):
            self.client.generate([1],8,stopped=broken,timeout=5)
        self.assertIsNone(self.client.active_request)
        self.assertEqual(self.client.ledger,[])
        self.assertEqual(self.client.generate([3],1,timeout=5)['ids'],[4])

    def test_admission_errors_preserve_health(self):
        self.hello();state=self.client.snapshot
        for payload,code in [(p.generate(state['epoch']+1,[],[1],1),6),
                             (p.GENERATE.pack(state['epoch'],0,1,1,bytes(32))+struct.pack('<I',1),7),
                             (p.GENERATE.pack(state['epoch'],0,1,1,p.ledger_hash([]))+struct.pack('<I',151936),9)]:
            rid=self.client.send(p.Type.GENERATE,payload)
            with self.assertRaises(ChatError) as cm:
                while self.client.event_for(rid,__import__('time').monotonic()+5) is None:pass
            self.assertEqual(cm.exception.code,code)
        self.assertEqual(self.client.generate([1],1,timeout=5)['ids'],[2])

    def test_wrong_model_identity_does_not_load(self):
        # 模型清单/EOS有任一字节改变都会改变整个boot身份；错误握手
        # 不准入Create。随后正确身份仍可握手，不污染健康连接。
        self.client.identity=bytes(32)
        with self.assertRaises(ChatError) as cm:self.client.hello(timeout=5)
        self.assertEqual(cm.exception.code,5)
        self.assertEqual(self.client.snapshot['creates'],0)
        self.client.identity=self.identity;self.hello()

    def test_duplicate_request_id_rejected(self):
        # 重发旧ID不是幂等重试，不得静默再执行一个GPU请求。
        self.hello();rid=self.client.next_id
        self.sock.sendall(p.frame(p.Type.INFO,rid))
        with self.assertRaises(ChatError) as cm:
            while self.client.event_for(rid,__import__('time').monotonic()+5) is None:pass
        self.assertEqual(cm.exception.code,2)
        self.assertEqual(self.client.generate([1],1,timeout=5)['ids'],[2])

    def test_disconnect_inflight(self):
        self.hello()
        self.client.send(p.Type.GENERATE,p.generate(self.client.snapshot['epoch'],[],[1],64))
        self.sock.close();self.assertEqual(self.proc.wait(timeout=5),0)

    def test_close_drains_inflight_events(self):
        self.hello()
        self.client.active_request=self.client.send(p.Type.GENERATE,p.generate(self.client.snapshot['epoch'],[],[1],64))
        state=self.client.close();self.assertEqual(state['valid'],0)
        self.assertEqual(self.proc.wait(timeout=5),0)

    def test_log_failure_after_publish_still_tracks_inflight(self):
        self.hello()
        def broken(event,**fields):
            if event=='request' and fields['type']=='GENERATE':
                raise ValueError('log failure after send')
        self.client.log=broken
        with self.assertRaisesRegex(ValueError,'log failure after send'):
            self.client.generate([1],4,timeout=5)
        self.assertIsNotNone(self.client.active_request)
        self.client.log=lambda *args,**kw:None
        self.assertEqual(self.client.close()['valid'],0)
        self.assertEqual(self.proc.wait(timeout=5),0)

    def test_compute_error_and_device_reopen(self):
        self.hello()
        for token,code in [(997,10),(999,10),(998,11)]:
            with self.assertRaises(ChatError) as cm:self.client.generate([token],1,timeout=5)
            self.assertEqual(cm.exception.code,code);self.assertEqual(self.client.snapshot['valid'],0)
            if code==11:
                self.assertTrue(self.client.snapshot['flags']&4)
                self.assertFalse(self.client.snapshot['flags']&1)
            self.client.reset()
            self.assertEqual(self.client.generate([5],1,timeout=5)['ids'],[6])
        self.assertEqual(self.client.snapshot['creates'],2)

    def test_unknown_version_never_loads(self):
        bad=bytearray(p.frame(p.Type.HELLO,1,self.identity));bad[4]=2
        self.sock.sendall(bad);self.assertEqual(self.proc.wait(timeout=5),0)
        self.assertIn(b'creates=0',self.proc.stderr.peek())

    def test_partial_eof_never_loads(self):
        self.sock.sendall(p.frame(p.Type.HELLO,1,self.identity)[:7])
        self.sock.close();self.assertEqual(self.proc.wait(timeout=5),0)

    def test_partial_frame_absolute_deadline(self):
        import time
        started=time.monotonic();self.sock.sendall(p.frame(p.Type.HELLO,1,self.identity)[:7])
        self.assertEqual(self.proc.wait(timeout=35),0)
        self.assertGreaterEqual(time.monotonic()-started,29)

    def test_slow_reader_flood_is_bounded(self):
        data=b''.join(p.frame(p.Type.INFO,i) for i in range(1,1000))
        try:self.sock.sendall(data)
        except (BrokenPipeError,ConnectionResetError):pass
        self.assertEqual(self.proc.wait(timeout=5),0)


if __name__=='__main__':unittest.main(verbosity=2)
