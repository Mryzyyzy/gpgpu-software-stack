#!/usr/bin/env python3
"""真正重跑当前生产导出器的 host 复现门禁，主脚本只依赖 Python 标准库。

用法：python3 -B tests/test_qwen_full_repro.py --run-dir /tmp/qwen-repro-new
--run-dir 必需，且包含同名目录、文件或符号链接在内的任何已有路径均不能复用。
脚本使用 build/reference-venv/bin/python，依次导出 FP32 与 ranked40 mixed；
两者的目标 basename 固定为 model.gpq，不能因临时命名改变 manifest 身份。

model.json 与 config/qwen-full-{fp32,mixed}-assets-v1.json 逐字节比较，
绝不把 JSON 解析后重新序列化或用可选字段默认值抹平 missing/null 的区别。
模型大文件的长度和 SHA256 使用正式 config 中的固定值，按有界块流式计算。
本门禁不会复用 build/5b34 的成品，因而可以发现只检查缓存资产时漏掉的工具变化。

全部新产物、export.log、repro.log 和 report.json 均留在 run-dir。
失败不清理、不重试覆盖、不生成总 PASS；不会修改源资产或正式 config。
不调用 GPU、QEMU、网络下载或构建命令。执行本脚本会真实导出约 2.7 GB 模型。
"""

import argparse
from datetime import datetime, timezone
import hashlib
import json
import math
import os
import pathlib
import shlex
import subprocess
import sys
import time


ROOT = pathlib.Path(__file__).resolve().parents[1]
CHUNK_BYTES = 4 << 20
PROFILES = (("fp32", "fp32"), ("mixed", "mixed-ranked40"))


def timestamp():
    return datetime.now(timezone.utc).isoformat()


def file_digest(path):
    """长度也取自实际读取量；大模型始终最多保留一个 4 MiB 数据块。"""
    digest = hashlib.sha256()
    size = 0
    with path.open("rb") as source:
        for block in iter(lambda: source.read(CHUNK_BYTES), b""):
            size += len(block)
            digest.update(block)
    return {"bytes": size, "sha256": digest.hexdigest()}


def byte_identity(raw):
    return {"bytes": len(raw), "sha256": hashlib.sha256(raw).hexdigest()}


def save_report(path, report):
    """在本次新目录内原子替换报告，导出进行中也保留 RUNNING 状态。"""
    temporary = path.with_suffix(".json.tmp")
    temporary.write_text(json.dumps(report, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    temporary.replace(path)


def frozen_manifests():
    """两个正式 manifest 均先读取并快照，再启动任何一次导出。"""
    frozen = {}
    for profile, _ in PROFILES:
        path = ROOT / f"config/qwen-full-{profile}-assets-v1.json"
        raw = path.read_bytes()
        manifest = json.loads(raw)
        container = manifest["container"]
        if manifest["format"] != "gpgpu-qwen-assets-v2" or container["name"] != "model.gpq":
            raise ValueError(f"正式 manifest 格式或容器名异常: {path}")
        if manifest["capacity"] != 256:
            raise ValueError(f"本复现门禁要求冻结 capacity=256: {path}")
        if profile == "fp32":
            if manifest["profile"] != "fp32" or manifest["policy"] is not None:
                raise ValueError(f"FP32 正式 manifest 的 profile/policy 不符: {path}")
        else:
            selection = manifest["precision_selection"]["int4_tensors"]
            if (manifest["profile"] != "mixed-int4-bf16" or manifest["policy"] != "ranked" or
                    len(selection) != 40 or len(set(selection)) != 40):
                raise ValueError(f"mixed 正式 manifest 不是 ranked40: {path}")
        if (type(container["bytes"]) is not int or container["bytes"] <= 0 or
                len(container["sha256"]) != 64 or len(bytes.fromhex(container["sha256"])) != 32):
            raise ValueError(f"正式 manifest 的模型长度或摘要异常: {path}")
        frozen[profile] = {"path": path, "raw": raw, "container": container}
    return frozen


def run_profile(profile, directory, run_dir, options, frozen, producer, entry, log):
    """真实导出与两项身份比较全部成功，才允许该 profile 标为 PASS。"""
    output_dir = run_dir / directory
    output_dir.mkdir()
    target = output_dir / "model.gpq"
    export_log = output_dir / "export.log"
    command = [str(producer["python"]), "-B", "-u", str(producer["exporter"]),
               "--source", str(options.source), "--output", str(target),
               "--profile", profile, "--capacity", "256"]
    if profile == "mixed":
        command += ["--policy", "ranked", "--int4-count", "40", "--ranking", str(producer["ranking"])]
    else:
        command += ["--policy", "mlp"]
    entry.update({"command": command, "export_log": str(export_log), "output": str(target),
                  "manifest_expected": {"path": str(frozen["path"]), **byte_identity(frozen["raw"])},
                  "container_expected": frozen["container"]})
    log(f"开始导出 {profile}: {shlex.join(command)}")
    # 不使用 shell，不复用缓存；同时清除优化开关，保留生产导出器的 assert 校验。
    environment = os.environ.copy()
    environment.pop("PYTHONOPTIMIZE", None)
    with export_log.open("wb") as capture:
        capture.write(("命令: " + shlex.join(command) + "\n").encode("utf-8"))
        capture.flush()
        result = subprocess.run(command, cwd=ROOT, env=environment, stdout=capture,
                                stderr=subprocess.STDOUT, timeout=options.timeout)
    entry["export_returncode"] = result.returncode
    if result.returncode != 0:
        raise RuntimeError(f"{profile} 导出器退出码为 {result.returncode}，详见 {export_log}")

    # 这里直接比较生产工具落盘的原始字节，不对其 JSON 做键排序、字段补齐或规范化。
    # 即使二进制完全一致，新增 precision_selection:null 也必须导致本项失败。
    actual_raw = target.with_suffix(".json").read_bytes()
    manifest_equal = actual_raw == frozen["raw"]
    entry["manifest_actual"] = byte_identity(actual_raw)
    entry["manifest_bytes_equal"] = manifest_equal
    errors = []
    if not manifest_equal:
        first_difference = next((index for index, (actual, expected) in enumerate(zip(actual_raw, frozen["raw"]))
                                 if actual != expected), min(len(actual_raw), len(frozen["raw"])))
        entry["manifest_first_difference"] = first_difference
        errors.append(f"model.json 与正式 manifest 字节不同，首个差异 offset={first_difference}")

    # 即使 JSON 已不同，仍计算模型摘要，报告“仅 JSON 回归”还是二进制也改变。
    # 预期值绝不从本次导出的 model.json 取，避免生成器与测试相互自证。
    log(f"{profile} 导出完成，开始流式核对模型长度与 SHA256")
    actual_container = file_digest(target)
    entry["container_actual"] = actual_container
    wanted = frozen["container"]
    size_equal = actual_container["bytes"] == wanted["bytes"]
    hash_equal = actual_container["sha256"] == wanted["sha256"]
    entry["container_bytes_equal"] = size_equal
    entry["container_sha256_equal"] = hash_equal
    if not size_equal:
        errors.append(f"模型字节数不同: 实际 {actual_container['bytes']}，冻结 {wanted['bytes']}")
    if not hash_equal:
        errors.append(f"模型 SHA256 不同: 实际 {actual_container['sha256']}，冻结 {wanted['sha256']}")
    if errors:
        entry["errors"].extend(errors)
        raise ValueError(f"{profile} 复现身份不一致")
    entry["status"] = "PASS"
    log(f"{profile} 原始 manifest 字节及模型长度/SHA256 均与正式 config 一致")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--run-dir", required=True, type=pathlib.Path, help="必须尚不存在的独立产物目录")
    parser.add_argument("--source", type=pathlib.Path, default=ROOT / "build/qwen-source",
                        help="固定原始模型源目录，仍由导出器按正式来源锁校验")
    parser.add_argument("--timeout", type=float, default=7200, help="每个 profile 的导出秒数上限，默认 7200")
    options = parser.parse_args()
    if not math.isfinite(options.timeout) or options.timeout <= 0:
        parser.error("--timeout 必须是正有限数")
    run_dir = options.run_dir.expanduser().absolute()
    options.source = options.source.expanduser().absolute()
    try:
        # mkdir 本身是独占检查；不能先 exists() 后 exist_ok=True，让并发运行共用目录。
        # 已有空目录和断开的符号链接同样拒绝，绝不覆盖此前成功或失败的运行证据。
        run_dir.mkdir(parents=True, exist_ok=False)
    except OSError as error:
        parser.error(f"--run-dir 必须尚不存在且可创建，不能覆盖或复用: {run_dir} ({error})")

    report_path = run_dir / "report.json"
    report = {"format": "gpgpu-qwen-full-repro-v1", "status": "RUNNING", "started_utc": timestamp(),
              "run_dir": str(run_dir), "source": str(options.source), "profiles": [], "errors": []}
    exit_code = 1
    try:
        with (run_dir / "repro.log").open("w", encoding="utf-8") as transcript:
            def log(message):
                line = f"{timestamp()} {message}"
                print(line, flush=True)
                transcript.write(line + "\n")
                transcript.flush()

            try:
                save_report(report_path, report)
                frozen = frozen_manifests()
                producer = {"python": ROOT / "build/reference-venv/bin/python",
                            "exporter": ROOT / "tools/qwen_full_assets.py",
                            "ranking": ROOT / "config/qwen-full-precision-v1.json"}
                if not producer["python"].is_file() or not os.access(producer["python"], os.X_OK):
                    raise ValueError(f"缺少可执行的参考环境 Python: {producer['python']}")
                if not options.source.is_dir():
                    raise ValueError(f"缺少原始模型目录: {options.source}")
                # 记录本次实际生产工具和策略输入的身份，便于定位缓存检查漏掉的工具变化。
                report["producer"] = {key: str(value) for key, value in producer.items()}
                report["producer_inputs"] = {str(path): file_digest(path) for path in
                                             (producer["exporter"], ROOT / "tools/qwen_assets.py", producer["ranking"])}
                for profile, directory in PROFILES:
                    entry = {"profile": profile, "status": "RUNNING", "started_utc": timestamp(), "errors": []}
                    report["profiles"].append(entry)
                    save_report(report_path, report)
                    started = time.monotonic()
                    try:
                        run_profile(profile, directory, run_dir, options, frozen[profile], producer, entry, log)
                    except KeyboardInterrupt:
                        entry["status"] = "FAIL"
                        entry["errors"].append("导出或校验被中断")
                        raise
                    except Exception as error:
                        # 一组失败仍尝试另一组，保留两份诊断；全局状态绝不因此变回成功。
                        entry["status"] = "FAIL"
                        entry["errors"].append(f"{type(error).__name__}: {error}")
                        log(f"{profile} 复现失败: {entry['errors']}")
                    finally:
                        entry["finished_utc"] = timestamp()
                        entry["elapsed_seconds"] = round(time.monotonic() - started, 3)
                        save_report(report_path, report)
                if len(report["profiles"]) == 2 and all(entry["status"] == "PASS" for entry in report["profiles"]):
                    report["status"] = "PASS"
                    exit_code = 0
                else:
                    report["status"] = "FAIL"
                    report["errors"].append("至少一个 profile 未通过，详见各组 errors 和 export.log")
            except KeyboardInterrupt:
                report["status"] = "FAIL"
                report["errors"].append("用户中断；保留已生成的全部产物与日志")
                exit_code = 130
            except Exception as error:
                report["status"] = "FAIL"
                report["errors"].append(f"{type(error).__name__}: {error}")
            report["finished_utc"] = timestamp()
            save_report(report_path, report)
            # 总成功 marker 只有在两次实际导出、全部身份检查和最终报告落盘后才输出。
            marker = "5B34_FULL_REPRO=PASS profiles=2" if exit_code == 0 else "5B34_FULL_REPRO=FAIL"
            log(f"{marker} report={report_path}")
    except OSError as error:
        # 连报告也无法写入时只能明确失败；不删除 run-dir，更不能发布总 PASS。
        print(f"复现日志或报告写入失败: {error}；已有产物保留于 {run_dir}", file=sys.stderr)
        return 1
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
