#!/usr/bin/env bash
# host：新的独立镜像，显式maintenance；snapshot保留文件锁且不写基础镜像。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
extra=()
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; extra+=(--diagnostic); else suffix=; fi
exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4b12 --gpuvm "${extra[@]}" \
  --kernel "/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4b0$suffix/arch/x86/boot/bzImage" \
  --image "$ACCEL/build/rootfs-stage4b12$suffix.ext2" --log "$ACCEL/build/stage4b12$suffix-guest.log" \
  --timeout 600 "$@"
