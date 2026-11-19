#!/bin/sh
# guest init入口：依赖和模型只装载一次；业务数据不从串口登录提示中提取。
set -eu
[ "${1:-start}" = start ] || exit 0
mode=worker
for arg in $(cat /proc/cmdline); do
    case "$arg" in chat_mode=*) mode=${arg#chat_mode=};; esac
done
grep -q ' /sys/kernel/debug debugfs ' /proc/mounts || mount -t debugfs none /sys/kernel/debug
mkdir -p /model
mount -o ro /dev/vdb /model
modprobe gpu-sched sched_policy=0
modprobe drm_exec
modprobe drm_gpuvm
insmod /gpgpu_accel.ko
if grep -q ' kasan_report$' /proc/kallsyms && grep -q ' lock_acquire$' /proc/kallsyms; then
    echo '6_DIAGNOSTIC=KASAN_LOCKDEP'
else
    echo '6_DIAGNOSTIC=OFF'
fi
case "$mode" in
    worker|worker-verified|worker-snapshot|worker-tiny|worker-causal|worker-verified-causal|worker-pooled|worker-verified-pooled)
        # worker通过sysfs按name发现/dev/vport，不依赖枚举编号。
        binary=/gpgpu-chat-worker
        [ "$mode" != worker-verified ] || binary=/gpgpu-chat-worker-verified
        [ "$mode" != worker-snapshot ] || binary=/gpgpu-chat-worker-snapshot
        [ "$mode" != worker-causal ] || binary=/gpgpu-chat-worker-causal
        [ "$mode" != worker-verified-causal ] || binary=/gpgpu-chat-worker-verified-causal
        [ "$mode" != worker-pooled ] || binary=/gpgpu-chat-worker-pooled
        [ "$mode" != worker-verified-pooled ] || binary=/gpgpu-chat-worker-verified-pooled
        model=/model/model.gpq
        boot=/model/chat-model.bin
        if [ "$mode" = worker-tiny ]; then
            binary=/gpgpu-chat-worker-tiny;model=/chat-tiny.bin;boot=/chat-tiny-boot.bin
            echo '6_MODEL_KIND=tiny-diagnostic-not-Instruct'
        fi
        # init不能等长推理阻塞启动；独立监督进程在worker正常收尾后采集
        # 全局驱动资源。这与worker自身的engine_closed是两种证据。
        (
            rc=0
            "$binary" --model "$model" --manifest "$boot" --port gpgpu.chat &
            pid=$!;echo "$pid" > /run/gpgpu-chat.pid
            wait "$pid" || rc=$?
            echo "6_WORKER_EXIT=$rc"
            cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats
            grep -E 'MemAvailable|MemFree|Slab' /proc/meminfo
            echo '6_WORKER_RESOURCES_END'
        ) &
        ;;
    launch-cache-test|short|long|prefix-1|prefix-2|prefix-4|profile-prefill|long-causal|profile-causal)
        rc=0
        case "$mode" in
            launch-cache-test) /gpgpu-launch-cache-guest || rc=$?;;
            long-causal) /gpgpu-chat-numeric-causal /model/model.gpq /model/chat-model.bin /model/reference.bin long || rc=$?;;
            profile-causal) /gpgpu-chat-numeric-causal /model/model.gpq /model/chat-model.bin /chat-prefill-probe.bin || rc=$?;;
            profile-prefill) /gpgpu-chat-numeric-profile /model/model.gpq /model/chat-model.bin /chat-prefill-probe.bin || rc=$?;;
            prefix-*) /gpgpu-chat-numeric /model/model.gpq /model/chat-model.bin "/model/$mode.bin" || rc=$?;;
            *) /gpgpu-chat-numeric /model/model.gpq /model/chat-model.bin /model/reference.bin "$mode" || rc=$?;;
        esac
        echo "6_GUEST_RESULT=$rc"
        cat /sys/kernel/debug/accel/0000:00:04.0/gpgpu/stats
        # 数值验收自身结束后关机；交互worker由host在CLOSED之后退出QEMU。
        poweroff -f
        ;;
    *) echo '6_INIT_FAIL=unknown-mode';exit 2;;
esac
