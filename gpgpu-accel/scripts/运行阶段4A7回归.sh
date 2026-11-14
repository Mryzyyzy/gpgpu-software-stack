#!/usr/bin/env bash
# 宿主全门禁：新managed/诊断、旧accel完整生命周期、旧cdev及设备QTest。
# 所有写入都落在新副本；每条命令失败立即停止，不覆盖历史阶段的标准镜像。
set -euo pipefail
STACK=$(cd "$(dirname "$0")/../.." && pwd)
WS=$(dirname "$STACK")
ACCEL="$STACK/gpgpu-accel"
OUT=${OUT:-"$WS/linux-7.2/build-gpgpu-4a3"}
RUN_DIR=${RUN_DIR:-"$ACCEL/build/4a7"}
mkdir -p "$RUN_DIR"
cd "$STACK"
# 输出既用于终端，也保存成可归档的原始证据；pipefail保留真正失败状态。
make -C "$ACCEL/tests" check | tee "$RUN_DIR/host.log"
make -C "$STACK/gpgpu-runtime" check | tee "$RUN_DIR/runtime-host.log"
make -C "$WS/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp JOBS="${JOBS:-4}" \
    test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay | tee "$RUN_DIR/qtest.log"
# 普通与诊断都用独立镜像；部署会增量构建匹配的最终模块。
for diagnostic in 0 1; do
    DIAGNOSTIC="$diagnostic" bash "$ACCEL/scripts/部署阶段4A6镜像.sh" > "$RUN_DIR/deploy-$diagnostic.log" 2>&1
    DIAGNOSTIC="$diagnostic" bash "$ACCEL/scripts/运行阶段4A6验收.sh" > "$RUN_DIR/guest-$diagnostic.log" 2>&1
    echo "4A7 managed normal/debug=$diagnostic PASS"
done
python3 -B "$ACCEL/scripts/汇总阶段4A6性能.py" "$RUN_DIR/guest-0.log" --output "$RUN_DIR/performance.json"
# 完整3F旧accel回归，关闭replay使用ABI1.1，仍替换为本次最终模块。
IMAGE="$RUN_DIR/rootfs-accel.ext2"
PHASE=3f PERF=0 OUT="$OUT" IMAGE="$IMAGE" bash "$ACCEL/scripts/部署阶段3A镜像.sh" > "$RUN_DIR/deploy-accel.log" 2>&1
release=$(make -s -C "$OUT" kernelrelease)
module_path="/lib/modules/$release/kernel/drivers/accel/gpgpu/gpgpu_accel.ko"
debugfs -w -R "rm $module_path" "$IMAGE" >/dev/null 2>&1
debugfs -w -R "write $ACCEL/build/4a6-module/gpgpu_accel.ko $module_path" "$IMAGE" >/dev/null 2>&1
verify=$(mktemp /tmp/gpgpu-4a7-module.XXXXXX)
trap 'rm -f "$verify"' EXIT
debugfs -R "dump $module_path $verify" "$IMAGE" >/dev/null 2>&1
cmp "$ACCEL/build/4a6-module/gpgpu_accel.ko" "$verify"
# 新模块没有增加外部模块依赖，原depmod依赖图仍适用；vermagic由4A6部署核对。
python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 3f --gpuvm --timeout 600 \
    --kernel "$OUT/arch/x86/boot/bzImage" --image "$IMAGE" --log "$RUN_DIR/accel-abi1.1.log" > "$RUN_DIR/run-accel.log" 2>&1
python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 3b --timeout 240 \
    --kernel "$OUT/arch/x86/boot/bzImage" --image "$IMAGE" --log "$RUN_DIR/accel-abi1.0.log" > "$RUN_DIR/run-abi1.0.log" 2>&1
# legacy只写新副本；KMD与测试产物仍在它自己的build/里，不清理用户源码。
cp --reflink=auto "$WS/buildroot-2025.02/output/images/rootfs.ext2" "$RUN_DIR/rootfs-legacy.ext2"
KERNEL_BUILD="$OUT" ROOTFS="$RUN_DIR/rootfs-legacy.ext2" bash "$STACK/scripts/部署阶段2A测试模块.sh" > "$RUN_DIR/deploy-legacy.log" 2>&1
TMPDIR=/tmp/ python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 2 --timeout 300 \
    --kernel "$OUT/arch/x86/boot/bzImage" --image "$RUN_DIR/rootfs-legacy.ext2" \
    --log "$RUN_DIR/legacy.log" > "$RUN_DIR/run-legacy.log" 2>&1
echo "4A7_ALL=PASS，原始证据: $RUN_DIR"
