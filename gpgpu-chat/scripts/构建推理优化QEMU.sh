#!/usr/bin/env bash
# host：单独构建推理版QEMU，保留原build/里的-O0调试版及其GDB体验。
# -O2只优化机器代码，禁止fast-math/改变K归约顺序或跳过GPUVM检查。
set -euo pipefail
CHAT=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(dirname "$(dirname "$CHAT")")
QEMU="$WORK/qemu-camp-2026-exper-Mryzyyzy"
OUT="$QEMU/build-inference"
mkdir -p "$OUT"
# 构建目录自带忽略规则，避免数千个本地产物出现在QEMU的Git Changes。
printf '*\n' > "$OUT/.gitignore"
cd "$OUT"
if [[ ! -f build.ninja ]]; then
    # 复用已安装的本地构建依赖，禁止隐式联网下载；x86用于聊天，riscv
    # 用于同一优化构建中的原camp与扩展QTest回归。
    "$QEMU/configure" --target-list=x86_64-softmmu,riscv64-softmmu \
      --enable-rust --disable-docs --disable-download \
      --python="$QEMU/build/pyvenv/bin/python3" --extra-cflags=-O2
fi
# 控制编译并发，给用户现有虚拟机留内存；可通过JOBS显式调整。
ninja -j "${JOBS:-6}" qemu-system-x86_64 qemu-system-riscv64
# 核对实际编译参数的最后一个-O选项，而不是仅看configure的意图。
python3 - "$OUT/compile_commands.json" <<'PY'
import json,shlex,sys
commands=json.load(open(sys.argv[1]))
for name in ('gpgpu_stream.c','gpgpu_operators.c','gpgpu_vm.c'):
    entry=next(c for c in commands if c['file'].endswith('/hw/gpgpu/'+name))
    flags=shlex.split(entry['command'])
    levels=[f for f in flags if f.startswith('-O')]
    if not levels or levels[-1]!='-O2' or any('fast-math' in f for f in flags):
        raise SystemExit('错误的推理构建参数：'+entry['command'])
    print(name+': effective optimization='+levels[-1])
PY
echo "推理版已构建：$OUT/qemu-system-x86_64"
