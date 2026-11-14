#!/usr/bin/env bash
# 宿主执行；独立snapshot镜像，缺能力/缺逐题/内核告警/非零退出均判失败。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then
    exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4a6 --gpuvm --diagnostic \
        --kernel /home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a5-debug/arch/x86/boot/bzImage \
        --image "$ACCEL/build/rootfs-stage4a6-debug.ext2" \
        --log "$ACCEL/build/stage4a6-debug-guest.log" --timeout 600 "$@"
fi
exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4a6 --gpuvm --timeout 600 "$@"
