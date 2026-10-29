#!/usr/bin/env bash
# 单独O=目录，不修改正常验收/性能内核的配置和产物。
set -euo pipefail
STACK=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
BASE=${BASE:-"$KERNEL/build"}
OUT=${OUT:-"$KERNEL/build-gpgpu-debug"}
test "$(realpath -m "$OUT")" != "$(realpath "$BASE")"
mkdir -p "$OUT"
if [[ ! -f $OUT/.config ]]; then cp "$BASE/.config" "$OUT/.config"; fi
"$KERNEL/scripts/kconfig/merge_config.sh" -m -O "$OUT" "$OUT/.config" \
    "$STACK/gpgpu-accel/configs/stage3f-debug.config"
make -C "$KERNEL" O="$OUT" olddefconfig
for entry in CONFIG_KASAN=y CONFIG_PROVE_LOCKING=y CONFIG_DEBUG_LOCK_ALLOC=y; do
    grep -qx "$entry" "$OUT/.config" || { echo "配置未生效: $entry" >&2; exit 1; }
done
echo "调试配置已准备: $OUT；随后执行 make -C $KERNEL O=$OUT -j4 bzImage modules"
