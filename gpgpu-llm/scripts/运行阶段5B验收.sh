#!/usr/bin/env bash
# host：阶段5B的统一入口。所有测试串行，模型盘只读，根盘每轮另建副本。
# 旧阶段证据先审计，当前产物再真实执行；二者不能互相代替。
set -euo pipefail
if [[ ${1:-} == --help ]]; then
 cat <<'HELP'
用法：bash 运行阶段5B验收.sh /tmp/一个不存在的新目录
需要已准备的Qwen冻结资产、正常/实际KASAN-lockdep内核、Buildroot工具链。
不联网下载、不覆盖旧实验、不跳过失败项。完整模型普通/诊断各8token，
每guest总预算7200秒；生命周期独立1800秒，设备watchdog保持原值。
完整模型与诊断可运行数小时，最后生成新的5B78证据和阶段覆盖索引。
HELP
 exit 0
fi
[[ $# == 1 && ! -e $1 ]] || { echo '需要一个不存在的新日志目录；--help查看要求' >&2;exit 2; }
LLM=$(cd "$(dirname "$0")/.." && pwd)
STACK=$(dirname "$LLM")
WORK=$(dirname "$STACK")
mkdir -p "$1"
RUN=$(cd "$1" && pwd)
# 显式保存每步退出状态；set -e使缺编译器、缺资产、缺sanitizer等直接失败。
python3 -B "$LLM/tools/qwen_stage5_evidence.py" --output "$RUN/history-final.json" > "$RUN/history-final.log" 2>&1
make -C "$STACK/gpgpu-runtime" check > "$RUN/runtime-final.log" 2>&1
make -C "$LLM" check > "$RUN/llm-host-final.log" 2>&1
make -C "$LLM" check-qwen-full > "$RUN/full-assets-final.log" 2>&1
make -C "$LLM" check-lifetime > "$RUN/sanitizer-final.log" 2>&1
make -C "$STACK/gpgpu-ops" check > "$RUN/ops-host-final.log" 2>&1
make -C "$STACK/gpgpu-accel/tests" check > "$RUN/kmd-host-final.log" 2>&1
make -C "$WORK/qemu-camp-2026-exper-Mryzyyzy" -f Makefile.camp test-gpgpu test-gpgpu-stage1 test-gpgpu-gpuvm test-gpgpu-replay test-gpgpu-maint test-gpgpu-access > "$RUN/qtest-final.log" 2>&1
python3 -B "$LLM/tools/qwen_qtest_evidence.py" --output-dir "$RUN/qtest-leaves" > "$RUN/qtest-leaves.log" 2>&1
python3 -B "$LLM/tests/device_recovery.py" > "$RUN/device-final.log" 2>&1
# 新build/5b78不覆盖旧5B34、5B56；每个真实put均dump/cmp确认部署字节。
bash "$LLM/scripts/部署阶段5B78镜像.sh" > "$RUN/deploy-normal-final.log" 2>&1
DIAGNOSTIC=1 bash "$LLM/scripts/部署阶段5B78镜像.sh" > "$RUN/deploy-debug-final.log" 2>&1
for mode in normal debug; do
 args=();[[ $mode == normal ]] || args+=(--diagnostic)
 for suite in recovery core-life start-life managed regression tiny full; do
  python3 "$LLM/scripts/运行阶段5B78验收.py" --suite "$suite" "${args[@]}" \
   --log "$RUN/$suite-$mode-final.log" > "$RUN/$suite-$mode-final-runner.log" 2>&1
 done
done
# collector再次判定全部原始日志及实际根盘内ELF，不只相信runner的JSON结论。
python3 "$LLM/scripts/收集阶段5B78证据.py" --run-dir "$RUN" --output "$RUN/evidence" > "$RUN/freeze.log" 2>&1
echo '5B_COMPLETE_GATE=PASS'
