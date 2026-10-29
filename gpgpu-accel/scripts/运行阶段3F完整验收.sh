#!/usr/bin/env bash
# host完整门禁；所有破坏性测试在独立snapshot guest内，绝不写用户运行中的基础镜像。
set -euo pipefail
STACK=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
WS=$(dirname "$STACK")
ACCEL="$STACK/gpgpu-accel"
KERNEL="$WS/linux-7.2"
NORMAL="$KERNEL/build"
DEBUG="$KERNEL/build-gpgpu-debug"
JOBS=${JOBS:-8}
EVIDENCE=${STAGE3_EVIDENCE:-"$STACK/docs/实验记录/阶段3F"}
cd "$STACK"
mkdir -p "$ACCEL/build"
# 先构建设备并跑旧ABI和GPUVM回归，不修改官方测题。
make -C "$WS/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp \
    test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm | tee "$ACCEL/build/stage3f-qtest.log"
make -C "$ACCEL/tests" check
make -C "$STACK/gpgpu-runtime" CC=gcc TRANSPORT=accel check
# 普通/诊断内核必须各自完整编译，不能用modules_prepare冒充完成。
make -C "$KERNEL" O="$NORMAL" -j"$JOBS" bzImage modules
make -C "$ACCEL" KDIR="$NORMAL" W=1
PHASE=3f OUT="$NORMAL" bash "$ACCEL/scripts/部署阶段3A镜像.sh"
runner="$ACCEL/scripts/运行阶段3B验收.py"
python3 "$runner" --phase 3f --gpuvm --timeout 600
bash "$ACCEL/scripts/准备阶段3F调试内核.sh"
make -C "$KERNEL" O="$DEBUG" -j"$JOBS" bzImage modules
PHASE=3f PERF=0 OUT="$DEBUG" IMAGE="$ACCEL/build/rootfs-stage3f-debug.ext2" \
    bash "$ACCEL/scripts/部署阶段3A镜像.sh"
python3 "$runner" --phase 3f --gpuvm --kernel "$DEBUG/arch/x86/boot/bzImage" \
    --image "$ACCEL/build/rootfs-stage3f-debug.ext2" --log "$ACCEL/build/stage3f-debug-guest.log" --timeout 900
# 旧cdev回归只写新副本，保持基础rootfs不变。
cp --reflink=auto "$WS/buildroot-2025.02/output/images/rootfs.ext2" "$ACCEL/build/rootfs-stage2.ext2"
ROOTFS="$ACCEL/build/rootfs-stage2.ext2" KERNEL_BUILD="$NORMAL" \
    bash "$STACK/scripts/部署阶段2A测试模块.sh"
python3 "$runner" --phase 2 --timeout 240
# 性能测试最后单独运行，避免编译/其他诊断QEMU竞争CPU。
python3 "$runner" --phase 3p --gpuvm --image "$ACCEL/build/rootfs-stage3f.ext2" \
    --log "$ACCEL/build/stage3f-perf-guest.log" --timeout 900
python3 "$ACCEL/scripts/汇总阶段3F性能.py" "$ACCEL/build/stage3f-perf-guest.log" "$EVIDENCE"
python3 "$ACCEL/scripts/保存阶段3F证据.py" "$EVIDENCE"
echo "阶段3F完整链路验收通过；原始证据在$EVIDENCE"
