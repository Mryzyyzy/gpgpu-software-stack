#!/usr/bin/env bash
# host：新策略/压力、旧批量/单页/HMM/4A、129项设备测试和兼容构建。
set -euo pipefail
STACK=$(cd "$(dirname "$0")/../.." && pwd)
WS=$(dirname "$STACK")
ACCEL="$STACK/gpgpu-accel"
RUN_DIR=${RUN_DIR:-"$ACCEL/build/4b34-final"}
mkdir -p "$RUN_DIR"
cd "$STACK"
make -C "$ACCEL/tests" check > "$RUN_DIR/host.log" 2>&1
for mode in 0 1; do
    DIAGNOSTIC="$mode" bash "$ACCEL/scripts/部署阶段4B34镜像.sh" > "$RUN_DIR/deploy-$mode.log" 2>&1
    DIAGNOSTIC="$mode" bash "$ACCEL/scripts/运行阶段4B34验收.sh" > "$RUN_DIR/guest-$mode.log" 2>&1
    echo "4B34_GATE mode=$mode PASS"
done
make -C "$WS/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp JOBS="${JOBS:-4}" \
    test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay test-gpgpu-maint test-gpgpu-access > "$RUN_DIR/qtest.log" 2>&1
make -C "$ACCEL" KDIR="$WS/linux-7.2/build-gpgpu-4a3" \
    BUILD_DIR="$ACCEL/build/4b34-compat-module" W=1 -j"${JOBS:-4}" > "$RUN_DIR/compat-build.log" 2>&1
echo '4B34_ALL=PASS'
