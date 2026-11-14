#!/usr/bin/env bash
# host：独立4B0正常/诊断内核，不覆盖4A已冻结配置和产物。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then
    OUT=${OUT:-"$KERNEL/build-gpgpu-4b0-debug"}
    BASE=${BASE:-"$KERNEL/build-gpgpu-4a5-debug/.config"}
    suffix=-gpgpu-4b0-debug
else
    OUT=${OUT:-"$KERNEL/build-gpgpu-4b0"}
    BASE=${BASE:-"$KERNEL/build-gpgpu-4a3/.config"}
    suffix=-gpgpu-4b0
fi
for old in "$KERNEL/build" "$KERNEL/build-gpgpu-4a3" "$KERNEL/build-gpgpu-4a5-debug"; do
    [[ $(realpath -m "$OUT") != $(realpath -m "$old") ]] || { echo '禁止覆盖历史内核' >&2; exit 1; }
done
mkdir -p "$OUT"
[[ -f $OUT/.config ]] || cp "$BASE" "$OUT/.config"
KERNEL="$KERNEL" OUT="$OUT" bash "$ACCEL/scripts/准备阶段3A内核.sh"
KCONFIG_CONFIG="$OUT/.config" bash "$KERNEL/scripts/kconfig/merge_config.sh" \
    -m -O "$OUT" "$OUT/.config" "$ACCEL/configs/stage4b0.config"
"$KERNEL/scripts/config" --file "$OUT/.config" --set-str LOCALVERSION "$suffix"
make -C "$KERNEL" O="$OUT" olddefconfig
for flag in ZONE_DEVICE DEVICE_PRIVATE DEVICE_MIGRATION MEMORY_HOTREMOVE HMM_MIRROR; do
    rg -q "^CONFIG_${flag}=y$" "$OUT/.config"
done
rg -q '^CONFIG_TEST_HMM=m$' "$OUT/.config"
make -C "$KERNEL" O="$OUT" -j"${JOBS:-4}" bzImage modules
