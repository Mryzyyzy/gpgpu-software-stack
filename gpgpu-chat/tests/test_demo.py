"""一键入口的所有权回归：同一个连接传给CLI，正常/错误均只关闭自己的VM。
这里隔离QEMU和文字资产，真实模型/协议已由独立guest组验证。
"""
import contextlib
import io
from pathlib import Path
import sys
from types import SimpleNamespace
import unittest
from unittest.mock import Mock,patch

CHAT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(CHAT))
from host import demo

class Entry(unittest.TestCase):
    def harness(self,args,error=None):
        connection=object()
        vm=SimpleNamespace(run=Path('/tmp/not-created-by-unit'),port=Path('/tmp/no-unit-socket'),identity={},
                           connect=Mock(return_value=connection),close=Mock())
        with patch.object(sys,'argv',['gpgpu-chat','--run-dir','/tmp/not-created-by-unit',*args]), \
             patch.object(demo,'ModelText') as model,patch.object(demo,'VM',return_value=vm) as factory, \
             patch.object(demo.cli,'run',side_effect=error,return_value=0) as frontend, \
             contextlib.redirect_stderr(io.StringIO()):
            if error:
                with self.assertRaisesRegex(type(error),'original failure'):demo.main()
            else:self.assertEqual(demo.main(),0)
            factory.assert_called_once();vm.connect.assert_called_once();vm.close.assert_called_once()
            self.assertIs(frontend.call_args.kwargs['connected_socket'],connection)
            self.assertIs(frontend.call_args.kwargs['text'],model.return_value)
            self.assertTrue(model.call_args.kwargs['verify_weights'])
            vm.launch_options=factory.call_args.kwargs
            return vm,factory.call_args.kwargs['mode']

    def test_same_connection_product_route_and_single_owner(self):
        for args,mode in [([], 'worker-pooled'),(['--strategy','direct'],'worker'),
                           (['--strategy','snapshot'],'worker-snapshot'),(['--strategy','causal'],'worker-causal'),
                           (['--strategy','pooled'],'worker-pooled')]:
            vm,actual=self.harness(args)
            self.assertEqual(actual,mode);self.assertNotIn('verified',actual)
            self.assertEqual(vm.identity['application_outcome'],'SUCCESS')

    def test_build_and_scheduling_are_explicit_and_debug_remains_available(self):
        vm,_=self.harness([])
        self.assertEqual(vm.launch_options['qemu_build'],'optimized')
        self.assertEqual(vm.launch_options['queue_scheduling'],'eager')
        vm,_=self.harness(['--qemu-build','debug','--strategy','causal'])
        self.assertEqual(vm.launch_options['qemu_build'],'debug')
        self.assertEqual(vm.launch_options['queue_scheduling'],'idle')
        vm,_=self.harness(['--queue-scheduling','idle'])
        self.assertEqual(vm.launch_options['queue_scheduling'],'idle')

    def test_original_error_is_recorded_before_owned_vm_cleanup(self):
        vm,_=self.harness([],TimeoutError('original failure'))
        self.assertEqual(vm.identity['application_outcome'],'FAIL')
        self.assertEqual(vm.identity['application_error_type'],'TimeoutError')
        self.assertEqual(vm.identity['application_error'],'original failure')

    def test_invalid_budget_precedes_asset_and_vm_side_effects(self):
        with patch.object(sys,'argv',['gpgpu-chat','--max-new','0']),patch.object(demo,'VM') as factory, \
             patch.object(demo,'ModelText') as model,contextlib.redirect_stderr(io.StringIO()):
            with self.assertRaises(SystemExit):demo.main()
            factory.assert_not_called();model.assert_not_called()

if __name__=='__main__':unittest.main(verbosity=2)
