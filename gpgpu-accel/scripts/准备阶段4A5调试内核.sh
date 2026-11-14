#!/usr/bin/env bash
# 独立诊断输出目录，保留4A3正常内核与历史3F内核的配置/产物。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
OUT=${OUT:-"$KERNEL/build-gpgpu-4a5-debug"}
BASE_CONFIG=${BASE_CONFIG:-"$KERNEL/build-gpgpu-4a3/.config"}
test "$(realpath -m "$OUT")" != "$(realpath "$KERNEL/build-gpgpu-4a3")"
test "$(realpath -m "$OUT")" != "$(realpath "$KERNEL/build-gpgpu-debug")"
mkdir -p "$OUT"
if [[ ! -f $OUT/.config ]]; then cp "$BASE_CONFIG" "$OUT/.config"; fi
# 复用已有集成检查，拒绝半套Kconfig/Kbuild，并同步正本UAPI导出头。
KERNEL="$KERNEL" OUT="$OUT" bash "$ACCEL/scripts/准备阶段3A内核.sh"
KCONFIG_CONFIG="$OUT/.config" bash "$KERNEL/scripts/kconfig/merge_config.sh" \
    -m -O "$OUT" "$OUT/.config" "$ACCEL/configs/stage4a3.config" \
    "$ACCEL/configs/stage4a5-debug.config"
make -C "$KERNEL" O="$OUT" olddefconfig
for option in HMM_MIRROR MMU_NOTIFIER KASAN PROVE_LOCKING DEBUG_ATOMIC_SLEEP; do
    rg -q "^CONFIG_${option}=y$" "$OUT/.config"
done
make -C "$KERNEL" O="$OUT" -j"${JOBS:-4}" bzImage modules
