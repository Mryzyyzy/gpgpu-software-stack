#!/usr/bin/env bash
# 宿主执行：复用旧依赖部署到新的4A6镜像，绝不覆盖4A5已验收证据。
# 普通/诊断内核与模块成对；debugfs写入后逐字节dump/cmp，防止路径错仍假通过。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then
    OUT=${OUT:-/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a5-debug}
    BUILD_DIR=${BUILD_DIR:-"$ACCEL/build/4a6-debug-module"}
    IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4a6-debug.ext2"}
else
    OUT=${OUT:-/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3}
    BUILD_DIR=${BUILD_DIR:-"$ACCEL/build/4a6-module"}
    IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4a6.ext2"}
fi
# 部署总是先增量构建，避免修改源码后误把旧.ko复制进新镜像。
make -C "$ACCEL" KDIR="$OUT" BUILD_DIR="$BUILD_DIR" W=1 -j"${JOBS:-4}"
for old in "$ACCEL"/build/rootfs-stage4a{3,4,5}{,-debug}.ext2; do
    if [[ $(realpath -m "$IMAGE") == $(realpath -m "$old") ]] || [[ -e $IMAGE && -e $old && $IMAGE -ef $old ]]; then
        echo "不能覆盖已验收历史镜像: $old" >&2; exit 1
    fi
done
OUT="$OUT" BUILD_DIR="$BUILD_DIR" IMAGE="$IMAGE" bash "$ACCEL/scripts/部署阶段4A5镜像.sh"
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
    -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
    "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$STACK/gpgpu-runtime/tests/gpgpu-managed-test.c" \
    -o "$ACCEL/build/gpgpu-managed-test"
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$STACK/include/uapi" \
    "$ACCEL/tests/gpgpu-managed-lifecycle-test.c" -o "$ACCEL/build/gpgpu-managed-lifecycle-test"
TMP=$(mktemp -d /tmp/gpgpu-deploy4a6.XXXXXX)
trap 'rm -rf "$TMP"' EXIT
put() {
    debugfs -w -R "rm $2" "$IMAGE" >/dev/null 2>&1 || true
    debugfs -w -R "write $1 $2" "$IMAGE" >/dev/null 2>&1
    rm -f "$TMP/verify"
    debugfs -R "dump $2 $TMP/verify" "$IMAGE" >/dev/null 2>&1
    cmp "$1" "$TMP/verify"
}
put "$ACCEL/build/gpgpu-managed-lifecycle-test" /usr/bin/gpgpu-managed-lifecycle-test
put "$ACCEL/build/gpgpu-managed-test" /usr/bin/gpgpu-managed-test
put "$ACCEL/scripts/guest阶段4A6验收.sh" /usr/bin/gpgpu-stage4a6-guest
sha256sum "$IMAGE" "$OUT/arch/x86/boot/bzImage"
