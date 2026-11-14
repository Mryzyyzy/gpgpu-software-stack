#!/usr/bin/env bash
# 为normal/debug各自产生独立镜像，复用逐字节校验、模块依赖和旧门禁部署。
set -euo pipefail
export TMPDIR=/tmp
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
DIAGNOSTIC=${DIAGNOSTIC:-0}
if [[ $DIAGNOSTIC == 1 ]]; then
    OUT=${OUT:-/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a5-debug}
    BUILD_DIR=${BUILD_DIR:-"$ACCEL/build/4a5-debug-module"}
    IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4a5-debug.ext2"}
    for entry in KASAN PROVE_LOCKING HMM_MIRROR; do rg -q "^CONFIG_$entry=y$" "$OUT/.config"; done
else
    OUT=${OUT:-/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3}
    BUILD_DIR=${BUILD_DIR:-"$ACCEL/build/4a5-module"}
    IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4a5.ext2"}
fi
if [[ $(realpath -m "$IMAGE") == $(realpath -m "$ACCEL/build/rootfs-stage4a4.ext2") ]]; then
    echo "4A5不能覆盖4A4已验收镜像" >&2; exit 1
fi
OUT="$OUT" BUILD_DIR="$BUILD_DIR" IMAGE="$IMAGE" bash "$ACCEL/scripts/部署阶段4A4镜像.sh"
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
    -I"$STACK/include/uapi" "$ACCEL/tests/gpgpu-userptr-race-test.c" -o "$ACCEL/build/gpgpu-userptr-race-test"
TMP=$(mktemp -d /tmp/gpgpu-deploy4a5.XXXXXX)
trap 'rm -rf "$TMP"' EXIT
put() {
    debugfs -w -R "rm $2" "$IMAGE" >/dev/null 2>&1 || true
    debugfs -w -R "write $1 $2" "$IMAGE" >/dev/null 2>&1
    rm -f "$TMP/verify"
    debugfs -R "dump $2 $TMP/verify" "$IMAGE" >/dev/null 2>&1
    cmp "$1" "$TMP/verify"
}
put "$ACCEL/build/gpgpu-userptr-race-test" /usr/bin/gpgpu-userptr-race-test
put "$ACCEL/scripts/guest阶段4A5验收.sh" /usr/bin/gpgpu-stage4a5-guest
# 同一最终模块镜像还可关闭replay，复跑原ABI1.1主动镜像而不改历史4A3镜像。
put "$ACCEL/scripts/guest阶段4A3验收.sh" /usr/bin/gpgpu-stage4a3-guest
sha256sum "$IMAGE" "$OUT/arch/x86/boot/bzImage"
