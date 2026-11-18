#!/usr/bin/env python3
"""历史证据审计器的单元测试：使用临时小文件，不修改冻结资产。"""
import hashlib
from pathlib import Path
import sys
import runpy
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from qwen_stage5_evidence import verify_files


class EvidenceIntegrity(unittest.TestCase):
    def test_raw_bytes_and_legacy_formats(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            data = b'raw\r\nserial\r\n'
            (root / 'raw.log').write_bytes(data)
            digest = hashlib.sha256(data).hexdigest()
            self.assertEqual(verify_files(root, {'raw.log': digest}), 1)
            self.assertEqual(verify_files(root, {'raw.log': {'sha256': digest, 'bytes': len(data)}}), 1)
            # 即使文本视觉相同，CRLF变LF也必须拒绝，不能重写历史后说通过。
            (root / 'raw.log').write_bytes(data.replace(b'\r\n', b'\n'))
            with self.assertRaises(ValueError):
                verify_files(root, {'raw.log': digest})

    def test_missing_wrong_size_and_escape(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'data').write_bytes(b'x')
            digest = hashlib.sha256(b'x').hexdigest()
            for entries in ({'missing': digest}, {'data': {'sha256': digest, 'bytes': 2}}, {'../data': digest}):
                with self.subTest(entries=entries), self.assertRaises(ValueError):
                    verify_files(root, entries)


    def test_incomplete_current_gate_never_publishes(self):
        # collector必须先检查全部组再建最终目录；历史成功不能顶替当前缺项。
        collector = runpy.run_path(str(Path(__file__).resolve().parents[1] / 'scripts/收集阶段5B78证据.py'))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            output = root / 'evidence'
            with self.assertRaises(FileNotFoundError):
                collector['freeze'](root, output)
            self.assertFalse(output.exists())


if __name__ == '__main__':
    unittest.main(verbosity=2)
