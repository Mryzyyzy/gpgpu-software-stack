#!/usr/bin/env bash
# host全门禁：新PRIVATE算子/性能/生命周期+普通/诊断旧路径+129题QTest+旧accel/cdev。
# 每次用新的RUN_DIR冻结证据；历史manifest与根镜像均保留，禁止强制卸载/关闭锁。
set -euo pipefail
STACK=$(cd "$(dirname "$0")/../.." && pwd)
WS=$(dirname "$STACK"); ACCEL="$STACK/gpgpu-accel"
RUN_DIR=${RUN_DIR:-"$ACCEL/build/4b56-final"}
# 明确拒绝复用已跑过的目录，防止本次构建覆盖冻结清单引用的旧模块/镜像。
if [[ -e "$RUN_DIR/host.log" || -e "$RUN_DIR/guest-0.log" ]]; then
    echo "RUN_DIR已有验收输出，请选择新的目录: $RUN_DIR" >&2; exit 1
fi
mkdir -p "$RUN_DIR"
cd "$STACK"
make -C "$ACCEL/tests" check > "$RUN_DIR/host.log" 2>&1
make -C "$STACK/gpgpu-runtime" check > "$RUN_DIR/runtime-host.log" 2>&1
# 先用KASAN/lockdep发现正确性问题，再进行耗时的普通内核性能矩阵。
for mode in 1 0; do
    if [[ $mode == 1 ]]; then suffix=-debug; else suffix=; fi
    image="$RUN_DIR/rootfs-stage4b56$suffix.ext2"
    DIAGNOSTIC="$mode" IMAGE="$image" BUILD_DIR="$RUN_DIR/modules-$mode" bash "$ACCEL/scripts/部署阶段4B56镜像.sh" > "$RUN_DIR/deploy-$mode.log" 2>&1
    DIAGNOSTIC="$mode" bash "$ACCEL/scripts/运行阶段4B56验收.sh" --image "$image" --log "$RUN_DIR/serial-$mode.log" > "$RUN_DIR/guest-$mode.log" 2>&1
    echo "4B56_GATE mode=$mode PASS"
done
# 父级部署完成headers_install后，独立核对协议副本，自动生成冻结所需日志。
python3 -B "$ACCEL/scripts/汇总阶段4AB复审.py" "$RUN_DIR/guest-0.log" --output "$RUN_DIR/review-performance.json"
python3 -B "$ACCEL/scripts/核对阶段4B56UAPI.py" > "$RUN_DIR/header-sync.log"
make -C "$STACK/gpgpu-runtime" TRANSPORT=legacy -j"${JOBS:-4}" > "$RUN_DIR/runtime-legacy-build.log" 2>&1
python3 -B "$ACCEL/scripts/汇总阶段4B56性能.py" "$RUN_DIR/guest-0.log" --output "$RUN_DIR/performance.json"
make -C "$WS/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp JOBS="${JOBS:-4}" \
    test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay test-gpgpu-maint test-gpgpu-access > "$RUN_DIR/qtest.log" 2>&1
OUT="$WS/linux-7.2/build-gpgpu-4a3"
make -C "$ACCEL" KDIR="$OUT" BUILD_DIR="$RUN_DIR/compat-module" W=1 -j"${JOBS:-4}" > "$RUN_DIR/compat-build.log" 2>&1
# 另外编译真正无HMM的已有内核配置，防止能力关闭分支暗中引用HMM符号。
make -C "$ACCEL" KDIR="$WS/linux-7.2/build" BUILD_DIR="$RUN_DIR/no-hmm-module" W=1 -j"${JOBS:-4}" > "$RUN_DIR/no-hmm-build.log" 2>&1
# 完整3F旧accel回归，关闭replay使用ABI1.1，仍替换为本次最终模块。
IMAGE="$RUN_DIR/rootfs-accel.ext2"
PHASE=3f PERF=0 OUT="$OUT" IMAGE="$IMAGE" bash "$ACCEL/scripts/部署阶段3A镜像.sh" > "$RUN_DIR/deploy-accel.log" 2>&1
release=$(make -s -C "$OUT" kernelrelease)
module_path="/lib/modules/$release/kernel/drivers/accel/gpgpu/gpgpu_accel.ko"
debugfs -w -R "rm $module_path" "$IMAGE" >/dev/null 2>&1
debugfs -w -R "write $RUN_DIR/compat-module/gpgpu_accel.ko $module_path" "$IMAGE" >/dev/null 2>&1
verify=$(mktemp /tmp/gpgpu-4b56-module.XXXXXX)
trap 'rm -f "$verify"' EXIT
debugfs -R "dump $module_path $verify" "$IMAGE" >/dev/null 2>&1
cmp "$RUN_DIR/compat-module/gpgpu_accel.ko" "$verify"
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
echo '4B56_ALL=PASS'
