#!/bin/sh
# guest：PRIVATE预取与真实GPU按需迁入，随后关闭新模式跑全部旧门禁。
set -eu
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel private_migrate=1 migration_pages=64 migration_lru=1
/usr/bin/gpgpu-managed-test private
/usr/bin/gpgpu-managed-test demand
/usr/bin/gpgpu-private-compute-test
case "$(uname -r)" in
    *-gpgpu-4b0-debug*) echo '4B56_PERF_MODE=diagnostic-skip' ;;
    *) /usr/bin/gpgpu-managed-test migration-perf; echo '4B56_PERF_MODE=normal' ;;
esac
rmmod gpgpu_accel
sh /usr/bin/gpgpu-stage4b34-guest
echo 'GPGPU_4B34_RESULT=0'
echo '阶段 4B56 guest 自动验收通过'
