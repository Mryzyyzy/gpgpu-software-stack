"""界面控制流测试：替换通信边界，不执行或冒称模型推理。
验证一次性输入不会因continue误进入无限循环，连接失败也恢复信号/文件。
"""
import argparse
import contextlib
import io
from pathlib import Path
import sys
from unittest import mock
import unittest

ROOT=Path(__file__).resolve().parents[1];sys.path.insert(0,str(ROOT))
from host import cli


class Stream:
    def put(self,token):return str(token)
    def finish(self):return ''


class Text:
    identity=bytes(32);stop_ids=(151645,151643)
    def encode(self,messages):return [1]
    def decode(self,ids):return ''.join(map(str,ids))
    def stream(self):return Stream()


class Boundary:
    calls=0;closed=0
    def __init__(self,*args):self.snapshot=None;self.active_request=None
    def hello(self):self.snapshot={'valid':0}
    def generate(self,tokens,maximum,on_token,stopped):
        Boundary.calls+=1;on_token(2)
        return {'ids':[2],'reason':'eos','ttft_ns':1}
    def close(self):Boundary.closed+=1


class CLI(unittest.TestCase):
    def setUp(self):Boundary.calls=Boundary.closed=0
    def args(self,prompt):
        return argparse.Namespace(manifest='unused',socket='/unused',max_new=16,
                                  system='简短回答',prompt=prompt,log=None)

    def test_one_shot_and_literal_slash(self):
        for value in ('问题','/new','/stats','/help'):
            before=Boundary.calls
            with mock.patch.object(cli,'Client',Boundary),mock.patch.object(cli.socket,'socket'),contextlib.redirect_stdout(io.StringIO()) as out,contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(cli.run(self.args(value),Text()),0)
            self.assertEqual(Boundary.calls,before+1)
            self.assertEqual(out.getvalue(),'2\n')
        self.assertEqual(Boundary.closed,4)

    def test_empty_one_shot_fails_without_generation(self):
        with mock.patch.object(cli,'Client',Boundary),mock.patch.object(cli.socket,'socket'),contextlib.redirect_stdout(io.StringIO()),contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cli.run(self.args(''),Text()),1)
        self.assertEqual(Boundary.calls,0);self.assertEqual(Boundary.closed,1)

    def test_connected_socket_is_not_reconnected(self):
        sock=mock.Mock()
        with mock.patch.object(cli,'Client',Boundary),contextlib.redirect_stdout(io.StringIO()),contextlib.redirect_stderr(io.StringIO()):
            self.assertEqual(cli.run(self.args('问题'),Text(),connected_socket=sock),0)
        sock.connect.assert_not_called()

    def test_new_reports_real_device_recreation(self):
        # 通信边界只模拟LOST后Create次数增加，核对UI不能错误地声称没上传。
        class Recreated(Boundary):
            def hello(self):self.snapshot={'valid':0,'creates':1}
            def reset(self):self.snapshot={'valid':0,'creates':2};return self.snapshot
        with mock.patch.object(cli,'Client',Recreated),mock.patch.object(cli.socket,'socket'),\
             mock.patch.object(cli.sys,'stdin',io.StringIO('/new\n/quit\n')),\
             contextlib.redirect_stdout(io.StringIO()),contextlib.redirect_stderr(io.StringIO()) as error:
            self.assertEqual(cli.run(self.args(None),Text()),0)
        self.assertIn('重新装载权重',error.getvalue())

    def test_generation_failure_not_masked_by_close_failure(self):
        class Broken(Boundary):
            def generate(self,*args,**kw):raise TimeoutError('original budget')
            def close(self):raise BrokenPipeError('secondary close')
        with mock.patch.object(cli,'Client',Broken),mock.patch.object(cli.socket,'socket'),\
             contextlib.redirect_stdout(io.StringIO()),contextlib.redirect_stderr(io.StringIO()) as error:
            with self.assertRaisesRegex(TimeoutError,'original budget'):
                cli.run(self.args('问题'),Text())
        self.assertIn('secondary close',error.getvalue())

    def test_protocol_failure_never_accepts_next_question(self):
        # 即便是交互模式，协议失真也必须结束会话；不能继续排下一请求。
        class Corrupt(Boundary):
            def generate(self,*args,**kw):
                Boundary.calls+=1;self.active_request=1
                raise cli.ProtocolError('corrupt frame')
        source=io.StringIO('第一问\n不应读取的第二问\n/quit\n')
        with mock.patch.object(cli,'Client',Corrupt),mock.patch.object(cli.socket,'socket'),\
             mock.patch.object(cli.sys,'stdin',source),contextlib.redirect_stdout(io.StringIO()),\
             contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaisesRegex(cli.ProtocolError,'corrupt frame'):
                cli.run(self.args(None),Text())
        self.assertEqual(Boundary.calls,1);self.assertEqual(Boundary.closed,1)
        self.assertEqual(source.readline(),'不应读取的第二问\n')


if __name__=='__main__':unittest.main(verbosity=2)
