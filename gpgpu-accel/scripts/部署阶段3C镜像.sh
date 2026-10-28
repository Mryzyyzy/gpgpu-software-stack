#!/usr/bin/env bash
# 生成独立验收镜像，不覆盖用户平时使用的 Buildroot 根文件系统。
set -euo pipefail
PHASE=3c exec bash "$(dirname "$0")/部署阶段3A镜像.sh"
