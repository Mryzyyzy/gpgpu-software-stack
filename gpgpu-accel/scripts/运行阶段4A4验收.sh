#!/usr/bin/env bash
# 复用已有 HMM 内核，独立选择 4A4 镜像、日志和单设备 replay 验收。
set -euo pipefail
# QEMU 的 snapshot 覆盖层必须放在可写的宿主 /tmp。
export TMPDIR=/tmp
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
exec python3 -B "$ACCEL/scripts/运行阶段3B验收.py" --phase 4a4 --gpuvm \
    --kernel /home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3/arch/x86/boot/bzImage "$@"
