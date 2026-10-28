#!/usr/bin/env bash
set -euo pipefail

# 共用经过内容校验的模块部署逻辑；不改基础 rootfs，也不覆盖 3A 镜像。
PHASE=3b exec bash "$(dirname "${BASH_SOURCE[0]}")/部署阶段3A镜像.sh"
