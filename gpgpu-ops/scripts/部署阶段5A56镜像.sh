#!/usr/bin/env bash
# host：只部署5A-5/6，继承5P工作镜像的内核依赖；不修改历史5P镜像。
set -euo pipefail
OPS=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$OPS")
WORK=$(dirname "$STACK")
ACCEL="$STACK/gpgpu-accel"
suffix=
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; fi
OUT="$WORK/linux-7.2/build-gpgpu-4b0$suffix"
DEST="$ACCEL/build/5a56"
CC="$WORK/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"
mkdir -p "$DEST" "$OPS/build"
python3 "$OPS/tests/build_kernels.py"
python3 "$OPS/tests/build_operators.py"
python3 "$OPS/tests/build_stream.py"
python3 "$OPS/tests/emit_stream_vectors.py"
python3 "$OPS/tests/emit_operator_vectors.py"
make -C "$ACCEL" KDIR="$OUT" BUILD_DIR="$DEST/module$suffix" W=1 -j4
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
  -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
  "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$OPS/operators.c" "$OPS/tests/guest-operators.c" \
  -lm -o "$DEST/gpgpu-operators-test$suffix"
# 新阶段stream测试链接actual runtime/session/codec/tiler，不使用host mock。
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
  -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
  "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$OPS/operators.c" "$OPS/quantize.c" \
  "$OPS/stream.c" "$OPS/chains.c" "$OPS/tests/guest-stream.c" \
  -lm -o "$DEST/gpgpu-stream-test$suffix"
# 在本阶段目录构建旧9项契约回归，不覆写5A1冻结二进制。
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
  -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
  "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$OPS/tests/guest-contract.c" \
  -o "$DEST/gpgpu-contract-test$suffix"
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
  -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
  "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$OPS/tests/guest-compute.c" \
  -lm -o "$DEST/gpgpu-compute-test$suffix"
# 复制新文件再写入、读取比对，避免把debugfs退出码误当成文件已正确写入。
cp --reflink=auto "$ACCEL/build/5p/rootfs$suffix.ext2" "$DEST/rootfs$suffix.ext2.new"
put() {
  debugfs -w -R "rm $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1 || true
  debugfs -w -R "write $1 $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
  local check
  check=$(mktemp /tmp/gpgpu-5a56-check.XXXXXX)
  debugfs -R "dump $2 $check" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
  cmp "$1" "$check"
  rm -f "$check"
}
put "$DEST/module$suffix/gpgpu_accel.ko" /gpgpu_accel.ko
put "$DEST/gpgpu-operators-test$suffix" /gpgpu-operators-test
put "$DEST/gpgpu-stream-test$suffix" /gpgpu-stream-test
put "$OPS/build/stream-vectors.bin" /gpgpu-stream-vectors.bin
put "$OPS/build/operator-vectors.bin" /gpgpu-operator-vectors.bin
put "$DEST/gpgpu-contract-test$suffix" /gpgpu-contract-test
put "$DEST/gpgpu-compute-test$suffix" /gpgpu-compute-test
put "$OPS/build/rv32/math.bin" /gpgpu-math.bin
mv "$DEST/rootfs$suffix.ext2.new" "$DEST/rootfs$suffix.ext2"
sha256sum "$DEST/rootfs$suffix.ext2" "$DEST/module$suffix/gpgpu_accel.ko"
