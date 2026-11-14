#!/bin/sh
# guest执行：先managed真算子，再普通内核性能A/B，最后完整重跑4A5/4A4/4A3。
# 诊断内核只验正确性，不把KASAN/lockdep成本混进性能结论。
set -eu
ulimit -c 0
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel
/usr/bin/gpgpu-managed-test
case "$(uname -r)" in
    *-gpgpu-4a5-debug*|*-gpgpu-4b0-debug*) echo '4A6_PERF_MODE=diagnostic-skip' ;;
    *)
        for cow in 0 1; do
            echo "$cow" > /sys/module/gpgpu_accel/parameters/userptr_l2_cow
            echo "4A6_COW_BEGIN=$cow"
            /usr/bin/gpgpu-managed-test perf
            echo "4A6_COW_END=$cow"
        done
        echo 0 > /sys/module/gpgpu_accel/parameters/userptr_l2_cow
        echo '4A6_PERF_MODE=normal' ;;
esac
/usr/bin/gpgpu-managed-lifecycle-test
sh /usr/bin/gpgpu-stage4a5-guest
echo 'GPGPU_4A5_RESULT=0'
echo '阶段 4A6 guest 自动验收通过'
