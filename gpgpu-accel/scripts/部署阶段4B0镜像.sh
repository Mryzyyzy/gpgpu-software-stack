#!/usr/bin/env bash
# host：单页spike与旧4A完整门禁使用新的独立镜像，先构建匹配内核的树外模块。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; else suffix=; fi
OUT=${OUT:-"$KERNEL/build-gpgpu-4b0$suffix"}
BUILD_DIR=${BUILD_DIR:-"$ACCEL/build/4b0$suffix-module"}
IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4b0$suffix.ext2"}
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}
# 4A6是已有冻结验收输入，不能借调用底层部署入口覆盖它。
for old in "$ACCEL"/build/rootfs-stage4a6{,-debug}.ext2; do
    if [[ $(realpath -m "$IMAGE") == $(realpath -m "$old") ]] || [[ -e $IMAGE && -e $old && $IMAGE -ef $old ]]; then
        echo "禁止覆盖历史4A6镜像: $old" >&2; exit 1
    fi
done
for flag in DEVICE_PRIVATE ZONE_DEVICE DEVICE_MIGRATION; do rg -q "^CONFIG_$flag=y$" "$OUT/.config"; done
OUT="$OUT" BUILD_DIR="$BUILD_DIR" IMAGE="$IMAGE" bash "$ACCEL/scripts/部署阶段4A6镜像.sh"
"$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$STACK/include/uapi" \
    "$ACCEL/tests/gpgpu-private-test.c" -o "$ACCEL/build/gpgpu-private-test"
# 使用真实内核selftest源码，独立输出目录；不改写上游测试来适配本实验。
make -C "$KERNEL" O="$OUT" headers_install INSTALL_HDR_PATH="$ACCEL/build/4b0-headers"
mkdir -p "$ACCEL/build/4b0-selftests"
make -C "$KERNEL/tools/testing/selftests/mm" OUTPUT="$ACCEL/build/4b0-selftests" CC="$CROSS" \
    KHDR_INCLUDES="-I$ACCEL/build/4b0-headers/include" "$ACCEL/build/4b0-selftests/hmm-tests"
TMP=$(mktemp -d /tmp/gpgpu-4b0.XXXXXX)
trap 'rm -rf "$TMP"' EXIT
put() {
    debugfs -w -R "rm $2" "$IMAGE" >/dev/null 2>&1 || true
    debugfs -w -R "write $1 $2" "$IMAGE" >/dev/null 2>&1
    rm -f "$TMP/check"
    debugfs -R "dump $2 $TMP/check" "$IMAGE" >/dev/null 2>&1
    cmp "$1" "$TMP/check"
}
put "$ACCEL/build/gpgpu-private-test" /usr/bin/gpgpu-private-test
put "$ACCEL/build/4b0-selftests/hmm-tests" /usr/bin/hmm-tests
# selftest独立insmod，不改变已有模块依赖数据库；该模块依赖仅为内核核心。
test -z "$(modinfo -F depends "$OUT/lib/test_hmm.ko")"
put "$OUT/lib/test_hmm.ko" /test_hmm.ko
put "$ACCEL/scripts/guest阶段4B0验收.sh" /usr/bin/gpgpu-stage4b0-guest
sha256sum "$IMAGE" "$OUT/arch/x86/boot/bzImage" "$BUILD_DIR/gpgpu_accel.ko"
