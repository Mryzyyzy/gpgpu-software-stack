#!/bin/sh
# guest：新批量路径与旧单页/4A依次切换，不能用新模式掩盖旧入口回退。
set -eu
ulimit -c 0
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
# 显式8MiB池；不同时打开private_spike，默认加载仍不开放迁移。
modprobe gpgpu_accel private_migrate=1 migration_pages=2048
/usr/bin/gpgpu-migrate-test
rmmod gpgpu_accel
# 旧脚本包含14项单页、3项上游HMM以及完整4A门禁，必须真实重跑。
sh /usr/bin/gpgpu-stage4b0-guest
echo 'GPGPU_4B0_RESULT=0'
echo '阶段 4B12 guest 自动验收通过'
