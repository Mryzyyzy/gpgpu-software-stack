#!/bin/sh
# 独立4A3 guest，仅ABI1.1主动准备；没有fault worker/replay能力声明。
set -eu
ulimit -c 0
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel
root=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
/usr/bin/gpgpu-stage3a-layout
/usr/bin/gpgpu-stage3a-query /dev/accel/accel0
/usr/bin/gpgpu-userptr-test /dev/accel/accel0 "$root/stats" "$root/control"
# 已撤销userptr context后，立即运行已有正式三算子验证普通计算路径。
/usr/bin/gpgpu-stage3e-smoke
/usr/bin/gpgpu-userptr-test /dev/accel/accel0 "$root/stats" "$root/control" reset
/usr/bin/gpgpu-userptr-test /dev/accel/accel0 "$root/stats" "$root/control" unbind
# unbind测试关闭旧fd后再bind，不复用旧context；检查新绑定仍能执行普通算子。
echo 0000:00:04.0 > /sys/bus/pci/drivers/gpgpu_accel/bind
/usr/bin/gpgpu-stage3e-smoke
sleep 1
cat "$root/stats"
for key in userptr_ranges userptr_pins userptr_dma_maps; do
    test "$(awk -v key="$key" '$1==key {print $2}' "$root/stats")" = 0
done
rmmod gpgpu_accel
modprobe gpgpu_accel
/usr/bin/gpgpu-stage3e-smoke
echo "阶段 4A3 guest 自动验收通过"
