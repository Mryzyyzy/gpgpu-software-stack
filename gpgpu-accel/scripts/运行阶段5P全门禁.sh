#!/usr/bin/env bash
# host：每轮唯一RUN_DIR，日志不覆写；历史rootfs只作为只读复制来源。
set -euo pipefail
ACCEL=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$ACCEL")
WORK=$(dirname "$STACK")
RUN_DIR=${RUN_DIR:?请指定尚不存在的绝对RUN_DIR}
mkdir "$RUN_DIR"
RUN_DIR=$(cd "$RUN_DIR" && pwd)
bash "$ACCEL/scripts/部署阶段5P镜像.sh" > "$RUN_DIR/deploy.log" 2>&1
DIAGNOSTIC=1 bash "$ACCEL/scripts/部署阶段5P镜像.sh" > "$RUN_DIR/deploy-debug.log" 2>&1
make -C "$ACCEL/tests" check > "$RUN_DIR/host.log" 2>&1
make -C "$STACK/gpgpu-runtime" check > "$RUN_DIR/runtime.log" 2>&1
make -C "$STACK/gpgpu-runtime" TRANSPORT=legacy > "$RUN_DIR/legacy-build.log" 2>&1
for round in 1 2 3; do
  python3 "$ACCEL/scripts/验证阶段5P设备.py" > "$RUN_DIR/device-$round.log" 2>&1
done
run_guest() { python3 "$ACCEL/scripts/运行阶段5P验收.py" "$@"; }
for size in 64M 1G 8G 16G; do
  run_guest --size "$size" --log "$RUN_DIR/guest-$size.log"
done
run_guest --size 8G --diagnostic --log "$RUN_DIR/guest-debug.log"
deps='modprobe gpu-sched sched_policy=0 && modprobe drm_exec && modprobe drm_gpuvm'
run_guest --zero-fail-after 1 --log "$RUN_DIR/guest-zero-failure.log" \
  --command "$deps && insmod /gpgpu_accel.ko && /gpgpu-vram-test --zero-failure"
run_guest --log "$RUN_DIR/guest-unbind.log" \
  --command "$deps && insmod /gpgpu_accel.ko && /gpgpu-vram-test --unbind"
private_tests='/usr/bin/gpgpu-private-compute-test && /usr/bin/gpgpu-managed-test private && /usr/bin/gpgpu-managed-test demand'
run_guest --size 64M --legacy --log "$RUN_DIR/guest-old-private.log" \
  --command "$deps && insmod /gpgpu_accel.ko private_migrate=1 migration_pages=64 migration_lru=1 && $private_tests"
run_guest --size 8G --log "$RUN_DIR/guest-high-private.log" \
  --command "$deps && insmod /gpgpu_accel.ko private_migrate=1 migration_pages=64 migration_lru=1 migration_high=1 && $private_tests"
make -C "$ACCEL" KDIR="$WORK/linux-7.2/build" BUILD_DIR="$ACCEL/build/5p/module-nohmm" W=1 -j4 > "$RUN_DIR/nohmm-build.log" 2>&1
# QTest需要本地Unix套接字，受限环境运行时由执行权限层授予该能力。
make -C "$WORK/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp \
  test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay test-gpgpu-maint test-gpgpu-access \
  > "$RUN_DIR/qtest.log" 2>&1
echo '5P_ALL=PASS'
