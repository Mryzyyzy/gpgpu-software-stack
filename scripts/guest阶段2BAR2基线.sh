#!/bin/sh
# 在独立 QEMU guest 中记录当前 IO-backed BAR2 的可复现基线。
set -eu

# debugfs 必须在 insmod 前挂载，否则驱动不会在运行中自动补建观察目录。
mkdir -p /sys/kernel/debug
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
insmod /gpgpu.ko
echo '=== 阶段 2 BAR2 IO-backed 基线 ==='
/gpgpu-bar2-bench
echo '=== 基线后的驱动统计 ==='
cat /sys/kernel/debug/gpgpu0/stats
poweroff -f
