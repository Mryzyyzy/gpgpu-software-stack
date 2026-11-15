#!/usr/bin/env bash
# host：snapshot保留镜像写锁，新设备属性与新模式必须显式开启。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
extra=()
if [[ ${DIAGNOSTIC:-0} == 1 ]]; then suffix=-debug; extra+=(--diagnostic); else suffix=; fi
exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4review --gpuvm "${extra[@]}" \
  --kernel "/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4b0$suffix/arch/x86/boot/bzImage" \
  --image "$ACCEL/build/rootfs-stage4b56-current$suffix.ext2" --log "$ACCEL/build/stage4b56$suffix-guest.log" \
  --timeout 1800 "$@"
