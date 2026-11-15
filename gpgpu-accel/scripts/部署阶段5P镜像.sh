#!/usr/bin/env bash
# host：每种内核使用独立模块/镜像，保留4B历史验收输入。重复部署明确覆盖5P工作副本。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
WORK=$(dirname "$STACK")
suffix=
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; fi
OUT="$WORK/linux-7.2/build-gpgpu-4b0$suffix"
DEST="$ACCEL/build/5p"
CC="$WORK/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"
mkdir -p "$DEST"
# W=1模块构建只使用外部MO目录，不在源码目录生成.cmd/.o。
make -C "$ACCEL" KDIR="$OUT" BUILD_DIR="$DEST/module$suffix" W=1 -j4
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
  -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
  "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$ACCEL/tests/gpgpu-vram-test.c" \
  -o "$DEST/gpgpu-vram-test"
# 先新建文件再原子替换，避免中途失败留下半个镜像；运行前仍用snapshot保护写入。
cp --reflink=auto "$ACCEL/build/rootfs-stage4b56$suffix.ext2" "$DEST/rootfs$suffix.ext2.new"
put() {
  debugfs -w -R "rm $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1 || true
  debugfs -w -R "write $1 $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
  local check
  check=$(mktemp /tmp/gpgpu-5p-check.XXXXXX)
  debugfs -R "dump $2 $check" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
  cmp "$1" "$check"
  rm -f "$check"
}
put "$DEST/module$suffix/gpgpu_accel.ko" /gpgpu_accel.ko
put "$DEST/gpgpu-vram-test" /gpgpu-vram-test
mv "$DEST/rootfs$suffix.ext2.new" "$DEST/rootfs$suffix.ext2"
sha256sum "$DEST/rootfs$suffix.ext2" "$DEST/module$suffix/gpgpu_accel.ko"
