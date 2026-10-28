#!/bin/sh
set -eu

# 该脚本只在使用阶段3A同一内核 bzImage 启动的 guest 中执行。
echo "guest 内核: $(uname -r)"
modprobe gpgpu_accel
node=$(find /dev/accel -maxdepth 1 -name 'accel*' -type c | head -n 1)
test -n "$node"
echo "DRM/accel 节点: $node"
lspci -k -s 00:04.0
/usr/bin/gpgpu-stage3a-layout
/usr/bin/gpgpu-stage3a-query "$node"

# 查询进程关闭 fd 后卸载模块，验证节点消失且可重新探测。
rmmod gpgpu_accel
test ! -e "$node"
modprobe gpgpu_accel
node=$(find /dev/accel -maxdepth 1 -name 'accel*' -type c | head -n 1)
test -n "$node"
/usr/bin/gpgpu-stage3a-query "$node"
echo "阶段 3A guest 自动验收通过"
