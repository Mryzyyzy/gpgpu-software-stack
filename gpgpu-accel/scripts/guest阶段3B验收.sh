#!/bin/sh
set -eu
ulimit -c 0

# 设备0导出、设备1/2导入；避免同设备自导入的快路径绕过 attachment。
echo "guest 内核: $(uname -r)"
modprobe gpgpu_accel
set -- /dev/accel/accel*
test "$#" -eq 3
test -c "$1"
test -c "$2"
test -c "$3"
/usr/bin/gpgpu-stage3a-layout
/usr/bin/gpgpu-stage3a-query "$1"
/usr/bin/gpgpu-stage3a-query "$2"
/usr/bin/gpgpu-stage3a-query "$3"
/usr/bin/gpgpu-stage3b-bo-test "$1" "$2" "$3"

# 所有 VMA、GEM handle 和 dma-buf 释放后，模块应可卸载并重新探测。
rmmod gpgpu_accel
test ! -e "$1"
test ! -e "$2"
test ! -e "$3"
modprobe gpgpu_accel
/usr/bin/gpgpu-stage3b-bo-test "$1" "$2" "$3"
echo "阶段 3B guest 自动验收通过"
