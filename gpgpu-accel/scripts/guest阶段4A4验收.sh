#!/bin/sh
# 单设备 ABI 1.2：先验缺页闭环，再跑主动 userptr 和正式 BO 算子兼容测试。
set -eu
ulimit -c 0
mount -t debugfs none /sys/kernel/debug 2>/dev/null || true
modprobe gpu-sched sched_policy=0
modprobe gpgpu_accel
pci=0000:00:04.0
root=/sys/kernel/debug/accel/$pci/gpgpu
node=/dev/accel/accel0

/usr/bin/gpgpu-stage3a-layout
# QUERY 自身必须成功，并明确报告 ABI 1.2，避免误把 ABI 1.1 主动准备算作缺页验收。
query=$(/usr/bin/gpgpu-stage3a-query "$node")
printf '%s\n' "$query"
case "$query" in
    *' ABI=1.2 '*) ;;
    *) echo '4A4 要求设备 ABI 1.2' >&2; exit 1 ;;
esac
echo '4A4_ABI=1.2 PASS'
# sysfs 列出实际申请的 MSI-X 向量；第 3 号缺页向量要求总共四路。
vectors=0
for irq in /sys/bus/pci/devices/$pci/msi_irqs/*; do
    test -f "$irq"
    test "$(cat "$irq")" = msix
    vectors=$((vectors + 1))
done
test "$vectors" = 4
echo '4A4_MSIX=4 PASS'

# 程序输出 4A4_TOTAL=21 PASS 和中文缺页终标记，host 同时核验全部用例。
# 第三位置保留 control 参数，第四位置才是 fault_poll_only 的 sysfs 路径。
/usr/bin/gpgpu-userptr-fault-test "$node" "$root/stats" "$root/control" \
    /sys/module/gpgpu_accel/parameters/fault_poll_only
# 四次 smoke 分别验证缺页后、主动 COPY 后、重新绑定后和模块重载后的算子路径。
/usr/bin/gpgpu-stage3e-smoke
/usr/bin/gpgpu-userptr-test "$node" "$root/stats" "$root/control"
/usr/bin/gpgpu-stage3e-smoke
# 保留 4A3 的 reset/unbind 生命周期与重新绑定后的普通 BO 计算门禁。
/usr/bin/gpgpu-userptr-test "$node" "$root/stats" "$root/control" reset
/usr/bin/gpgpu-userptr-test "$node" "$root/stats" "$root/control" unbind
echo "$pci" > /sys/bus/pci/drivers/gpgpu_accel/bind
/usr/bin/gpgpu-stage3e-smoke
sleep 1
cat "$root/stats"
for key in userptr_ranges userptr_pins userptr_dma_maps; do
    test "$(awk -v key="$key" '$1==key {print $2}' "$root/stats")" = 0
done
# 模块卸载/重载成功后仍要运行计算，最后才允许打印 guest 总成功标记。
rmmod gpgpu_accel
modprobe gpgpu_accel
/usr/bin/gpgpu-stage3e-smoke
echo '阶段 4A4 guest 自动验收通过'
