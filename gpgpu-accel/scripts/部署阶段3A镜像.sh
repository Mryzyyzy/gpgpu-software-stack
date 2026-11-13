#!/usr/bin/env bash
set -euo pipefail

STACK=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
ACCEL="$STACK/gpgpu-accel"
KERNEL=${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}
OUT=${OUT:-"$KERNEL/build"}
ROOTFS=${ROOTFS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/images/rootfs.ext2}
PHASE=${PHASE:-3a}
case "$PHASE" in 3a|3b|3c|3e|3f) ;; *) echo "不支持的阶段: $PHASE" >&2; exit 1 ;; esac
IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage${PHASE}.ext2"}
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}
RELEASE=$(make -s -C "$KERNEL" O="$OUT" kernelrelease)

for tool in debugfs depmod modinfo fuser resize2fs; do
    command -v "$tool" >/dev/null || { echo "缺少 $tool" >&2; exit 1; }
done
test -f "$OUT/arch/x86/boot/bzImage"
test -f "$OUT/drivers/accel/gpgpu/gpgpu_accel.ko"
test -x "$CROSS"
for metadata in modules.order modules.builtin modules.builtin.modinfo System.map; do
    if [[ ! -f $OUT/$metadata ]]; then
        echo "缺少 $OUT/$metadata；请先完整执行 make bzImage modules，不能只编驱动" >&2
        exit 1
    fi
done
if [[ $(realpath -m "$IMAGE") == $(realpath "$ROOTFS") ]]; then
    echo "目标镜像不能与基础 ROOTFS 相同，避免覆盖基础文件系统" >&2
    exit 1
fi
if fuser -s "$ROOTFS" || { test -e "$IMAGE" && fuser -s "$IMAGE"; }; then
    echo "基础镜像或目标镜像正在使用，先停止对应 QEMU" >&2
    exit 1
fi
# 每次部署从空 staging 开始，防止 copy_module 的递归去重误用上次的旧 ko。
mkdir -p "$ACCEL/build" "$(dirname "$IMAGE")"
STAGE=$(mktemp -d "$ACCEL/build/stage-${PHASE}.XXXXXX")
tmp=""
cleanup() {
    [[ -z $tmp ]] || rm -f "$tmp"
    rm -rf "$STAGE"
}
trap cleanup EXIT
mkdir -p "$STAGE/lib/modules/$RELEASE"

# 从 modinfo 递归查找模块依赖，不假设 DRM helper 一定是内建的。
copy_module() {
    local name=$1 path rel target dep version
    # 顶层检查要求的正式树内模块必须是同一份文件，不能被OUT下某个
    # 外部MO构建残留的同名ko抢先命中。依赖模块仍按内核输出树查找。
    if [[ $name == gpgpu_accel ]]; then
        path="$OUT/drivers/accel/gpgpu/gpgpu_accel.ko"
    else
        path=$(find "$OUT" -type f -name "$name.ko" -print -quit)
    fi
    if [[ -z $path ]]; then
        echo "缺少依赖模块 $name.ko；请先 make bzImage modules" >&2
        exit 1
    fi
    version=$(modinfo -F vermagic "$path")
    if [[ ${version%% *} != "$RELEASE" ]]; then
        echo "模块版本不匹配: $path ($version)，目标内核$RELEASE；请完整重编" >&2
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
if [[ $PHASE != 3a ]]; then
    "$CROSS" -std=c11 -O2 -Wall -Wextra -D_GNU_SOURCE -I"$STACK/include/uapi" \
        "$ACCEL/tests/gpgpu-bo-test.c" -o "$ACCEL/build/gpgpu-stage3b-bo-test"
fi
if [[ $PHASE == 3c || $PHASE == 3e || $PHASE == 3f ]]; then
    "$CROSS" -std=c11 -O2 -Wall -Wextra -D_GNU_SOURCE -I"$STACK/include/uapi" \
        "$ACCEL/tests/gpgpu-sched-test.c" -o "$ACCEL/build/gpgpu-stage3c-sched-test"
fi
if [[ $PHASE == 3e || $PHASE == 3f ]]; then
    "$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$STACK/include/uapi" \
        "$ACCEL/tests/gpgpu-vm-test.c" -o "$ACCEL/build/gpgpu-stage3e-vm-test"
    "$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$STACK/include/uapi" \
        -I"$STACK/gpgpu-runtime/include" "$STACK/gpgpu-runtime/gpgpu_runtime.c" \
        "$STACK/gpgpu-runtime/tests/gpgpu-smoke.c" -pthread -o "$ACCEL/build/gpgpu-stage3e-smoke"
fi
if [[ $PHASE == 3f ]]; then
    "$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$STACK/include/uapi" \
        -I"$STACK/gpgpu-runtime/include" "$STACK/gpgpu-runtime/gpgpu_runtime.c" \
        "$STACK/gpgpu-runtime/tests/gpgpu-fd-pressure-test.c" -pthread \
        -o "$ACCEL/build/gpgpu-runtime-fd-test"
    "$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -I"$STACK/include/uapi" \
        "$ACCEL/tests/gpgpu-lifecycle-test.c" -o "$ACCEL/build/gpgpu-stage3f-lifecycle-test"
    # 性能组使用普通内核；调试内核部署可用PERF=0省去旧驱动的额外构建。
    if [[ ${PERF:-1} == 1 ]]; then
        make -C "$STACK/gpgpu-kmd" KDIR="$OUT" BUILD_DIR="$ACCEL/build/legacy-perf" -j8
        for transport in accel legacy; do
            flags=()
            source="$STACK/gpgpu-runtime/gpgpu_runtime.c"
            if [[ $transport == legacy ]]; then
                flags+=(-DGPGPU_RUNTIME_LEGACY -I"$STACK/gpgpu-kmd/include/uapi")
                source="$STACK/gpgpu-runtime/gpgpu_runtime_legacy.c"
            fi
            "$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE "${flags[@]}" \
                -I"$STACK/include/uapi" -I"$STACK/gpgpu-runtime/include" \
                "$ACCEL/tests/gpgpu-perf-test.c" "$source" \
                -pthread -o "$ACCEL/build/gpgpu-perf-$transport"
        done
    fi
fi

tmp=$(mktemp "$ACCEL/build/rootfs-stage${PHASE}.XXXXXX.ext2")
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
    image_mkdir "${parent:-/}"
    # debugfs write 不覆盖已有文件，也不可靠地用进程退出码报告失败。
    if debugfs -R "stat $dst" "$tmp" 2>/dev/null | grep -q 'Inode:'; then
        debugfs -w -R "rm $dst" "$tmp" >/dev/null 2>&1
    fi
    debugfs -w -R "write $src $dst" "$tmp" >/dev/null 2>&1
    debugfs -R "stat $dst" "$tmp" 2>/dev/null | grep -q 'Inode:' || {
        echo "镜像写入失败: $dst" >&2
        exit 1
    }
    debugfs -R "dump $dst $STAGE/verify" "$tmp" >/dev/null 2>&1
    cmp -s "$src" "$STAGE/verify" || {
        echo "镜像内容校验失败: $dst" >&2
        exit 1
    }
}
image_mkdir /lib
image_mkdir /lib/modules
image_mkdir "/lib/modules/$RELEASE"
image_mkdir /usr
image_mkdir /usr/bin
image_mkdir /etc
image_mkdir /etc/modprobe.d
image_write "$ACCEL/configs/gpgpu-scheduler.conf" /etc/modprobe.d/gpgpu-scheduler.conf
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
if [[ $PHASE != 3a ]]; then
    image_write "$ACCEL/build/gpgpu-stage3b-bo-test" /usr/bin/gpgpu-stage3b-bo-test
    image_write "$ACCEL/scripts/guest阶段3B验收.sh" /usr/bin/gpgpu-stage3b-guest
fi
if [[ $PHASE == 3c || $PHASE == 3e || $PHASE == 3f ]]; then
    image_write "$ACCEL/build/gpgpu-stage3c-sched-test" /usr/bin/gpgpu-stage3c-sched-test
    image_write "$ACCEL/scripts/guest阶段3C验收.sh" /usr/bin/gpgpu-stage3c-guest
fi
if [[ $PHASE == 3e || $PHASE == 3f ]]; then
    image_write "$ACCEL/build/gpgpu-stage3e-vm-test" /usr/bin/gpgpu-stage3e-vm-test
    image_write "$ACCEL/build/gpgpu-stage3e-smoke" /usr/bin/gpgpu-stage3e-smoke
    image_write "$ACCEL/scripts/guest阶段3E验收.sh" /usr/bin/gpgpu-stage3e-guest
fi
if [[ $PHASE == 3f ]]; then
    image_write "$ACCEL/build/gpgpu-runtime-fd-test" /usr/bin/gpgpu-runtime-fd-test
    image_write "$ACCEL/build/gpgpu-stage3f-lifecycle-test" /usr/bin/gpgpu-stage3f-lifecycle-test
    image_write "$ACCEL/scripts/guest阶段3F验收.sh" /usr/bin/gpgpu-stage3f-guest
    if [[ ${PERF:-1} == 1 ]]; then
        image_write "$ACCEL/build/legacy-perf/gpgpu.ko" /gpgpu-perf-legacy.ko
        for transport in accel legacy; do
            image_write "$ACCEL/build/gpgpu-perf-$transport" "/usr/bin/gpgpu-perf-$transport"
        done
        image_write "$ACCEL/scripts/guest阶段3F性能.sh" /usr/bin/gpgpu-stage3p-guest
    fi
fi
mv "$tmp" "$IMAGE"
tmp=""
echo "guest 镜像: $IMAGE"
echo "内核镜像: $OUT/arch/x86/boot/bzImage"
echo "模块版本: $(modinfo -F vermagic "$OUT/drivers/accel/gpgpu/gpgpu_accel.ko")"
sha256sum "$IMAGE"
