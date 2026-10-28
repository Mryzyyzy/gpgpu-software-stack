#!/usr/bin/env bash
set -euo pipefail

STACK=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
ACCEL="$STACK/gpgpu-accel"
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
OUT=${OUT:-"$KERNEL/build"}
PATCH="$ACCEL/kernel-integration/0001-gpgpu-accel-kbuild.patch"

# 只在未集成时打补丁；遇到人工改过的树，失败退出而不强行覆盖。
if ! grep -q 'source "drivers/accel/gpgpu/Kconfig"' "$KERNEL/drivers/accel/Kconfig"; then
    patch --batch --forward -p1 -d "$KERNEL" < "$PATCH"
fi
if [[ ! -e "$KERNEL/drivers/accel/gpgpu" ]]; then
    ln -s "$ACCEL" "$KERNEL/drivers/accel/gpgpu"
fi
if [[ ! -L "$KERNEL/drivers/accel/gpgpu" ]]; then
    echo "drivers/accel/gpgpu 已存在且非本脚本链接，请人工检查" >&2
    exit 1
fi
install -m 0644 "$STACK/include/uapi/drm/gpgpu_accel.h" \
    "$KERNEL/include/uapi/drm/gpgpu_accel.h"

if [[ ! -f "$OUT/.config" ]]; then
    echo "缺少 $OUT/.config；请先准备阶段2内核配置" >&2
    exit 1
fi
if [[ ! -f "$OUT/.config.before-stage3a" ]]; then
    cp "$OUT/.config" "$OUT/.config.before-stage3a"
fi
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$OUT" \
    "$OUT/.config" "$ACCEL/configs/stage3a.config"
make -C "$KERNEL" O="$OUT" olddefconfig

# DRM_SCHED/GPUVM/EXEC 在 Linux 7.2 中是无菜单的 tristate；
# 由 GPGPU=m 选中后实际落成 m，不能用 fragment 强行把它们设成 y。
for entry in CONFIG_DRM=y CONFIG_DRM_ACCEL=y CONFIG_DRM_ACCEL_GPGPU=m \
    CONFIG_DRM_SCHED=m CONFIG_DRM_GPUVM=m CONFIG_DRM_EXEC=m \
    CONFIG_DRM_GEM_SHMEM_HELPER=y CONFIG_DMA_SHARED_BUFFER=y \
    CONFIG_SYNC_FILE=y CONFIG_MMU_NOTIFIER=y CONFIG_PCI_MSI=y \
    CONFIG_MODULES=y CONFIG_DEVTMPFS=y CONFIG_DEVTMPFS_MOUNT=y; do
    if ! grep -qx "$entry" "$OUT/.config"; then
        echo "配置没有生效: $entry" >&2
        exit 1
    fi
done
echo "阶段3A内核配置已合并，原配置备份在 $OUT/.config.before-stage3a"
