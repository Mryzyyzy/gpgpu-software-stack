#!/usr/bin/env python3
"""只用临时假内核树测试setup拒绝危险状态，不修改用户的Linux配置或源码。"""
import os
import pathlib
import subprocess
import tempfile
import unittest

SCRIPT = pathlib.Path(__file__).resolve().parents[1] / "scripts/准备阶段3A内核.sh"


class KernelSetupTest(unittest.TestCase):
    def run_setup(self, root):
        return subprocess.run(["bash", str(SCRIPT)], env={**os.environ, "KERNEL": str(root)},
                              text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)

    def test_partial_integration_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            accel = root / "drivers/accel"
            accel.mkdir(parents=True)
            (accel / "Kconfig").write_text('source "drivers/accel/gpgpu/Kconfig"\n')
            (accel / "Makefile").write_text("# 未集成GPGPU\n")
            result = self.run_setup(root)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("内核集成不完整", result.stdout)
            self.assertFalse((accel / "gpgpu").exists())

    def test_wrong_source_link_is_rejected(self):
        with tempfile.TemporaryDirectory() as directory:
            root = pathlib.Path(directory)
            accel = root / "drivers/accel"
            accel.mkdir(parents=True)
            (accel / "Kconfig").write_text('source "drivers/accel/gpgpu/Kconfig"\n')
            (accel / "Makefile").write_text('obj-$(CONFIG_DRM_ACCEL_GPGPU) += gpgpu/\n')
            wrong = root / "old-driver"
            wrong.mkdir()
            (accel / "gpgpu").symlink_to(wrong)
            result = self.run_setup(root)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("源码链接指向其他目录", result.stdout)
            self.assertEqual((accel / "gpgpu").resolve(), wrong)


if __name__ == "__main__":
    unittest.main()
