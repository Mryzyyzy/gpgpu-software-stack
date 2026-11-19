#!/usr/bin/env bash
# host：使用已锁版本的离线参考环境，只运行验收，不下载模型。
# --group选择一组，--run-dir必须新建，保留失败目录供定位。
set -euo pipefail
CHAT=$(cd "$(dirname "$0")/.." && pwd)
export HF_HUB_OFFLINE=1 TRANSFORMERS_OFFLINE=1
export USE_TORCH=0 USE_TF=0 USE_FLAX=0 USE_TORCH_XLA=0
export TRANSFORMERS_NO_ADVISORY_WARNINGS=1
exec "$CHAT/../gpgpu-llm/build/reference-venv/bin/python" -B "$CHAT/scripts/run_acceptance.py" "$@"
