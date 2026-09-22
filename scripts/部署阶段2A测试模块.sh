#!/usr/bin/env bash
# 将阶段 2 KMD 和 guest 回归程序放入 Buildroot ext2 根目录。
# 这是可重复的临时测试部署；正式集成会改为 Buildroot overlay/post-build。
set -euo pipefail

workspace=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
kernel="$workspace/linux-7.2"
module_dir="$workspace/gpgpu-software-stack/gpgpu-kmd"
module="$module_dir/gpgpu.ko"
test_bin="$module_dir/tests/gpgpu-2b-test"
info_bin="$module_dir/tests/gpgpu-info"
stress_bin="$module_dir/tests/gpgpu-stress-test"
terminal_bin="$module_dir/tests/gpgpu-terminal-test"
bench_bin="$module_dir/tests/gpgpu-bar2-bench"
runtime_dir="$workspace/gpgpu-software-stack/gpgpu-runtime"
smoke_bin="$runtime_dir/gpgpu-smoke"
rootfs="$workspace/buildroot-2025.02/output/images/rootfs.ext2"
cross_cc="$workspace/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"

# 树外模块仍由 Linux 的 Kbuild、配置和头文件编译，但源码不在 Linux 树中。
make -C "$kernel" M="$module_dir" modules

# 同时交叉编译 2B/2C UAPI 回归和 2D UMD smoke。
make -C "$module_dir/tests" CC="$cross_cc"
make -C "$runtime_dir" CC="$cross_cc"

# debugfs 可直接编辑 ext2，无需 loop mount 或 root 权限。
debugfs -w -R 'rm /gpgpu.ko' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $module /gpgpu.ko" "$rootfs"
debugfs -w -R 'rm /gpgpu-2b-test' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $test_bin /gpgpu-2b-test" "$rootfs"
debugfs -w -R 'rm /gpgpu-info' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $info_bin /gpgpu-info" "$rootfs"
debugfs -w -R 'rm /gpgpu-stress-test' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $stress_bin /gpgpu-stress-test" "$rootfs"
debugfs -w -R 'rm /gpgpu-terminal-test' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $terminal_bin /gpgpu-terminal-test" "$rootfs"
debugfs -w -R 'rm /gpgpu-bar2-bench' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $bench_bin /gpgpu-bar2-bench" "$rootfs"
debugfs -w -R 'rm /gpgpu-smoke' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $smoke_bin /gpgpu-smoke" "$rootfs"

printf '%s\n' '已部署 /gpgpu.ko、/gpgpu-info、/gpgpu-2b-test、/gpgpu-stress-test、/gpgpu-terminal-test、/gpgpu-bar2-bench 和 /gpgpu-smoke；guest 内先 insmod，再运行测试程序。'

# # 清理 GPGPU 内核模块的 .o、.ko、.cmd 等生成文件
# make -C /home/yzy/work/gpgpu/linux-7.2 M=/home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-kmd clean

# # 清理测试程序的可执行文件
# make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-kmd/tests clean