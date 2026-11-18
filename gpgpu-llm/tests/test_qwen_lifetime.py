#!/usr/bin/env python3
"""编译/执行可独立保留的 Qwen host 生命周期回归，不运行 VM 或 GPU。

运行：python3 -B gpgpu-llm/tests/test_qwen_lifetime.py
可选：--cc clang --build-root /tmp/build
受限沙箱禁止 LSan 扫描其他线程时，可显式加 --no-leak-check；ASan/UBSan
仍然强制开启，不能用该参数关闭 UAF/越界检查，所有权账本断言也仍执行。

默认在 /tmp/build 下创建独立构建目录，保留二进制及编译/运行日志便于复查。
四个 C 程序直接编入被测产品实现，链接器只裁剪未被调用的 GPU 路径；不需要
模型资产、参考 Python 环境或仓库内已有 .a。plan 另链接实际 stream.c 中的
activation planner。全部测试强制 ASan/UBSan，默认同时启用 LSan，缺 sanitizer 应编译失败，
不能跳过后输出通过。退出码/成功行/诊断输出共同决定结果。
"""

import argparse
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STACK = ROOT.parent
OPTIONS = argparse.Namespace(cc=os.environ.get("CC", "cc"), build_root=Path("/tmp/build"),
                             no_leak_check=False)


class QwenLifetime(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        OPTIONS.build_root.mkdir(parents=True, exist_ok=True)
        cls.build = Path(tempfile.mkdtemp(prefix="qwen-lifetime-", dir=OPTIONS.build_root))
        print(f"host 构建/日志目录：{cls.build}", flush=True)
        cls.env = os.environ.copy()
        # 不让外部 ASAN_OPTIONS 静默关闭内存诊断；LSan 的降级必须显式指定。
        leaks = int(not OPTIONS.no_leak_check)
        cls.env["ASAN_OPTIONS"] = f"detect_leaks={leaks}:halt_on_error=1:abort_on_error=1"
        cls.env["UBSAN_OPTIONS"] = "halt_on_error=1:print_stacktrace=1"
        print(f"ASan=on UBSan=on LSan={'on' if leaks else 'off（显式参数）'}", flush=True)
        cls.binaries = {}
        for stem in ("qwen-plan-test", "qwen-storage-test", "qwen-unmap-test", "llm-control-test"):
            binary = cls.build / stem
            command = shlex.split(OPTIONS.cc) + [
                "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE",
                "-ffunction-sections", "-fdata-sections", "-fno-omit-frame-pointer",
                # Linux host 避免 PIE 地址随机化与 ASan shadow 的偶发映射冲突。
                "-fno-pie", "-no-pie", "-fsanitize=address,undefined",
                f"-I{STACK / 'include/uapi'}", f"-I{STACK / 'gpgpu-runtime/include'}",
                str(ROOT / "tests" / f"{stem}.c"),
            ]
            if stem in ("qwen-plan-test", "llm-control-test"):
                command.append(str(STACK / "gpgpu-ops/stream.c"))
            command += ["-Wl,--gc-sections", "-pthread", "-lm", "-o", str(binary)]
            result = subprocess.run(command, cwd=cls.build, env=cls.env,
                                    capture_output=True, text=True, timeout=60)
            log = "$ " + shlex.join(command) + "\n" + result.stdout + result.stderr
            (cls.build / f"{stem}.compile.log").write_text(log)
            if result.returncode:
                raise AssertionError(f"{stem} 编译失败（exit={result.returncode}）\n{log}")
            cls.binaries[stem] = binary

    def execute(self, stem, marker):
        """只运行 host 二进制；不以 ASan 正常启动或退出零单独证明用例完成。"""
        result = subprocess.run([str(self.binaries[stem])], cwd=self.build, env=self.env,
                                capture_output=True, text=True, timeout=30)
        output = result.stdout + result.stderr
        (self.build / f"{stem}.run.log").write_text(
            f"exit={result.returncode}\n" + output)
        self.assertEqual(result.returncode, 0, output)
        self.assertEqual(sum(line.startswith(marker) for line in result.stdout.splitlines()), 1, output)
        self.assertEqual(result.stderr, "", output)
        print(result.stdout.rstrip(), flush=True)

    def test_model_profile_and_long_prefill_control(self):
        self.execute("llm-control-test", "LLM_CONTROL_TOTAL=PASS")

    def test_actual_plan_and_cross_query_writes(self):
        self.execute("qwen-plan-test", "QWEN_PLAN_HOST=PASS ")

    def test_storage_policy_typed_tiles_and_windows(self):
        self.execute("qwen-storage-test", "QWEN_STORAGE_HOST=PASS ")

    def test_real_runtime_unmap_error_ownership(self):
        self.execute("qwen-unmap-test", "QWEN_UNMAP_HOST=PASS ")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=OPTIONS.cc, help="host C 编译器，可用 CC 环境变量指定")
    parser.add_argument("--build-root", type=Path, default=OPTIONS.build_root)
    parser.add_argument("--no-leak-check", action="store_true",
                        help="仅在 LSan 线程扫描被沙箱禁止时关闭 LSan，保留 ASan/UBSan")
    OPTIONS, remaining = parser.parse_known_args()
    OPTIONS.build_root = OPTIONS.build_root.resolve()
    unittest.main(argv=[__file__] + remaining, verbosity=2)
