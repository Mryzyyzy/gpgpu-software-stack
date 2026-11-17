#!/usr/bin/env bash
# host：本轮限定门禁。全量模型很慢，依次执行，禁止把KASAN耗时与普通性能合并。
# 用法：bash .../运行阶段5B56全门禁.sh /tmp/一个不存在的新目录
set -euo pipefail
if [[ ${1:-} == --help ]]; then
 cat <<'HELP'
host用法：bash 运行阶段5B56全门禁.sh /tmp/一个不存在的新目录
需要已有冻结Qwen资产、参考venv与正常/诊断内核，不在此下载模型。
顺序执行真实MM/PRIVATE、tiny、完整诊断8步和普通六轮A/B；完整模型可能耗时数小时。
每个完整guest保持7200秒冻结预算；任何一步失败立即停止，保留所有日志。
HELP
 exit 0
fi
[[ $# == 1 ]] || { echo '请提供一个新日志目录；--help查看用途' >&2; exit 2; }
LLM=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$LLM")
WORK=$(dirname "$STACK")
RUN=${1:?请提供一个不存在的新日志目录}
[[ ! -e "$RUN" ]] || { echo '拒绝覆盖已有证据' >&2; exit 1; }
mkdir -p "$RUN"
# 每一步保留完整编译/host原始日志，失败立即停止，不提供skip后打印总PASS。
make -C "$STACK/gpgpu-runtime" check > "$RUN/runtime.log" 2>&1
make -C "$LLM" check > "$RUN/llm-host.log" 2>&1
make -C "$LLM" check-lifetime > "$RUN/lifetime-host.log" 2>&1
make -C "$STACK/gpgpu-accel/tests" check > "$RUN/kmd-host.log" 2>&1
make -C "$STACK/gpgpu-ops" check > "$RUN/ops-host.log" 2>&1
make -C "$WORK/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay test-gpgpu-maint test-gpgpu-access > "$RUN/qtest.log" 2>&1
# 使用固定参考环境；不在本入口安装依赖/下载模型或重新做精度校准。
PY="$LLM/build/reference-venv/bin/python"
if [[ ! -f "$LLM/build/5b56/fragment-v2/fragment.bin" ]]; then
 "$PY" "$LLM/tools/qwen_managed_fragment.py" --output "$LLM/build/5b56/fragment-v2" > "$RUN/fragment.log" 2>&1
fi
bash "$LLM/scripts/部署阶段5B56镜像.sh" > "$RUN/deploy-normal.log" 2>&1
DIAGNOSTIC=1 bash "$LLM/scripts/部署阶段5B56镜像.sh" > "$RUN/deploy-debug.log" 2>&1
run() {
 local name=$1 suite=$2;shift 2
 python3 "$LLM/scripts/运行阶段5B56验收.py" --suite "$suite" --log "$RUN/$name.log" "$@" > "$RUN/$name-runner.log" 2>&1
}
for round in 0 1 2; do run "managed-$round" managed; done
run managed-debug managed --diagnostic
run life-normal life
run life-debug life --diagnostic
run regression-normal regression
run regression-debug regression --diagnostic
# 先用真实诊断内核核对8步；成功后才开始独立普通guest的三轮交错A/B。
run direct-tiny tiny
run direct-tiny-debug tiny --diagnostic
run perf-debug perf --diagnostic
run perf-normal perf
python3 "$LLM/tools/qwen_performance_report.py" --log "$RUN/perf-normal.log" --output "$RUN/report" > "$RUN/report.log" 2>&1
"$PY" "$LLM/tools/qwen_decode_performance.py" --log "$RUN/perf-normal.log" --output "$RUN/gpu-text-decode.json" > "$RUN/decode.log" 2>&1
"$PY" "$LLM/tools/qwen_host_phases.py" --output "$RUN/host-phases" > "$RUN/host-phases.log" 2>&1
echo '5B56_COMPLETE_GATE=PASS'
