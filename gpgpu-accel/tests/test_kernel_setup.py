#!/usr/bin/env python3
"""用假内核树验证setup拒绝危险状态，并验证外部MO路径；不构建真实内核。"""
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


class ModuleOutputTest(unittest.TestCase):
    def build_dir(self, requested):
        # 只增设打印变量的目标，不执行modules recipe。回归真实遇到的GNU
        # make命令行变量优先级问题：普通 := 不能规范化命令行BUILD_DIR。
        driver = SCRIPT.parents[1]
        result = subprocess.run([
            "make", "--no-print-directory", "-s",
            "--eval=print-build-dir:;@echo '$(BUILD_DIR)'",
            "print-build-dir", f"BUILD_DIR={requested}",
        ], cwd=driver, text=True, capture_output=True, check=True)
        return result.stdout.strip()

    def test_relative_module_output_is_anchored_in_driver(self):
        self.assertEqual(self.build_dir("build/4a4-path-test"),
                         str(SCRIPT.parents[1] / "build/4a4-path-test"))

    def test_absolute_module_output_is_preserved(self):
        self.assertEqual(self.build_dir("/tmp/gpgpu-4a4-path-test"),
                         "/tmp/gpgpu-4a4-path-test")


if __name__ == "__main__":
    unittest.main()
