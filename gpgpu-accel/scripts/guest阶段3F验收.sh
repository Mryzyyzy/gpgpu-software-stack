#!/bin/sh
# 独立快照guest：真实故障、资源计数、trace和多进程压力，不在日常工作VM运行。
set -eu
ulimit -c 0
mkdir -p /sys/kernel/debug /sys/kernel/tracing
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
mount -t tracefs none /sys/kernel/tracing 2>/dev/null || true
sh /usr/bin/gpgpu-stage3b-guest
sh /usr/bin/gpgpu-stage3e-guest
trace=/sys/kernel/tracing
echo 16384 > "$trace/buffer_size_kb"
echo 1 > "$trace/events/gpgpu_accel/enable"
root=/sys/kernel/debug/accel/0000:00:04.0/gpgpu
test -f "$root/stats"
/usr/bin/gpgpu-runtime-fd-test
/usr/bin/gpgpu-stage3f-lifecycle-test /dev/accel/accel0 "$root"
# 先检查reset事件再跑压力，避免旧事件被环形trace缓冲覆盖。
grep 'gpgpu_accel_event:.*phase=5' "$trace/trace" | tail -n 2
for round in 1 2; do
    pids=""
    for worker in 1 2 3 4 5 6 7 8; do
        /usr/bin/gpgpu-stage3e-smoke &
        pids="$pids $!"
    done
    for pid in $pids; do wait "$pid"; done
done
/usr/bin/gpgpu-stage3f-lifecycle-test /dev/accel/accel0 "$root" --clean
cat "$root/stats"
grep 'gpgpu_accel_event:.*phase=4' "$trace/trace" | tail -n 2
echo 0 > "$trace/events/gpgpu_accel/enable"
# 此用例会卸载tracepoint所属模块，放在trace证据检查之后，保留完成fd跨卸载查询。
/usr/bin/gpgpu-stage3f-lifecycle-test /dev/accel/accel0 "$root" --fence-unload-only
sleep 1
rmmod gpgpu_accel
modprobe gpgpu_accel force_dma32=1
# 计划中的32位回退路径不能只靠看代码：实际核对streaming/coherent mask，
# 再运行上传、GPUVA计算和下载；这里不是在模拟IOMMU或大于4GiB的主机内存。
test "$(cat /sys/bus/pci/devices/0000:00:04.0/dma_mask_bits)" = 32
test "$(cat /sys/bus/pci/devices/0000:00:04.0/consistent_dma_mask_bits)" = 32
/usr/bin/gpgpu-stage3e-smoke
echo '复审 32位streaming/coherent DMA mask与真实算子验证通过'
rmmod gpgpu_accel
modprobe gpgpu_accel
/usr/bin/gpgpu-stage3e-smoke
echo "阶段 3F guest 自动验收通过"
