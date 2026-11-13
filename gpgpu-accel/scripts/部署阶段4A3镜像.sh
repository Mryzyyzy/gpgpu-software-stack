#!/usr/bin/env bash
# 复用3E的受控模块依赖部署，但输出独立4A3镜像，绝不打开已有3F镜像。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
OUT=${OUT:-/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3}
IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4a3.ext2"}
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}
rg -q '^CONFIG_HMM_MIRROR=y$' "$OUT/.config"
OUT="$OUT" IMAGE="$IMAGE" PHASE=3e bash "$ACCEL/scripts/部署阶段3A镜像.sh"
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
    -I"$STACK/include/uapi" "$ACCEL/tests/gpgpu-userptr-test.c" -o "$ACCEL/build/gpgpu-userptr-test"
# debugfs write不覆盖，写后dump逐字节核对，避免只凭工具exit码假称部署成功。
TMP=$(mktemp -d "$ACCEL/build/deploy4a3.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
put() {
    debugfs -w -R "rm $2" "$IMAGE" >/dev/null 2>&1 || true
    debugfs -w -R "write $1 $2" "$IMAGE" >/dev/null 2>&1
    debugfs -R "dump $2 $TMP/verify" "$IMAGE" >/dev/null 2>&1
    cmp "$1" "$TMP/verify"
}
put "$ACCEL/build/gpgpu-userptr-test" /usr/bin/gpgpu-userptr-test
put "$ACCEL/scripts/guest阶段4A3验收.sh" /usr/bin/gpgpu-stage4a3-guest
sha256sum "$IMAGE" "$OUT/arch/x86/boot/bzImage"
