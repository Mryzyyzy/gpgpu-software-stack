#!/usr/bin/env bash
# 普通与诊断运行同一组行为断言，只改变成对的内核/镜像，日志相互独立。
set -euo pipefail
export TMPDIR=/tmp
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then
    exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4a5 --gpuvm --diagnostic \
        --kernel /home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a5-debug/arch/x86/boot/bzImage \
        --image "$ACCEL/build/rootfs-stage4a5-debug.ext2" \
        --log "$ACCEL/build/stage4a5-debug-guest.log" "$@"
fi
exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4a5 --gpuvm \
    --kernel /home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3/arch/x86/boot/bzImage "$@"
