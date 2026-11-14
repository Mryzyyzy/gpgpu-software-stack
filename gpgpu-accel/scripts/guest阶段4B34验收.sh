#!/bin/sh
# guest：小真实配额制造压力；新能力显式开启，之后关闭策略重跑全部旧门禁。
set -eu
ulimit -c 0
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel private_migrate=1 migration_pages=64 migration_lru=1
/usr/bin/gpgpu-policy-test
# 最后引用释放work可能刚结束；有界重试卸载，不用强制rmmod绕过引用保护。
unload() {
    for n in $(seq 1 100); do
        if rmmod gpgpu_accel 2>/dev/null; then return; fi
        sleep 0.01
    done
    echo '4B34 unload failed' >&2; exit 1
}
unload
for n in 1 2 3; do
    modprobe gpgpu_accel private_migrate=1 migration_pages=64 migration_lru=1
    /usr/bin/gpgpu-policy-test --reload-check
    unload
done
echo '4B34_RELOAD=3 PASS'
sh /usr/bin/gpgpu-stage4b12-guest
echo 'GPGPU_4B12_RESULT=0'
echo '阶段 4B34 guest 自动验收通过'
