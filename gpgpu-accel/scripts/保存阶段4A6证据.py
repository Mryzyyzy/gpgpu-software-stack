#!/usr/bin/env python3
"""冻结4A-6/7原始日志、源码/模块/镜像hash与当时Git状态；不重写已有manifest。"""
import argparse
from datetime import datetime, timezone
import hashlib
import json
from pathlib import Path
import shutil
import runpy
import subprocess


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def git(root, *args):
    return subprocess.check_output(["git", "-C", str(root), *args]).decode().strip()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("run_dir", type=Path, help="运行阶段4A7回归.sh的RUN_DIR")
    parser.add_argument("output", type=Path, help="新的归档目录；含manifest则拒绝覆盖")
    args = parser.parse_args()
    stack = Path(__file__).resolve().parents[2]
    ws = stack.parent
    output = args.output.resolve()
    if (output / "manifest.json").exists():
        parser.error("该证据已冻结，请选择新目录，不倒填旧HEAD/hash")
    output.mkdir(parents=True, exist_ok=True)
    # 这些必须全部存在。失败运行不能只有一份总PASS文本便伪装成完整门禁。
    required = ("host.log", "runtime-host.log", "qtest.log", "guest-0.log", "guest-1.log",
                "deploy-0.log", "deploy-1.log", "performance.json", "accel-abi1.1.log",
                "accel-abi1.0.log", "legacy.log", "deploy-accel.log", "deploy-legacy.log",
                "run-accel.log", "run-abi1.0.log", "run-legacy.log")
    for name in required:
        source = args.run_dir / name
        if not source.is_file():
            parser.error(f"缺少证据: {source}")
    # 用当前严格parser重新消费最终原始串口，归档不信任手工添加的总PASS。
    runner = runpy.run_path(str(stack / "gpgpu-accel/scripts/运行阶段3B验收.py"))
    for name, summary, phase, debug in (("guest-0.log", "guest-0.log", "4a6", False),
            ("guest-1.log", "guest-1.log", "4a6", True),
            ("accel-abi1.1.log", "run-accel.log", "3f", False),
            ("accel-abi1.0.log", "run-abi1.0.log", "3b", False),
            ("legacy.log", "run-legacy.log", "2", False)):
        raw = (args.run_dir / name).read_bytes()
        parsed = runner["GuestOutput"](phase, debug)
        parsed.feed(raw)
        # --log只保存原始串口，QEMU退出码写在runner的stdout中；二者成对校验。
        # 不能要求原始串口自己打印QEMU进程退出码，也不能只相信stdout总成功。
        summary_bytes = (args.run_dir / summary).read_bytes()
        if not parsed.passed(0) or "guest=通过，QEMU退出码=0".encode() not in summary_bytes:
            parser.error(f"原始验收未通过: {name}")
    perf = runpy.run_path(str(stack / "gpgpu-accel/scripts/汇总阶段4A6性能.py"))
    perf["parse"]((args.run_dir / "guest-0.log").read_text())
    for name in required:
        shutil.copyfile(args.run_dir / name, output / name)
    repositories = {}
    sources = {}
    roots = {"software": stack, "guide": ws / "GPU-guide",
             "qemu": ws / "qemu-camp-2026-exper-Mryzyyzy"}
    for key, root in roots.items():
        repositories[key] = {"path": str(root), "head": git(root, "rev-parse", "HEAD"),
                             "dirty": git(root, "status", "--short")}
        # 软件与guide列出本轮代码/文档。历史大日志/构建产物不是源码；QEMU只取设备和测题。
        files = subprocess.check_output(["git", "-C", str(root), "ls-files", "-z", "--cached",
                                         "--others", "--exclude-standard"]).decode().split("\0")
        for name in set(filter(None, files)):
            path = root / name
            if not path.is_file() or "实验记录/" in name:
                continue
            if key == "qemu" and not (name.startswith("hw/gpgpu/") or
                    name.startswith("tests/qtest/gpgpu") or name == "Makefile.camp"):
                continue
            if key == "software" and not (name.startswith(("gpgpu-accel/", "gpgpu-runtime/", "include/")) or
                    name in ("README.md", "docs/README.md", "docs/02-接口协议/03-gpgpu-accel-uapi-v1.md", "docs/03-实现与复审/阶段4-统一内存/05-阶段4A6-4A7实现记录.md")):
                continue
            sources[f"{key}/{name}"] = sha(path)
    artifacts = []
    paths = [stack / f"gpgpu-accel/build/{name}" for name in (
        "4a6-module/gpgpu_accel.ko", "4a6-debug-module/gpgpu_accel.ko",
        "4a7-nohmm-module/gpgpu_accel.ko", "rootfs-stage4a6.ext2", "rootfs-stage4a6-debug.ext2",
        "gpgpu-managed-test", "gpgpu-managed-lifecycle-test")]
    for directory in ("build-gpgpu-4a3", "build-gpgpu-4a5-debug", "build"):
        paths += [ws / f"linux-7.2/{directory}/.config", ws / f"linux-7.2/{directory}/arch/x86/boot/bzImage"]
    paths += [args.run_dir / "rootfs-accel.ext2", args.run_dir / "rootfs-legacy.ext2",
              ws / "qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64",
              ws / "linux-7.2/include/uapi/drm/gpgpu_accel.h"]
    for path in paths:
        if not path.is_file():
            parser.error(f"缺少产物: {path}")
        artifacts.append({"path": str(path.resolve()), "bytes": path.stat().st_size, "sha256": sha(path)})
    evidence = {str(p.relative_to(output)): sha(p) for p in output.rglob("*")
                if p.is_file() and p.name != "manifest.json"}
    result = {"created_utc": datetime.now(timezone.utc).isoformat(), "repositories": repositories,
              "sources": sources, "artifacts": artifacts, "evidence": evidence,
              "limits": ["HEAD为验收时基线，dirty源码由hash固定；本轮未commit/push", "4B迁移未实现", "低地址1MiB/单范围单租期", "不重新计算或覆盖历史manifest"]}
    (output / "manifest.json").write_text(json.dumps(result, ensure_ascii=False, indent=2)+"\n")
    print(f"4A6/7证据冻结：{len(sources)}源码、{len(artifacts)}产物、{len(evidence)}证据")


if __name__ == "__main__":
    main()
