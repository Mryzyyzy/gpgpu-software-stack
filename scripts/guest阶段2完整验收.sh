#!/bin/sh
# 在 Buildroot guest 内自动执行阶段 2 最终回归；供 QEMU 的 init= 参数调用。
set -eu

echo '=== 阶段 2 guest 自动验收开始 ==='

# debugfs 默认未必挂载；驱动功能不依赖它，但本轮要验证观察节点和 tracepoint。
mkdir -p /sys/kernel/debug
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true

# 加载树外模块会创建 /dev/gpgpu0、debugfs 节点和 tracepoint。
insmod /gpgpu.ko

echo '--- UAPI 能力协商 ---'
/gpgpu-info

trace_root=/sys/kernel/debug/tracing
if [ -d "$trace_root/events/gpgpu" ]; then
  # 只启用本驱动事件，随后确认 trace 缓冲区确实记录了提交、完成和 reset。
  echo 1 > "$trace_root/events/gpgpu/enable"
else
  echo '缺少 gpgpu tracepoint 目录' >&2
  exit 1
fi

echo '--- BO、DMA、COMPUTE、同步回归 ---'
/gpgpu-2b-test

echo '--- 单 job doorbell/终态 IRQ 回归 ---'
/gpgpu-terminal-test

echo '--- 多进程、隔离、SIGKILL、close 回归 ---'
/gpgpu-stress-test

echo '--- UMD 算子与 timeout/reset 回归 ---'
/gpgpu-smoke

echo '--- debugfs 快照 ---'
cat /sys/kernel/debug/gpgpu0/ring
cat /sys/kernel/debug/gpgpu0/jobs
cat /sys/kernel/debug/gpgpu0/bos
cat /sys/kernel/debug/gpgpu0/stats
printf 'last_error: '
cat /sys/kernel/debug/gpgpu0/last_error

# 每个 job 都只发布一次 doorbell；并发时 Linux 可合并相邻 MSI-X，不能要求总 IRQ
# 数等于总 job 数。单 job 的一对一关系由上面的 gpgpu-terminal-test 单独验证。
stats=/sys/kernel/debug/gpgpu0/stats
submitted=$(awk '/^submitted_jobs:/ { print $2 }' "$stats")
completed=$(awk '/^completed_jobs:/ { print $2 }' "$stats")
failed=$(awk '/^failed_jobs:/ { print $2 }' "$stats")
doorbells=$(awk '/^doorbells:/ { print $2 }' "$stats")
interrupts=$(awk '/^interrupts:/ { print $2 }' "$stats")
[ "$submitted" -eq "$doorbells" ]
[ "$submitted" -eq $((completed + failed)) ]
[ "$interrupts" -gt 0 ]

echo '--- tracepoint 计数 ---'
grep -c 'gpgpu_submit' "$trace_root/trace"
grep -c 'gpgpu_complete' "$trace_root/trace"
grep -c 'gpgpu_reset' "$trace_root/trace"

# 所有用户 fd 已关闭，此时卸载和再次加载可证明 remove/reprobe 不遗留设备资源。
echo '--- rmmod/insmod 重载 ---'
rmmod gpgpu
insmod /gpgpu.ko
/gpgpu-info

echo '=== 阶段 2 guest 自动验收通过 ==='
# 综合runner需要在关机前采集明确退出码；默认手工行为保持自动关机。
if [ "${GPGPU_NO_POWEROFF:-0}" != 1 ]; then poweroff -f; fi
