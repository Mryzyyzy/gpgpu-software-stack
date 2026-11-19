#!/usr/bin/env bash
# host：在WSL终端执行；无需手工编码token、加载驱动或挂载模型盘。
set -euo pipefail
CHAT=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$CHAT")
PYTHON="$STACK/gpgpu-llm/build/reference-venv/bin/python"
[[ -x "$PYTHON" ]] || { echo '缺少冻结的文字/参考Python环境，请先准备阶段6资产' >&2;exit 1; }
export PYTHONPATH="$CHAT${PYTHONPATH:+:$PYTHONPATH}"
export HF_HUB_OFFLINE=1
export TRANSFORMERS_OFFLINE=1
# 产品host只做文字处理，关闭Transformers的CPU模型框架自动探测/导入。
# 这些环境变量只属于本次子进程，不影响单独执行的CPU参考重建脚本。
export USE_TORCH=0 USE_TF=0 USE_FLAX=0 USE_TORCH_XLA=0
# 仅隐藏框架可用性建议；本程序有意只用tokenizer，模型/协议异常照常报错。
export TRANSFORMERS_NO_ADVISORY_WARNINGS=1
exec "$PYTHON" -B -m host.demo "$@"
