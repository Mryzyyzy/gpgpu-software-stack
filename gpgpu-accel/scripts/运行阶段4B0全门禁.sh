#!/usr/bin/env bash
# host：完整可行性门禁，保留独立普通/诊断内核和镜像，不触碰4A冻结证据。
set -euo pipefail
STACK=$(cd "$(dirname "$0")/../.." && pwd)
WS=$(dirname "$STACK")
ACCEL="$STACK/gpgpu-accel"
RUN_DIR=${RUN_DIR:-"$ACCEL/build/4b0-accepted"}
mkdir -p "$RUN_DIR"
cd "$STACK"
make -C "$ACCEL/tests" check > "$RUN_DIR/host.log" 2>&1
for diagnostic in 0 1; do
    # 内核若已完整构建，make只做必要的增量检查，绝不mrproper/清除历史配置。
    DIAGNOSTIC="$diagnostic" bash "$ACCEL/scripts/准备阶段4B0内核.sh" > "$RUN_DIR/kernel-$diagnostic.log" 2>&1
    DIAGNOSTIC="$diagnostic" bash "$ACCEL/scripts/部署阶段4B0镜像.sh" > "$RUN_DIR/deploy-$diagnostic.log" 2>&1
    DIAGNOSTIC="$diagnostic" bash "$ACCEL/scripts/运行阶段4B0验收.sh" > "$RUN_DIR/guest-$diagnostic.log" 2>&1
    echo "4B0_GATE normal/debug=$diagnostic PASS"
done
# 默认协议+GPUVM/replay的115题与独立维护6题；不修改官方17题。
make -C "$WS/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp JOBS="${JOBS:-4}" \
    test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay test-gpgpu-maint > "$RUN_DIR/qtest.log" 2>&1
# CONFIG_DEVICE_PRIVATE未启用的旧4A内核仍可编译，默认不声明spike capability。
make -C "$ACCEL" KDIR="$WS/linux-7.2/build-gpgpu-4a3" \
    BUILD_DIR="$ACCEL/build/4b0-compat-module" W=1 -j"${JOBS:-4}" > "$RUN_DIR/compat-build.log" 2>&1
echo "4B0_ALL=PASS，原始日志: $RUN_DIR"
