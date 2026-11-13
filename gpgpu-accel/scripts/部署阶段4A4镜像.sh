#!/usr/bin/env bash
# 从基础 rootfs 生成独立 4A4 镜像；使用既有 HMM 内核与独立构建的 4A4 模块。
set -euo pipefail
export TMPDIR=/tmp
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
OUT=${OUT:-/home/yzy/work/gpgpu/linux-7.2/build-gpgpu-4a3}
BUILD_DIR=${BUILD_DIR:-"$ACCEL/build/4a4-module"}
# 相对 BUILD_DIR 与 make -C gpgpu-accel 的约定一致，从驱动目录解释。
[[ $BUILD_DIR == /* ]] || BUILD_DIR="$ACCEL/$BUILD_DIR"
MODULE="$BUILD_DIR/gpgpu_accel.ko"
IMAGE=${IMAGE:-"$ACCEL/build/rootfs-stage4a4.ext2"}
ROOTFS=${ROOTFS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/images/rootfs.ext2}
CROSS=${CROSS:-/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc}

# 即使调用者覆盖 IMAGE，也不能误写基础镜像或已有阶段的标准镜像。
for protected in "$ROOTFS" "$ACCEL"/build/rootfs-stage{2,3a,3b,3c,3e,3f,3p,4a3}.ext2; do
    if [[ $(realpath -m "$IMAGE") == $(realpath -m "$protected") ]] ||
       [[ -e $IMAGE && -e $protected && $IMAGE -ef $protected ]]; then
        echo "4A4 目标镜像与受保护镜像相同: $protected" >&2
        exit 1
    fi
done
for option in HMM_MIRROR MMU_NOTIFIER; do
    rg -q "^CONFIG_${option}=y$" "$OUT/.config"
done
test -x "$CROSS"
if [[ ! -f $MODULE ]]; then
    echo "缺少 4A4 模块: $MODULE；请先 make -C $ACCEL KDIR=$OUT BUILD_DIR=$BUILD_DIR" >&2
    exit 1
fi
for source in gpgpu-userptr-test gpgpu-userptr-fault-test; do
    if [[ ! -f $ACCEL/tests/$source.c ]]; then
        echo "缺少验收源码: $ACCEL/tests/$source.c；请检查源码文件是否完整" >&2
        exit 1
    fi
done
command -v fuser >/dev/null
if [[ -e $IMAGE ]] && fuser -s "$IMAGE"; then
    echo "4A4 目标镜像正在使用，请先停止对应 QEMU" >&2
    exit 1
fi
mkdir -p "$ACCEL/build" "$(dirname "$IMAGE")"

# 临时部署和内容核验均使用 /tmp；完成前不发布半成品目标镜像。
TMP=$(mktemp -d "$TMPDIR/gpgpu-stage4a4.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
STAGED_IMAGE="$TMP/rootfs-stage4a4.ext2"
for source in gpgpu-userptr-test gpgpu-userptr-fault-test; do
    "$CROSS" -std=c11 -O2 -Wall -Wextra -Werror -D_GNU_SOURCE -pthread \
        -I"$STACK/include/uapi" "$ACCEL/tests/$source.c" -o "$ACCEL/build/$source"
done
# 复用既有模块依赖递归、版本核验、depmod 和 QUERY/layout/smoke 的交叉构建。
OUT="$OUT" IMAGE="$STAGED_IMAGE" ROOTFS="$ROOTFS" CROSS="$CROSS" PHASE=3e \
    bash "$ACCEL/scripts/部署阶段3A镜像.sh"
put() {
    # debugfs 不保证以非零退出报告写入失败，必须重新导出后逐字节比较。
    debugfs -w -R "rm $2" "$STAGED_IMAGE" >/dev/null 2>&1 || true
    debugfs -w -R "write $1 $2" "$STAGED_IMAGE" >/dev/null 2>&1
    rm -f "$TMP/verify"
    debugfs -R "dump $2 $TMP/verify" "$STAGED_IMAGE" >/dev/null 2>&1
    cmp "$1" "$TMP/verify"
}
# 基础部署只负责提供既有依赖模块；替换为独立目录中的新模块后重新生成依赖。
# 不回写 HMM 内核输出目录里的旧模块，保留旧阶段可重复部署的输入。
MODULE_STAGE="$TMP/modules"
mkdir -p "$MODULE_STAGE/lib"
debugfs -R "rdump /lib/modules $MODULE_STAGE/lib" "$STAGED_IMAGE" >/dev/null 2>&1
RELEASE=$(make -s -C "${KERNEL:-/home/yzy/work/gpgpu/linux-7.2}" O="$OUT" kernelrelease)
version=$(modinfo -F vermagic "$MODULE")
if [[ ${version%% *} != "$RELEASE" ]]; then
    echo "4A4 模块版本不匹配: $version，目标内核 $RELEASE" >&2
    exit 1
fi
module_rel="/lib/modules/$RELEASE/kernel/drivers/accel/gpgpu/gpgpu_accel.ko"
if [[ ! -f $MODULE_STAGE$module_rel ]]; then
    echo "基础部署未提供预期模块位置: $module_rel；检查内核树内模块与部署日志" >&2
    exit 1
fi
# 新模块若新增了基础镜像未部署的依赖，明确失败，不能留下不能 modprobe 的镜像。
for dependency in $(modinfo -F depends "$MODULE" | tr ',' ' '); do
    if [[ -z $(find "$MODULE_STAGE/lib/modules/$RELEASE" -name "$dependency.ko" -print -quit) ]]; then
        echo "4A4 镜像缺少依赖模块: $dependency" >&2
        exit 1
    fi
done
install -m 0644 "$MODULE" "$MODULE_STAGE$module_rel"
depmod -b "$MODULE_STAGE" -F "$OUT/System.map" "$RELEASE"
put "$MODULE_STAGE$module_rel" "$module_rel"
while IFS= read -r -d '' metadata; do
    put "$metadata" "${metadata#"$MODULE_STAGE"}"
done < <(find "$MODULE_STAGE/lib/modules/$RELEASE" -maxdepth 1 -type f -print0)
put "$ACCEL/build/gpgpu-userptr-test" /usr/bin/gpgpu-userptr-test
put "$ACCEL/build/gpgpu-userptr-fault-test" /usr/bin/gpgpu-userptr-fault-test
put "$ACCEL/scripts/guest阶段4A4验收.sh" /usr/bin/gpgpu-stage4a4-guest
# 发布前再次检查使用状态；不关闭 QEMU 镜像锁来绕过并发保护。
if [[ -e $IMAGE ]] && fuser -s "$IMAGE"; then
    echo "4A4 目标镜像正在使用，取消发布" >&2
    exit 1
fi
mv "$STAGED_IMAGE" "$IMAGE"
echo "4A4 guest 镜像: $IMAGE"
sha256sum "$IMAGE" "$OUT/arch/x86/boot/bzImage" "$MODULE"
