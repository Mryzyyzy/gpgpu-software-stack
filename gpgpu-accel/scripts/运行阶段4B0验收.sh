#!/usr/bin/env bash
# host：q35/hpet=off、snapshot、单设备；默认显式启用独立维护通道。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then
    exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4b0 --gpuvm --diagnostic \
      --kernel /home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4b0-debug/arch/x86/boot/bzImage \
      --image "$ACCEL/build/rootfs-stage4b0-debug.ext2" --log "$ACCEL/build/stage4b0-debug-guest.log" --timeout 600 "$@"
fi
exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4b0 --gpuvm \
    --kernel /home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4b0/arch/x86/boot/bzImage --timeout 600 "$@"
