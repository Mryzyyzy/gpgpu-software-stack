#!/bin/sh
# guest：加载的是本轮新模块；原故障/失效路径必须继续通过，而非复用历史PASS。
set -eu
root=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
/gpgpu-runtime-regression
/gpgpu-userptr-fault-test /dev/accel/accel0 "$root/stats" "$root/control" /sys/module/gpgpu_accel/parameters/fault_poll_only
/gpgpu-userptr-race-test /dev/accel/accel0 "$root/stats" "$root/control"
/gpgpu-managed-lifecycle-test
/gpgpu-private-compute-test
/gpgpu-userptr-test /dev/accel/accel0 "$root/stats" "$root/control"
/gpgpu-runtime-regression
echo '5B56_REGRESSION_TOTAL=PASS'
