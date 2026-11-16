#!/usr/bin/env bash
# host：隔离安装固定CPU参考版本，不修改系统Python，不安装CUDA包。
# 需要访问公开PyPI、PyTorch CPU索引和HuggingFace；不读取登录凭据。
set -euo pipefail
LLM=$(cd "$(dirname "$0")/.." && pwd)
python3 -m venv "$LLM/build/reference-venv"
PY="$LLM/build/reference-venv/bin/python"
"$PY" -m pip install -c "$LLM/config/reference-requirements.txt" --index-url https://download.pytorch.org/whl/cpu torch==2.5.1+cpu
"$PY" -m pip install -c "$LLM/config/reference-requirements.txt" transformers==4.46.3 safetensors==0.4.5 tokenizers==0.20.3 huggingface_hub==0.26.5 numpy==2.1.3
# 资产进入可忽略目录；完整revision和上游SHA在导出前核对。
"$PY" "$LLM/tools/qwen_assets.py" download
"$PY" "$LLM/tools/qwen_assets.py" verify
