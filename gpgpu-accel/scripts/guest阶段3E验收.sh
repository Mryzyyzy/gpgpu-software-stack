#!/bin/sh
set -eu
ulimit -c 0
# 正式测试不启用特权 TEST_JOB；负向 kernel 会引擎 reset，随后用新 file 验证恢复。
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel
/usr/bin/gpgpu-stage3a-layout
/usr/bin/gpgpu-stage3a-query /dev/accel/accel0
/usr/bin/gpgpu-stage3e-vm-test /dev/accel/accel0 /dev/accel/accel1
/usr/bin/gpgpu-stage3e-smoke
# 多个应用进程各有独立 GPUVA，同一串行硬件 engine 在 job 边界切换 context。
GPGPU_DEVICE=/dev/accel/accel0 /usr/bin/gpgpu-stage3e-smoke &
first=$!
GPGPU_DEVICE=/dev/accel/accel0 /usr/bin/gpgpu-stage3e-smoke &
second=$!
wait "$first"
wait "$second"
sleep 1
# 正式file退出后再显式启用旧3C验收入口，验证context销毁没有把全局ring留在STOP。
echo 1 > /sys/module/gpgpu_accel/parameters/enable_test_submit
/usr/bin/gpgpu-stage3c-sched-test /dev/accel/accel0 /dev/accel/accel1 /dev/accel/accel2
echo 0 > /sys/module/gpgpu_accel/parameters/enable_test_submit
# 不重载驱动直接返回正式GPUVA，再验证一次新旧地址模式隔离。
/usr/bin/gpgpu-stage3e-smoke
sleep 1
rmmod gpgpu_accel
modprobe gpgpu_accel
/usr/bin/gpgpu-stage3e-smoke
echo "阶段 3E guest 自动验收通过"
