#!/bin/sh
# 先用真实符号确认诊断内核，再跑确定性MM/进程竞争，最后完整回归4A4/4A3。
set -eu
ulimit -c 0
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel
case "$(uname -r)" in
    *-gpgpu-4a5-debug*|*-gpgpu-4b0-debug*)
        grep -q ' kasan_report$' /proc/kallsyms
        grep -q ' lock_acquire$' /proc/kallsyms
        echo '4A5_CONFIG=KASAN_LOCKDEP PASS' ;;
    *) echo '4A5_CONFIG=normal PASS' ;;
esac
root=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
/usr/bin/gpgpu-userptr-race-test /dev/accel/accel0 "$root/stats" "$root/control"
# 子脚本启用set-e；失败时不会再打印0，host同时核对所有逐题标记和内核告警。
sh /usr/bin/gpgpu-stage4a4-guest
echo 'GPGPU_4A4_RESULT=0'
echo '阶段 4A5 guest 自动验收通过'
