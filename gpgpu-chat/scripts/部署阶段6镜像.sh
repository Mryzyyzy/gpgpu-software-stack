#!/usr/bin/env bash
# host：独立构建build/6-chat，旧5B/5-review根盘和权重均不覆盖。
set -euo pipefail
CHAT=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$CHAT")
WORK=$(dirname "$STACK")
if [[ ${1:-} == --help ]]; then
    echo '用法：bash 部署阶段6镜像.sh；DIAGNOSTIC=1构建诊断根盘，PROFILE=fp32构建FP32模型盘（默认mixed）。'
    exit 0
fi
[[ $# == 0 ]] || exit 2
profile=${PROFILE:-mixed}
[[ $profile == mixed || $profile == fp32 ]] || exit 2
suffix=
[[ ${DIAGNOSTIC:-0} == 1 ]] && suffix=-debug
DEST="$CHAT/build/6-chat"
ASSETS="$STACK/gpgpu-llm/build/6-chat/$profile"
mkdir -p "$DEST"
[[ -f "$ASSETS/chat-model.bin" && -f "$ASSETS/reference.bin" ]] || { echo '先完成prepare_reference.py，不能部署部分资产' >&2;exit 1; }
make -C "$STACK/gpgpu-accel" KDIR="$WORK/linux-7.2/build-gpgpu-4b0$suffix" BUILD_DIR="$DEST/module$suffix" W=1 -j4
make -C "$CHAT" CC="$WORK/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc" BUILD_DIR="$DEST/programs$suffix" all
cp --reflink=auto "$STACK/gpgpu-accel/build/5-review/rootfs$suffix.ext2" "$DEST/rootfs$suffix.ext2.new"
put() {
    debugfs -w -R "rm $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1 || true
    debugfs -w -R "write $1 $2" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
    local check
    check=$(mktemp /tmp/gpgpu-chat-put.XXXXXX)
    debugfs -R "dump $2 $check" "$DEST/rootfs$suffix.ext2.new" >/dev/null 2>&1
    cmp "$1" "$check"
    rm -f "$check"
}
put "$DEST/module$suffix/gpgpu_accel.ko" /gpgpu_accel.ko
put "$DEST/programs$suffix/gpgpu-chat-worker" /gpgpu-chat-worker
put "$DEST/programs$suffix/gpgpu-chat-worker-verified" /gpgpu-chat-worker-verified
put "$DEST/programs$suffix/gpgpu-chat-worker-snapshot" /gpgpu-chat-worker-snapshot
put "$DEST/programs$suffix/gpgpu-chat-worker-causal" /gpgpu-chat-worker-causal
put "$DEST/programs$suffix/gpgpu-chat-worker-pooled" /gpgpu-chat-worker-pooled
put "$DEST/programs$suffix/gpgpu-chat-worker-verified-pooled" /gpgpu-chat-worker-verified-pooled
put "$DEST/programs$suffix/gpgpu-launch-cache-guest" /gpgpu-launch-cache-guest
put "$DEST/programs$suffix/gpgpu-chat-worker-verified-causal" /gpgpu-chat-worker-verified-causal
put "$DEST/programs$suffix/gpgpu-chat-numeric" /gpgpu-chat-numeric
put "$DEST/programs$suffix/gpgpu-chat-numeric-profile" /gpgpu-chat-numeric-profile
put "$DEST/programs$suffix/gpgpu-chat-numeric-causal" /gpgpu-chat-numeric-causal
python3 "$CHAT/scripts/prepare_probe.py"
put "$DEST/chat-prefill-probe.bin" /chat-prefill-probe.bin
put "$DEST/programs$suffix/gpgpu-chat-worker-tiny" /gpgpu-chat-worker-tiny
# tiny仅用于真实KASAN/lockdep生命周期测试，boot与产品模型身份隔离。
python3 "$CHAT/scripts/prepare_tiny.py"
put "$DEST/chat-tiny.bin" /chat-tiny.bin
put "$DEST/chat-tiny-boot.bin" /chat-tiny-boot.bin
# debugfs保留host权限；init脚本必须有执行位。
chmod +x "$CHAT/scripts/guest-start.sh"
put "$CHAT/scripts/guest-start.sh" /etc/init.d/S99gpgpu-chat
mv "$DEST/rootfs$suffix.ext2.new" "$DEST/rootfs$suffix.ext2"
# 模型盘独立只读，正常/诊断根盘共用同一份冻结数据。
truncate -s 4G "$DEST/model-$profile.ext2.new"
mke2fs -q -t ext2 -F -d "$ASSETS" "$DEST/model-$profile.ext2.new"
mv "$DEST/model-$profile.ext2.new" "$DEST/model-$profile.ext2"
sha256sum "$DEST/rootfs$suffix.ext2" "$DEST/model-$profile.ext2" "$DEST/programs$suffix/gpgpu-chat-worker"
