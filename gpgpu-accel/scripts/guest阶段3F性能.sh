#!/bin/sh
# 仅普通内核运行。相同guest内逐项切换变量，预热不计样本，校验失败直接停止。
set -eu
mkdir -p /sys/kernel/debug
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
if grep -q 'CONFIG_KASAN=y' /proc/config.gz 2>/dev/null; then exit 1; fi
case "$(uname -r)" in *debug*) echo '调试内核不能作为性能基线'; exit 1;; esac
modprobe gpgpu_accel
stats=/sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats
echo "BENCH_META kernel=$(uname -r) accelerator=tcg smp=2 memory=2G warmup=3 samples=21"
for repeat in 1 2 3; do
    echo "BENCH_REPEAT $repeat"
    for reuse in 0 1; do
        echo "$reuse" > /sys/module/gpgpu_accel/parameters/reuse_vm
        for workers in 1 2 4 8; do
            /usr/bin/gpgpu-perf-accel direct /dev/accel/accel0 "$stats" "$workers" "$reuse"
        done
    done
    echo 1 > /sys/module/gpgpu_accel/parameters/reuse_vm
    /usr/bin/gpgpu-perf-accel accel /dev/accel/accel0 "$stats" 1 1
    /usr/bin/gpgpu-stage3e-smoke --bench
done
cat "$stats"
sleep 1
rmmod gpgpu_accel
insmod /gpgpu-perf-legacy.ko
for repeat in 1 2 3; do
    echo "BENCH_REPEAT $repeat"
    /usr/bin/gpgpu-perf-legacy legacy /dev/gpgpu0 - 1 0
done
rmmod gpgpu
echo "阶段 3P guest 自动验收通过"
