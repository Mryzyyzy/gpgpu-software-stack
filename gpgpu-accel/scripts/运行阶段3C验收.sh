#!/usr/bin/env bash
# 共用已测过 UTF-8/退出码处理的三设备 runner；参数如 --gpuvm、--log 原样转交。
set -euo pipefail
exec python3 -B "$(dirname "$0")/运行阶段3B验收.py" --phase 3c "$@"
