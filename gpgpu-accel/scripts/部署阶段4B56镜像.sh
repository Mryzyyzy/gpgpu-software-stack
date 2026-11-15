#!/usr/bin/env bash
# host：沿用实际DEVICE_PRIVATE内核；模块/镜像独立，不覆盖B0/B12冻结输入。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; else suffix=; fi
OUT=${OUT:-/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4b0$suffix}
BUILD_DIR=${BUILD_DIR:-"$ACCEL/build/4b56-current$suffix-module"}
IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4b56-current$suffix.ext2"}
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}
for old in "$ACCEL"/build/rootfs-stage4b12{,-debug}.ext2; do
    if [[ $(realpath -m "$IMAGE") == $(realpath -m "$old") ]] || [[ -e $IMAGE && -e $old && $IMAGE -ef $old ]]; then
        echo "禁止覆盖4B12历史镜像: $old" >&2; exit 1
    fi
done
# 内核准备脚本曾复制过UAPI；仅增量部署时也必须刷新这份安装源。
# 模块/应用仍编译仓库正本，headers_install/selftest不能继续发布旧bit定义。
install -m 0644 "$STACK/include/uapi/drm/gpgpu_accel.h" "$KERNEL/include/uapi/drm/gpgpu_accel.h"
cmp "$STACK/include/uapi/drm/gpgpu_accel.h" "$KERNEL/include/uapi/drm/gpgpu_accel.h"
OUT="$OUT" BUILD_DIR="$BUILD_DIR" IMAGE="$IMAGE" bash "$ACCEL/scripts/部署阶段4B34镜像.sh"
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread -I"$STACK/include/uapi" \
    "$ACCEL/tests/gpgpu-policy-test.c" -o "$ACCEL/build/gpgpu-policy-test"
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread -I"$STACK/include/uapi" \
    "$ACCEL/tests/gpgpu-private-compute-test.c" -o "$ACCEL/build/gpgpu-private-compute-test"
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
    -I"$STACK/include/uapi" -I"$STACK/gpgpu-runtime/include" \
    "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$ACCEL/tests/gpgpu-private-review-test.c" \
    -o "$ACCEL/build/gpgpu-private-review-test"
TMP=$(mktemp -d /tmp/gpgpu-4b56.XXXXXX)
trap 'rm -rf "$TMP"' EXIT
put() {
    debugfs -w -R "rm $2" "$IMAGE" >/dev/null 2>&1 || true
    debugfs -w -R "write $1 $2" "$IMAGE" >/dev/null 2>&1
    rm -f "$TMP/check"
    debugfs -R "dump $2 $TMP/check" "$IMAGE" >/dev/null 2>&1
    cmp "$1" "$TMP/check"
}
put "$ACCEL/build/gpgpu-private-review-test" /usr/bin/gpgpu-private-review-test
put "$ACCEL/build/gpgpu-private-compute-test" /usr/bin/gpgpu-private-compute-test
put "$ACCEL/build/gpgpu-managed-test" /usr/bin/gpgpu-managed-test
put "$ACCEL/scripts/guest阶段4B56验收.sh" /usr/bin/gpgpu-stage4b56-guest
sha256sum "$IMAGE" "$BUILD_DIR/gpgpu_accel.ko"
