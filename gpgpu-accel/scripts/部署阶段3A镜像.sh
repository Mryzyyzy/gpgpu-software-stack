#!/usr/bin/env bash
set -euo pipefail

STACK=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
ACCEL="$STACK/gpgpu-accel"
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
OUT=${OUT:-"$KERNEL/build"}
ROOTFS=${ROOTFS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/images/rootfs.ext2}
IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage3a.ext2"}
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}
RELEASE=$(make -s -C "$KERNEL" O="$OUT" kernelrelease)
STAGE="$ACCEL/build/stage"

for tool in debugfs depmod modinfo fuser resize2fs; do
    command -v "$tool" >/dev/null || { echo "缺少 $tool" >&2; exit 1; }
done
test -f "$OUT/arch/x86/boot/bzImage"
test -f "$OUT/drivers/accel/gpgpu/gpgpu_accel.ko"
test -x "$CROSS"
if fuser -s "$ROOTFS" || { test -e "$IMAGE" && fuser -s "$IMAGE"; }; then
    echo "基础镜像或目标镜像正在使用，先停止对应 QEMU" >&2
    exit 1
fi
mkdir -p "$STAGE/lib/modules/$RELEASE" "$(dirname "$IMAGE")"

# 从 modinfo 递归查找模块依赖，不假设 DRM helper 一定是内建的。
copy_module() {
    local name=$1 path rel target dep
    path=$(find "$OUT" -type f -name "$name.ko" -print -quit)
    if [[ -z $path ]]; then
        echo "缺少依赖模块 $name.ko；请先 make bzImage modules" >&2
        exit 1
    fi
    rel=${path#"$OUT"/}
    target="$STAGE/lib/modules/$RELEASE/kernel/$rel"
    [[ -f $target ]] && return
    mkdir -p "$(dirname "$target")"
    install -m 0644 "$path" "$target"
    for dep in $(modinfo -F depends "$path" | tr ',' ' '); do
        [[ -n $dep ]] && copy_module "$dep"
    done
}
copy_module gpgpu_accel
copy_module drm_exec
copy_module drm_gpuvm
copy_module gpu-sched
cp "$OUT/modules.order" "$OUT/modules.builtin" "$OUT/modules.builtin.modinfo" \
    "$STAGE/lib/modules/$RELEASE/"
depmod -b "$STAGE" -F "$OUT/System.map" "$RELEASE"

# 编译出与 Buildroot libc 匹配的 guest 可执行文件，不复用宿主机测试二进制。
"$CROSS" -std=c11 -O2 -D_GNU_SOURCE -I"$STACK/include/uapi" \
    "$ACCEL/tests/gpgpu-query.c" -o "$ACCEL/build/gpgpu-stage3a-query"
"$CROSS" -std=c11 -O2 -D_GNU_SOURCE -I"$STACK/include/uapi" \
    "$ACCEL/tests/gpgpu-uapi-layout.c" -o "$ACCEL/build/gpgpu-stage3a-layout"

tmp=$(mktemp "$ACCEL/build/rootfs-stage3a.XXXXXX.ext2")
trap 'rm -f "$tmp"' EXIT
cp --reflink=auto "$ROOTFS" "$tmp"
truncate -s 96M "$tmp"
resize2fs -f "$tmp" 96M >/dev/null

image_mkdir() {
    local dir=$1
    if ! debugfs -R "stat $dir" "$tmp" 2>/dev/null | grep -q 'Inode:'; then
        debugfs -w -R "mkdir $dir" "$tmp" >/dev/null 2>&1
    fi
    debugfs -R "stat $dir" "$tmp" 2>/dev/null | grep -q 'Inode:'
}
image_write() {
    local src=$1 dst=$2 parent=${2%/*}
    image_mkdir "$parent"
    debugfs -w -R "write $src $dst" "$tmp" >/dev/null 2>&1
    debugfs -R "stat $dst" "$tmp" 2>/dev/null | grep -q 'Inode:' || {
        echo "镜像写入失败: $dst" >&2
        exit 1
    }
}
image_mkdir /lib
image_mkdir /lib/modules
image_mkdir "/lib/modules/$RELEASE"
image_mkdir /usr
image_mkdir /usr/bin
while IFS= read -r -d '' file; do
    rel=${file#"$STAGE"/}
    # 按路径层级逐级创建，debugfs mkdir 不支持 -p。
    part=""
    IFS=/ read -ra pieces <<< "${rel%/*}"
    for component in "${pieces[@]}"; do
        part="$part/$component"
        image_mkdir "$part"
    done
    image_write "$file" "/$rel"
done < <(find "$STAGE/lib/modules/$RELEASE" -type f -print0)
image_write "$ACCEL/build/gpgpu-stage3a-query" /usr/bin/gpgpu-stage3a-query
image_write "$ACCEL/build/gpgpu-stage3a-layout" /usr/bin/gpgpu-stage3a-layout
image_write "$ACCEL/scripts/guest阶段3A验收.sh" /usr/bin/gpgpu-stage3a-guest
mv "$tmp" "$IMAGE"
trap - EXIT
echo "guest 镜像: $IMAGE"
echo "内核镜像: $OUT/arch/x86/boot/bzImage"
echo "模块版本: $(modinfo -F vermagic "$OUT/drivers/accel/gpgpu/gpgpu_accel.ko")"
sha256sum "$IMAGE"
