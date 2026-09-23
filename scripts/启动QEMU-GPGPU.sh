#!/usr/bin/env bash
# 启动带自定义 GPGPU PCIe 设备的 x86_64 QEMU guest。
# 此脚本只负责启动；模块和测试程序请先通过“部署阶段2A测试模块.sh”写入 rootfs。
set -euo pipefail

workspace=$(CDPATH= cd -- "$(dirname -- "$0")/../.." && pwd)

# 支持通过环境变量替换默认路径，便于以后保留多份内核或 rootfs 做实验对比。
qemu_bin="${QEMU_BIN:-$workspace/qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64}"
kernel="${KERNEL:-$workspace/linux-7.2/build/arch/x86/boot/bzImage}"
rootfs="${ROOTFS:-$workspace/buildroot-2025.02/output/images/rootfs.ext2}"
memory="${QEMU_MEMORY:-2G}"
cpus="${QEMU_SMP:-2}"

for required in "$qemu_bin" "$kernel" "$rootfs"; do
    if [ ! -e "$required" ]; then
        printf '启动失败：找不到必需文件 %s\n' "$required" >&2
        exit 1
    fi
done

# 同一 ext2 镜像只能由一个 QEMU 以读写方式使用；提前说明会比 QEMU 的 lock 报错更直观。
if command -v fuser >/dev/null 2>&1 && fuser -s "$rootfs"; then
    printf '启动失败：rootfs 正被其他进程使用。请先关闭已有 QEMU。\n' >&2
    exit 1
fi

# -device gpgpu,addr=04.0 会实例化已经编译进 qemu-system-x86_64 的设备模型，
# 并固定 PCI BDF 为 0000:00:04.0；这一步不等于加载 guest 内的 gpgpu.ko。
exec "$qemu_bin" \
    -M q35 \
    -m "$memory" \
    -smp "$cpus" \
    -nographic \
    -kernel "$kernel" \
    -append "console=ttyS0 root=/dev/vda rw nokaslr" \
    -drive "file=$rootfs,format=raw,if=none,id=rootfs" \
    -device virtio-blk-pci,drive=rootfs \
    -device gpgpu,addr=04.0
