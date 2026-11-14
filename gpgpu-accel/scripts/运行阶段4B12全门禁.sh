#!/usr/bin/env bash
# host：普通/实际KASAN+lockdep、旧spike/HMM/4A、121项设备回归与旧内核构建。
# 所有运行独立保存日志；失败即停止，不能补写总PASS或倒填旧manifest。
set -euo pipefail
STACK=$(cd "$(dirname "$0")/../.." && pwd)
WS=$(dirname "$STACK")
ACCEL="$STACK/gpgpu-accel"
RUN_DIR=${RUN_DIR:-"$ACCEL/build/4b12-final"}
mkdir -p "$RUN_DIR"
cd "$STACK"
make -C "$ACCEL/tests" check > "$RUN_DIR/host.log" 2>&1
for mode in 0 1; do
    # 内核源码/配置未变，复用4B0实际内核；每种模式仍重新构建匹配的新模块。
    DIAGNOSTIC="$mode" bash "$ACCEL/scripts/部署阶段4B12镜像.sh" > "$RUN_DIR/deploy-$mode.log" 2>&1
    DIAGNOSTIC="$mode" bash "$ACCEL/scripts/运行阶段4B12验收.sh" > "$RUN_DIR/guest-$mode.log" 2>&1
    echo "4B12_GATE mode=$mode PASS"
done
make -C "$WS/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp JOBS="${JOBS:-4}" \
    test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay test-gpgpu-maint > "$RUN_DIR/qtest.log" 2>&1
make -C "$ACCEL" KDIR="$WS/linux-7.2/build-gpgpu-4a3" \
    BUILD_DIR="$ACCEL/build/4b12-compat-module" W=1 -j"${JOBS:-4}" > "$RUN_DIR/compat-build.log" 2>&1
echo '4B12_ALL=PASS'
