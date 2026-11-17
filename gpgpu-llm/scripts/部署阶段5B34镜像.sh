#!/usr/bin/env bash
# host：完整模型独立根盘。模型盘分别制作，量化guest看不到FP32模型。
# 所有产物留在build/；debugfs回读cmp避免“write失败却继续验收”。
set -euo pipefail
LLM=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(cd "$LLM/.." && pwd)
WORK=$(dirname "$STACK")
DEST="$STACK/gpgpu-accel/build/5b34"
suffix=
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; fi
mkdir -p "$DEST"
make -C "$STACK/gpgpu-accel" KDIR="$WORK/linux-7.2/build-gpgpu-4b0$suffix" BUILD_DIR="$DEST/module$suffix" W=1 -j4
CC="$WORK/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"
"$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
 -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
 "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$STACK/gpgpu-ops/operators.c" \
 "$STACK/gpgpu-ops/stream.c" "$STACK/gpgpu-ops/quantize.c" \
 "$LLM/llm.c" "$LLM/layout.c" "$LLM/qwen_asset.c" "$LLM/hash.c" "$LLM/qwen_storage.c" \
 "$LLM/tests/gpgpu-qwen-full.c" -lm -o "$DEST/gpgpu-qwen-full$suffix"
cp --reflink=auto "$STACK/gpgpu-accel/build/5p/rootfs$suffix.ext2" "$DEST/rootfs$suffix.ext2.new"
put() {
 debugfs -w -R "rm $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1 || true
 debugfs -w -R "write $1 $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
 local check
 check=$(mktemp /tmp/gpgpu-5b34-deploy.XXXXXX)
 debugfs -R "dump $2 $check" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
 cmp "$1" "$check"
 rm -f "$check"
}
put "$DEST/module$suffix/gpgpu_accel.ko" /gpgpu_accel.ko
put "$DEST/gpgpu-qwen-full$suffix" /gpgpu-qwen-full
# 把新源码编译的旧prefix/tiny测试也放进独立根盘，供兼容回归使用。
# 旧5A/5B12镜像、旧模型盘和历史证据不覆盖。
for legacy in gpgpu-qwen-test gpgpu-tiny-test; do
 "$CC" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
  -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi" \
  "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$STACK/gpgpu-ops/operators.c" \
  "$STACK/gpgpu-ops/stream.c" "$STACK/gpgpu-ops/quantize.c" \
  "$LLM/llm.c" "$LLM/layout.c" "$LLM/asset.c" "$LLM/qwen_asset.c" "$LLM/hash.c" "$LLM/qwen_storage.c" \
  "$LLM/tests/$legacy.c" -lm -o "$DEST/$legacy$suffix"
 put "$DEST/$legacy$suffix" "/$legacy"
done
# tiny oracle也是只读测试输入；不把真实模型原始权重放入根盘。
for fixture in "$LLM"/build/tiny-*.bin "$LLM"/build/golden-*.bin; do
 [[ -f "$fixture" ]] && put "$fixture" "/$(basename "$fixture")"
done
mv "$DEST/rootfs$suffix.ext2.new" "$DEST/rootfs$suffix.ext2"
# SKIP_MODEL只用于相同资产下重新编译程序；runner仍逐文件校验冻结SHA。
if [[ ${SKIP_MODEL:-0} != 1 ]]; then
 for spec in fp32:fp32 mixed:mixed-ranked40; do
  name=${spec%%:*}; directory=${spec#*:}
  truncate -s 4G "$DEST/model-$name.ext2.new"
  mke2fs -q -t ext2 -F -d "$LLM/build/5b34/$directory" "$DEST/model-$name.ext2.new"
  mv "$DEST/model-$name.ext2.new" "$DEST/model-$name.ext2"
 done
fi
sha256sum "$DEST/gpgpu-qwen-full$suffix" "$DEST/rootfs$suffix.ext2"
