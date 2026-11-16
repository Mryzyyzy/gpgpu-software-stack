#!/usr/bin/env bash
# host入口：完整构建/协议/数学/tiny/新旧guest门禁。不是在Buildroot里执行。
# 用法：bash gpgpu-ops/scripts/运行阶段5A验收.sh --run-dir /tmp/全新目录
# 默认顺序运行普通/诊断guest，不混合性能，不覆盖已有证据，无skip选项。
set -euo pipefail
STACK=$(cd "$(dirname "$0")/../.." && pwd)
exec python3 "$STACK/gpgpu-llm/tools/full_gate.py" "$@"
