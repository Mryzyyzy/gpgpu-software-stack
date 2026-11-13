#!/usr/bin/env bash
# 只在独立输出目录合并配置；不覆盖普通build的.config，也不使用已有3F镜像。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
OUT=${OUT:-"$KERNEL/build-gpgpu-4a3"}
BASE_CONFIG=${BASE_CONFIG:-"$KERNEL/build/.config"}
if [[ $(realpath -m "$OUT") == $(realpath "$KERNEL/build") ]]; then
    echo '4A3必须使用独立内核输出目录' >&2
    exit 1
fi
mkdir -p "$OUT"
if [[ ! -f $OUT/.config ]]; then
    cp "$BASE_CONFIG" "$OUT/.config"
fi
# 复用已经有负向测试的集成检查：拒绝半套Kconfig/Kbuild和错误源码链接，
# 同时把最新公共UAPI同步到Linux导出头。OUT显式传入独立目录，故不会
# 回头修改普通build/.config；不能只编译新驱动却把Linux导出头留在旧版本。
KERNEL="$KERNEL" OUT="$OUT" bash "$ACCEL/scripts/准备阶段3A内核.sh"
KCONFIG_CONFIG="$OUT/.config" bash "$KERNEL/scripts/kconfig/merge_config.sh" \
    -m -O "$OUT" "$OUT/.config" "$ACCEL/configs/stage4a3.config"
make -C "$KERNEL" O="$OUT" olddefconfig
for option in HMM_MIRROR MMU_NOTIFIER; do
    rg -q "^CONFIG_${option}=y$" "$OUT/.config"
done
make -C "$KERNEL" O="$OUT" -j"${JOBS:-8}" bzImage modules
