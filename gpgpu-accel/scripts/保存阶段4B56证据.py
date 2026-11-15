#!/usr/bin/env python3
"""校验双内核批量门禁，冻结原始证据和源码/产物hash；拒绝覆盖已有manifest。"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import re
import runpy
import shutil
import subprocess


def sha(path):
    # 镜像较大，分块读取，不能把整个ext2载入主机内存。
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def git(root, *args):
    return subprocess.check_output(["git", "-C", str(root), *args]).decode().strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path, help="运行阶段4B56全门禁.sh的RUN_DIR")
    parser.add_argument("output", type=Path, help="新证据目录；可包含此前的失败日志")
    args = parser.parse_args()
    stack = Path(__file__).resolve().parents[2]
    ws = stack.parent
    output = args.output.resolve()
    if (output / "manifest.json").exists():
        parser.error("该证据已冻结，请使用新目录，不倒填旧HEAD或hash")
    required = ["host.log", "runtime-host.log", "qtest.log", "compat-build.log", "no-hmm-build.log", "performance.json", "review-performance.json",
                "run-accel.log", "run-abi1.0.log", "run-legacy.log", "deploy-accel.log", "deploy-legacy.log", "all.log", "header-sync.log", "runtime-legacy-build.log"]
    required += [f"{kind}-{mode}.log" for kind in ("deploy", "guest") for mode in (0, 1)]
    for name in required:
        if not (args.run_dir / name).is_file():
            parser.error(f"缺少完整门禁日志: {name}")
    # 不信任手工总PASS；重新严格解析原始guest输出，包含18项策略/压力、3次重载、26项批量、14项单页、3项HMM和旧4A。
    runner = runpy.run_path(str(stack / "gpgpu-accel/scripts/运行阶段3B验收.py"))
    for mode in (0, 1):
        raw = (args.run_dir / f"guest-{mode}.log").read_bytes()
        parsed = runner["ReviewOutput"](bool(mode))
        parsed.feed(raw)
        if not parsed.passed(0) or "guest=通过，QEMU退出码=0".encode() not in raw:
            parser.error(f"最终guest或QEMU未通过: {mode}")
    # 旧accel ABI1.1/1.0和legacy cdev都必须在本轮真实启动，不能借用历史报告。
    for name, phase in (("run-accel.log","3f"),("run-abi1.0.log","3b"),("run-legacy.log","2")):
        raw=(args.run_dir/name).read_bytes(); old=runner["GuestOutput"](phase);old.feed(raw)
        if not old.passed(0) or "guest=通过，QEMU退出码=0".encode() not in raw:
            parser.error(f"旧链路未通过: {name}")
    if "4B56_ALL=PASS" not in (args.run_dir/"all.log").read_text(): parser.error("缺最终全门禁标记")
    perf=runpy.run_path(str(stack/"gpgpu-accel/scripts/汇总阶段4B56性能.py"))
    report=json.loads((args.run_dir/"performance.json").read_text())
    raw=(args.run_dir/"guest-0.log").read_text()
    if report["rows"]!=perf["parse"](raw) or report["extra_rows"]!=perf["parse_extra"](raw):
        parser.error("性能JSON与原始guest不一致")
    review_parser=runpy.run_path(str(stack/"gpgpu-accel/scripts/汇总阶段4AB复审.py"))
    reviewed=json.loads((args.run_dir/"review-performance.json").read_text())
    if reviewed["rows"]!=review_parser["parse"](raw): parser.error("复审A/B汇总与原始日志不一致")
    qtest = (args.run_dir / "qtest.log").read_text()
    counts = re.findall(r"--- GPGPU .*?: (\d+)/(\d+) tests passed", qtest)
    if counts != [(str(n), str(n)) for n in (17, 14, 49, 35, 6, 8)]:
        parser.error("QTest必须实际通过17/14/49/35/6/8题")
    if re.search(r"(?m)^(not ok|Bail out!)", qtest):
        parser.error("QTest含失败记录")
    host = (args.run_dir / "host.log").read_text()
    if re.findall(r"Ran (\d+) tests", host) != ["39", "3", "3", "4", "8", "14"] or host.count("\nOK\n") != 6:
        parser.error("主机71项自测不完整")
    if (ws/"linux-7.2/include/uapi/drm/gpgpu_accel.h").read_bytes()!=(stack/"include/uapi/drm/gpgpu_accel.h").read_bytes():
        parser.error("Linux安装源UAPI未同步，禁止冻结过期副本")
    if "4B56_UAPI_CANONICAL_AND_INSTALLED=PASS" not in (args.run_dir/"header-sync.log").read_text():
        parser.error("未核对headers_install生成的用户头")
    runtime=(args.run_dir/"runtime-host.log").read_text()
    if "runtime完成单测通过" not in runtime or "runtime managed契约通过" not in runtime:
        parser.error("runtime完成/managed两组契约未实际运行")
    # 先确定所有产物存在；显式保存两种实际.config，不能只保存计划配置fragment。
    # 模块和镜像按本次RUN_DIR定位，不借用可能已被另一次构建覆盖的全局默认。
    artifacts = [args.run_dir/name for name in (
        "modules-0/gpgpu_accel.ko", "modules-1/gpgpu_accel.ko", "compat-module/gpgpu_accel.ko", "no-hmm-module/gpgpu_accel.ko",
        "rootfs-stage4b56.ext2", "rootfs-stage4b56-debug.ext2")]
    artifacts += [stack/f"gpgpu-accel/build/{name}" for name in (
        "gpgpu-policy-test", "gpgpu-migrate-test", "gpgpu-private-test", "4b0-selftests/hmm-tests",
        "gpgpu-managed-test", "gpgpu-private-compute-test", "gpgpu-private-review-test")]
    for mode, directory in enumerate(("build-gpgpu-4b0", "build-gpgpu-4b0-debug")):
        root = ws / "linux-7.2" / directory
        config = (root / ".config").read_text()
        flags = ["DEVICE_PRIVATE", "ZONE_DEVICE", "DEVICE_MIGRATION", "HMM_MIRROR"]
        if mode:
            flags += ["KASAN", "PROVE_LOCKING"]
        if any(f"CONFIG_{flag}=y\n" not in config for flag in flags) or "CONFIG_TEST_HMM=m\n" not in config:
            parser.error(f"实际内核配置不符: {directory}")
        artifacts += [root / ".config", root / "arch/x86/boot/bzImage", root / "lib/test_hmm.ko"]
    artifacts += [ws / "qemu-camp-2026-exper-Mryzyyzy/build" / name
                  for name in ("qemu-system-x86_64", "qemu-system-riscv64", "tests/qtest/qos-test")]
    artifacts.append(ws / "linux-7.2/include/uapi/drm/gpgpu_accel.h")
    artifacts.append(stack / "gpgpu-accel/build/4b0-headers/include/drm/gpgpu_accel.h")
    artifacts += [args.run_dir/name for name in ("rootfs-accel.ext2","rootfs-legacy.ext2")]
    for path in artifacts:
        if not path.is_file():
            parser.error(f"产物缺失: {path}")
    output.mkdir(parents=True, exist_ok=True)
    for name in required:
        shutil.copyfile(args.run_dir / name, output / name)
    for mode, directory in enumerate(("build-gpgpu-4b0", "build-gpgpu-4b0-debug")):
        shutil.copyfile(ws / "linux-7.2" / directory / ".config", output / f"kernel-{mode}.config")
    repositories, sources = {}, {}
    for key, root in {"software": stack, "guide": ws / "GPU-guide",
                      "qemu": ws / "qemu-camp-2026-exper-Mryzyyzy"}.items():
        repositories[key] = {"path": str(root), "head": git(root, "rev-parse", "HEAD"),
                             "dirty": git(root, "status", "--short")}
        files = git(root, "ls-files", "-z", "--cached", "--others", "--exclude-standard").split("\0")
        for name in sorted(set(filter(None, files))):
            path = root / name
            if not path.is_file() or "实验记录/" in name or "__pycache__" in path.parts or path.suffix == ".pyc":
                continue
            if key == "qemu" and not (name.startswith(("hw/gpgpu/", "tests/qtest/gpgpu")) or name == "Makefile.camp"):
                continue
            if key == "software" and not name.startswith(("gpgpu-accel/", "gpgpu-runtime/", "include/", "docs/", "README.md")):
                continue
            sources[f"{key}/{name}"] = sha(path)
    # 冻结HEAD及dirty源码hash：未提交的实现也有可核验身份，但不伪装成已提交代码。
    result = {"created_utc": datetime.now(timezone.utc).isoformat(), "repositories": repositories,
              "sources": sources, "artifacts": [{"path": str(p.resolve()), "bytes": p.stat().st_size,
                                                   "sha256": sha(p)} for p in artifacts],
              "evidence": {str(p.relative_to(output)): sha(p) for p in sorted(output.rglob("*")) if p.is_file()},
              "limits": ["本轮未commit/push，源码hash固定dirty工作区；不改历史manifest",
                         "实验默认关闭，CAP_SYS_ADMIN；低于2GiB匿名4KiB页，单范围最多1MiB/单managed租期",
                         "PRIVATE GPU PTE和按需迁入真实执行，容量不足SYSTEM；不是shadow或PCIe PRI/SVA",
                         "默认8MiB VRAM及同量应急RAM保留；标准64页池，非净RAM节省",
                         "normal性能972+270样本；连续1MiB分16页dispatch，计时包含全部提交；16MiB明确不支持",
                         "CPU进程计时不包含独立worker全部开销；QEMU不是物理GPU带宽，故障注入不是物理热拔/全局OOM证明"]}
    (output / "manifest.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n")
    print(f"4B56证据冻结：{len(sources)}源码、{len(artifacts)}产物、{len(result['evidence'])}证据")


if __name__ == "__main__":
    main()
