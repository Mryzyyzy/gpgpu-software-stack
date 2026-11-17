#!/usr/bin/env bash
# host：新建独立根盘/只读模型盘，不写入历史镜像。大资产只存build/。
# 前置：固定venv运行qwen_assets.py export和qwen_reference.py。
set -euo pipefail
LLM=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(cd "$LLM/.." && pwd)
WORK=$(dirname "$STACK")
DEST="$STACK/gpgpu-accel/build/5b12"
ASSETS="$LLM/build/qwen-assets"
suffix=
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; fi
OUT="$WORK/linux-7.2/build-gpgpu-4b0$suffix"
CC="$WORK/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"
mkdir -p "$DEST"
# 校验完整模型、全部golden与tokenizer，成功后才制作/使用模型盘。
"$LLM/build/reference-venv/bin/python" "$LLM/tests/test_qwen_assets.py" --assets "$ASSETS"
make -C "$STACK/gpgpu-accel" KDIR="$OUT" BUILD_DIR="$DEST/module$suffix" W=1 -j4
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
 -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
 "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$STACK/gpgpu-ops/operators.c" \
 "$STACK/gpgpu-ops/stream.c" "$STACK/gpgpu-ops/quantize.c" \
 "$LLM/llm.c" "$LLM/layout.c" "$LLM/qwen_asset.c" "$LLM/hash.c" "$LLM/qwen_storage.c" \
 "$LLM/tests/gpgpu-qwen-test.c" -lm -o "$DEST/gpgpu-qwen-test$suffix"
cp --reflink=auto "$STACK/gpgpu-accel/build/5p/rootfs$suffix.ext2" "$DEST/rootfs$suffix.ext2.new"
put() {
 debugfs -w -R "rm $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1 || true
 debugfs -w -R "write $1 $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
 local check
 check=$(mktemp /tmp/gpgpu-5b12-deploy.XXXXXX)
 debugfs -R "dump $2 $check" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
 cmp "$1" "$check"
 rm -f "$check"
}
put "$DEST/module$suffix/gpgpu_accel.ko" /gpgpu_accel.ko
put "$DEST/gpgpu-qwen-test$suffix" /gpgpu-qwen-test
mv "$DEST/rootfs$suffix.ext2.new" "$DEST/rootfs$suffix.ext2"
# 模型盘每次重建，防止rootfs更新后误用过期golden。先.new再发布。
truncate -s 4G "$DEST/model.ext2.new"
mke2fs -q -t ext2 -F -d "$ASSETS" "$DEST/model.ext2.new"
mv "$DEST/model.ext2.new" "$DEST/model.ext2"
sha256sum "$DEST/gpgpu-qwen-test$suffix" "$DEST/rootfs$suffix.ext2" "$DEST/model.ext2"
