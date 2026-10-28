#!/bin/sh
set -eu
ulimit -c 0
# 默认禁用特权验收 ioctl；这里显式打开，不代表普通用户已拥有 GPUVA 计算入口。
# Linux 7.2 的 gpu-sched 默认 FIFO；实验选择标准 RR 策略，避免 A 的 backlog 饿住 B。
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel enable_test_submit=1
set -- /dev/accel/accel*
test "$#" -eq 3
/usr/bin/gpgpu-stage3a-layout
/usr/bin/gpgpu-stage3a-query "$1"
/usr/bin/gpgpu-stage3c-sched-test "$1" "$2" "$3"
# 调度提交完成后再回归 3B，覆盖 remove/reprobe、PRIME/VMA 的已有边界。
/usr/bin/gpgpu-stage3b-bo-test "$1" "$2" "$3"
sleep 1
rmmod gpgpu_accel
modprobe gpgpu_accel enable_test_submit=1
/usr/bin/gpgpu-stage3c-sched-test "$1" "$2" "$3"
echo "阶段 3C guest 自动验收通过"
