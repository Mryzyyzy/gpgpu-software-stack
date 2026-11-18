#!/usr/bin/env bash
# host：单独构建阶段5复审根盘，绝不覆盖5B34权重/镜像或冻结证据。
set -euo pipefail
if [[ ${1:-} == --help ]]; then
 cat <<'HELP'
host用法：bash 部署阶段5复审镜像.sh
DIAGNOSTIC=1选择真实KASAN/lockdep内核对应模块；默认正常内核。
只构建独立build/5-review镜像和程序，不启动guest，不改5B34模型与根盘。
需要已导出的build/5b56/fragment-v2及原tiny/golden资产。
HELP
 exit 0
fi
[[ $# == 0 ]] || { echo '此入口不接受位置参数；--help查看用途' >&2; exit 2; }
LLM=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$LLM")
WORK=$(dirname "$STACK")
DEST="$STACK/gpgpu-accel/build/5-review"
suffix=
[[ ${DIAGNOSTIC:-0} == 1 ]] && suffix=-debug
mkdir -p "$DEST"
make -C "$STACK/gpgpu-accel" KDIR="$WORK/linux-7.2/build-gpgpu-4b0$suffix" BUILD_DIR="$DEST/module$suffix" W=1 -j4
CC="$WORK/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc"
common=(-std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread -I"$STACK/gpgpu-runtime/include" -I"$STACK/include/uapi")
sources=("$STACK/gpgpu-runtime/gpgpu_runtime.c" "$STACK/gpgpu-ops/operators.c" "$STACK/gpgpu-ops/stream.c" "$STACK/gpgpu-ops/quantize.c" "$LLM/llm.c" "$LLM/layout.c" "$LLM/asset.c" "$LLM/qwen_asset.c" "$LLM/hash.c" "$LLM/qwen_storage.c")
cp --reflink=auto "$STACK/gpgpu-accel/build/5p/rootfs$suffix.ext2" "$DEST/rootfs$suffix.ext2.new"
# debugfs的write失败未必用进程退出码完整表达（例如根盘空间不足）。
# 所以每个文件都从新镜像dump回临时文件逐字节cmp，再发布最终rootfs。
put() {
 debugfs -w -R "rm $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1 || true
 debugfs -w -R "write $1 $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
 local check;check=$(mktemp /tmp/gpgpu-5-review-put.XXXXXX)
 debugfs -R "dump $2 $check" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
 cmp "$1" "$check";rm -f "$check"
}
put "$DEST/module$suffix/gpgpu_accel.ko" /gpgpu_accel.ko
for name in gpgpu-llm-primitives gpgpu-llm-recovery gpgpu-qwen-full gpgpu-qwen-bench gpgpu-qwen-managed gpgpu-prefetch-start-life gpgpu-direct-tiny-test; do
 [[ -f "$LLM/tests/$name.c" ]] || continue
 current=("${sources[@]}")
 # primitives编入产品llm.c以直接验证私有分片helper，不能重复链接llm.c。
 if [[ $name == gpgpu-llm-primitives ]]; then
  current=();for source in "${sources[@]}"; do [[ $source == "$LLM/llm.c" ]] || current+=("$source");done
 fi
 "$CC" "${common[@]}" -ffunction-sections -fdata-sections "${current[@]}" "$LLM/tests/$name.c" -Wl,--gc-sections -lm -o "$DEST/$name$suffix"
 put "$DEST/$name$suffix" "/$name"
done
# 原测试也用本轮编译器/头文件重建，不能把老根盘内的旧runtime当新实现。
for name in gpgpu-lifecycle-test gpgpu-userptr-test gpgpu-userptr-fault-test gpgpu-userptr-race-test gpgpu-managed-lifecycle-test gpgpu-private-compute-test; do
 "$CC" "${common[@]}" "$STACK/gpgpu-accel/tests/$name.c" -o "$DEST/$name$suffix"
 put "$DEST/$name$suffix" "/$name"
done
"$CC" "${common[@]}" "$STACK/gpgpu-runtime/gpgpu_runtime.c" "$STACK/gpgpu-runtime/tests/gpgpu-smoke.c" -o "$DEST/gpgpu-runtime-regression$suffix"
put "$DEST/gpgpu-runtime-regression$suffix" /gpgpu-runtime-regression
put "$LLM/scripts/guest阶段5B56旧链路回归.sh" /5-review-regression.sh
for layer in 1 2 4; do
 for name in "tiny-$layer.bin" "tiny-$layer-changed.bin" "golden-$layer.bin"; do put "$LLM/build/$name" "/$name"; done
done
put "$LLM/build/5b56/fragment-v2/fragment.bin" /qwen-fragment.bin
mv "$DEST/rootfs$suffix.ext2.new" "$DEST/rootfs$suffix.ext2"
sha256sum "$DEST/rootfs$suffix.ext2" "$DEST/module$suffix/gpgpu_accel.ko"
