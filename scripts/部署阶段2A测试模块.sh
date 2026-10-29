#!/usr/bin/env bash
# 将阶段 2 KMD 和 guest 回归程序放入 Buildroot ext2 根目录。
# 这是可重复的临时测试部署；正式集成会改为 Buildroot overlay/post-build。
set -euo pipefail

workspace=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)
# KDIR 指向 Linux 的输出目录；采用 O=build 后，其中含 .config、生成头文件和 Module.symvers。
# 如需使用其他内核输出目录，可在运行脚本前设置 KERNEL_BUILD=/你的/目录。
kernel_build="${KERNEL_BUILD:-$workspace/linux-7.2/build}"
module_dir="$workspace/gpgpu-software-stack/gpgpu-kmd"
module_build="$module_dir/build"
module="$module_build/gpgpu.ko"
test_bin="$module_build/tests/gpgpu-2b-test"
info_bin="$module_build/tests/gpgpu-info"
stress_bin="$module_build/tests/gpgpu-stress-test"
terminal_bin="$module_build/tests/gpgpu-terminal-test"
bench_bin="$module_build/tests/gpgpu-bar2-bench"
runtime_dir="$workspace/gpgpu-software-stack/gpgpu-runtime"
smoke_bin="$runtime_dir/gpgpu-smoke"
guest_accept_script="$workspace/gpgpu-software-stack/scripts/guest阶段2完整验收.sh"
guest_bar2_script="$workspace/gpgpu-software-stack/scripts/guest阶段2BAR2基线.sh"
rootfs="${ROOTFS:-$workspace/buildroot-2025.02/output/images/rootfs.ext2}"
cross_cc="$workspace/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"

# 尽早报出路径问题，避免花时间编译后才发现 rootfs 或交叉工具链不存在。
for required in "$kernel_build/Makefile" "$rootfs" "$cross_cc" \
                "$guest_accept_script" "$guest_bar2_script"; do
    if [ ! -e "$required" ]; then
        printf '部署失败：找不到必需文件 %s\n' "$required" >&2
        exit 1
    fi
done

# debugfs 会直接写 ext2 镜像；若 QEMU 正在使用这份 rootfs，同时写入可能损坏文件系统。
# fuser 在常见开发环境中由 psmisc 提供；缺少时保留提示，仍让用户自行确认。
if command -v fuser >/dev/null 2>&1; then
    if fuser -s "$rootfs"; then
        printf '部署失败：rootfs 正被其他进程使用。请先正常关闭 QEMU，再重新部署。\n' >&2
        exit 1
    fi
else
    printf '提示：未找到 fuser，无法自动确认 rootfs 是否正被 QEMU 使用。\n' >&2
fi

# 树外模块仍由 Linux 的 Kbuild、配置和头文件编译，但 .ko 等产物写入 KMD 的 build/。
make -C "$module_dir" KDIR="$kernel_build" BUILD_DIR="$module_build"

# 同时交叉编译 2B/2C UAPI 回归到 build/tests，以及 2D UMD smoke。
make -C "$module_dir/tests" CC="$cross_cc" BUILD_DIR="$module_build/tests"
make -C "$runtime_dir" CC="$cross_cc" TRANSPORT=legacy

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
debugfs -w -R 'rm /gpgpu-stage2-accept.sh' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $guest_accept_script /gpgpu-stage2-accept.sh" "$rootfs"
debugfs -w -R 'rm /gpgpu-bar2-baseline.sh' "$rootfs" 2>/dev/null || true
debugfs -w -R "write $guest_bar2_script /gpgpu-bar2-baseline.sh" "$rootfs"

printf '%s\n' '已部署模块、5 个 KMD 测试、UMD smoke 和两个 guest 脚本。guest 内可运行：sh /gpgpu-stage2-accept.sh 或 sh /gpgpu-bar2-baseline.sh。'

# # 清理 GPGPU 内核模块 build/ 中的 .o、.ko、.cmd 等生成文件
# make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-kmd \
#   KDIR=/home/yzy/work/gpgpu/linux-7.2/build clean

# # 清理 build/tests 中的测试程序可执行文件
# make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-kmd/tests clean
