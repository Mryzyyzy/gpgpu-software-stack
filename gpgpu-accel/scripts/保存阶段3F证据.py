#!/usr/bin/env python3
"""收集文本日志/配置和二进制hash，不把大型内核、镜像或构建目录放进Git。"""
import datetime
import hashlib
import json
import pathlib
import shutil
import subprocess
import sys


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def main():
    stack = pathlib.Path(__file__).resolve().parents[2]
    ws = stack.parent
    out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else stack / "docs/实验记录/阶段3F"
    out.mkdir(parents=True, exist_ok=True)
    build = stack / "gpgpu-accel/build"
    logs = [build / name for name in ("stage3f-guest.log", "stage3f-debug-guest.log",
            "stage3f-perf-guest.log", "stage2-guest.log", "stage3f-qtest.log")]
    logs += [ws / "qemu-camp-2026-exper-Mryzyyzy/build/gpgpu-gpuvm.log"]
    if out.name == "阶段3复审":
        logs += [p for p in (build / "review-host-sanitizers-native.log",
                            build / "review-host-check.log", build / "review-scoring-check.log") if p.exists()]
    for log in logs:
        shutil.copyfile(log, out / log.name)
    qtest_logs = out / "QTest逐题"
    if out.name == "阶段3复审":
        qtest_logs.mkdir(exist_ok=True)
        for log in (ws / "qemu-camp-2026-exper-Mryzyyzy/build").glob("gpgpu-*.log"):
            if "__review_" not in log.name:
                shutil.copyfile(log, qtest_logs / log.name)
    failed = out / "失败日志"
    failed.mkdir(exist_ok=True)
    for log in build.glob("stage3f-fail-*.log"):
        shutil.copyfile(log, failed / log.name)
    # 复审保留修复前和中间尝试，绝不覆盖历史3F验收目录。
    if out.name == "阶段3复审":
        for pattern in ("review-before*.log", "review-after-fence*.log", "review-inline-lock-before.log",
                        "review-host-sanitizers.log",
                        "review-budget-deadline-before.log",
                        "review-qtest-scoring-before.log",
                        "stage3c-*failure.log", "stage3e-fail-*.log"):
            for log in build.glob(pattern):
                shutil.copyfile(log, failed / log.name)
    binaries = [ws / "qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64",
        build / "rootfs-stage3f.ext2", build / "rootfs-stage3f-debug.ext2",
        build / "rootfs-stage2.ext2", build / "gpgpu-perf-accel", build / "gpgpu-perf-legacy"]
    for suffix in ("build", "build-gpgpu-debug"):
        kernel = ws / "linux-7.2" / suffix
        shutil.copyfile(kernel / ".config", out / (suffix + ".config"))
        binaries += [kernel / "arch/x86/boot/bzImage", kernel / "drivers/accel/gpgpu/gpgpu_accel.ko"]
    sources, revisions = {}, {}
    for repo in (stack, ws / "qemu-camp-2026-exper-Mryzyyzy", ws / "GPU-guide"):
        revisions[repo.name] = subprocess.check_output(["git", "-C", str(repo), "rev-parse", "HEAD"], text=True).strip()
        paths = subprocess.check_output(["git", "-C", str(repo), "ls-files", "-z", "--cached", "--others", "--exclude-standard"]).decode().split("\0")
        # 文档随后可能补充结论，hash范围只冻结本次代码/测试/脚本/配置。
        for relative in paths:
            path = repo / relative
            if repo.name.startswith("qemu-") and not (relative.startswith("hw/gpgpu/") or
                relative.startswith("tests/qtest/gpgpu-") or relative == "Makefile.camp"):
                continue
            if path.is_file() and (path.suffix in (".c", ".h", ".py", ".sh", ".config", ".conf")
                                  or path.name in ("Makefile", "Makefile.camp", "Kconfig")):
                if not relative.startswith("docs/实验记录/"):
                    sources[str(path.relative_to(ws))] = digest(path)
    manifest = {
        "collected_at": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "note": "revision为提交基线；存在未提交实现，以source_sha256及binary_sha256冻结本轮产物。",
        "revisions": revisions, "source_sha256": sources,
        "binary_sha256": {str(p.relative_to(ws)): digest(p) for p in binaries},
        "module_vermagic": {str(p.relative_to(ws)): subprocess.check_output(
            ["modinfo", "-F", "vermagic", str(p)], text=True).strip()
            for p in binaries if p.suffix == ".ko"},
        "logs_sha256": {p.name: digest(p) for p in logs},
        "failure_logs_sha256": {p.name: digest(p) for p in sorted(failed.glob("*.log"))},
        "qtest_logs_sha256": {p.name: digest(p) for p in sorted(qtest_logs.glob("*.log"))},
        "environment": {"accelerator": "TCG", "vcpus": 2, "ram": "2G", "machine": "q35,hpet=off",
            "gpu": "1234:1337 experimental-gpuvm=on (阶段2默认ABI1.0)",
            "correctness_gpu_count": 3, "performance_gpu_count": 1,
            "performance": "3 rounds, 3 warmups + 21 samples; nearest-rank P95/P99; no outlier removal"},
    }
    (out / "manifest.json").write_text(json.dumps(manifest, ensure_ascii=False, indent=2) + "\n")
    print(f"日志、配置与hash已保存：{out}")


if __name__ == "__main__":
    main()
