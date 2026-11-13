#!/usr/bin/env bash
set -euo pipefail
# 使用可写临时目录，不关闭镜像锁、不修改基础rootfs。
export TMPDIR=${TMPDIR:-/tmp}
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4a3 --gpuvm \
    --kernel /home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3/arch/x86/boot/bzImage "$@"
