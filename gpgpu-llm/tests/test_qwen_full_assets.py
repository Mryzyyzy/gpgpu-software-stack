#!/usr/bin/env python3
"""5B-3/4 完整资产门禁：调用真实 C 解析器，不初始化 GPU，也不启动 VM。

默认读取 build/5b34/{fp32,mixed-ranked40} 和旧 build/qwen-assets。
结构负例只写约 64 KiB metadata，再 truncate 成原文件长度；这种稀疏文件
只能用于 Open 校验。涉及 Verify 的摘要、数值与 INT4 编码负例，必须使用
真实权重的临时副本，否则可能只因前面的零洞摘要不符而假称覆盖目标分支。
所有坏文件放在临时目录，退出即清理；不写源资产、锁文件或冻结实验记录。
运行：python3 -B tests/test_qwen_full_assets.py
"""

import argparse
from contextlib import contextmanager
from dataclasses import dataclass
import hashlib
import json
import pathlib
import struct
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]
HEADER = 160
TENSORS = 292
ZERO_HASH = bytes(32)
SMALL_CHUNK = 4 << 20
U64_ALIGNED_MAX = (1 << 64) - 64
FIELDS = (
    "input_layernorm.weight", "self_attn.q_proj.weight", "self_attn.q_proj.bias",
    "self_attn.k_proj.weight", "self_attn.k_proj.bias", "self_attn.v_proj.weight",
    "self_attn.v_proj.bias", "self_attn.o_proj.weight", "post_attention_layernorm.weight",
    "mlp.gate_proj.weight", "mlp.up_proj.weight", "mlp.down_proj.weight",
)
SHAPES = ([896], [896, 896], [896], [128, 896], [128], [128, 896],
          [128], [896, 896], [896], [4864, 896], [4864, 896], [896, 4864])
OPTIONS = argparse.Namespace(
    fp32_assets=ROOT / "build/5b34/fp32",
    mixed_assets=ROOT / "build/5b34/mixed-ranked40",
    v1_assets=ROOT / "build/qwen-assets",
    binary=ROOT / "build/qwen-asset-test", timeout=120,
)


def region_hash(path, offset=0, length=None):
    """流式计算摘要；只读指定区间，绝不把整个 2 GB 模型读进 Python 内存。"""
    digest = hashlib.sha256()
    with path.open("rb") as source:
        source.seek(offset)
        while length is None or length:
            chunk = source.read(SMALL_CHUNK if length is None else min(length, SMALL_CHUNK))
            if not chunk:
                if length:
                    raise AssertionError(f"摘要区间被截断: {path}, 剩余 {length} 字节")
                break
            digest.update(chunk)
            if length is not None:
                length -= len(chunk)
    return digest.digest()


def seal(metadata):
    """除专门的 checksum 负例外，坏 metadata 都重算摘要以穿过外层门禁。"""
    metadata[104:136] = ZERO_HASH
    metadata[104:136] = hashlib.sha256(metadata).digest()


def put32(offset, value):
    return lambda buf: struct.pack_into("<I", buf, offset, value)


def put64(offset, value):
    return lambda buf: struct.pack_into("<Q", buf, offset, value)


def change(offset, raw):
    return lambda buf: buf.__setitem__(slice(offset, offset + len(raw)), raw)


@dataclass
class Archive:
    label: str
    model: pathlib.Path
    manifest: dict
    metadata: bytes
    version: int
    entry_size: int
    data_start: int
    size: int

    @classmethod
    def load(cls, label, directory):
        model = directory / "model.gpq"
        manifest = json.loads((directory / "model.json").read_text())
        with model.open("rb") as source:
            header = source.read(HEADER)
            if len(header) != HEADER:
                raise AssertionError(f"合法资产头被截断: {model}")
            version, entry_size = struct.unpack_from("<I", header, 8)[0], struct.unpack_from("<I", header, 20)[0]
            data_start = struct.unpack_from("<Q", header, 88)[0]
            # 合法输入的预检也先限界，再按长度读取，避免依赖损坏头申请任意内存。
            if not HEADER <= data_start <= 1 << 20:
                raise AssertionError(f"合法资产 metadata 长度异常: {model}")
            metadata = header + source.read(data_start - HEADER)
        if len(metadata) != data_start:
            raise AssertionError(f"合法资产目录被截断: {model}")
        return cls(label, model, manifest, metadata, version, entry_size, data_start, model.stat().st_size)

    def entry(self, index):
        return HEADER + index * self.entry_size

    def tensor(self, index):
        return self.manifest["tensors"][index]


class QwenFullAssetsTest(unittest.TestCase):
    """正例、结构负例和数据负例都通过实际 build/qwen-asset-test 裁决。"""

    accepted = 0
    rejected = 0

    @classmethod
    def setUpClass(cls):
        cls.fp32 = Archive.load("fp32", OPTIONS.fp32_assets)
        cls.mixed = Archive.load("mixed-ranked40", OPTIONS.mixed_assets)
        cls.v1 = Archive.load("v1", OPTIONS.v1_assets)
        if not OPTIONS.binary.is_file():
            raise AssertionError(f"缺少 C 资产校验程序: {OPTIONS.binary}")
        cls.workspace = tempfile.TemporaryDirectory(prefix="qwen-full-assets-")
        cls.addClassCleanup(cls.workspace.cleanup)
        cls.temp = pathlib.Path(cls.workspace.name)

    def invoke(self, path, reason=None, layers=None):
        command = [str(OPTIONS.binary), str(path)]
        if layers is not None:
            command.append(str(layers))
        result = subprocess.run(command, capture_output=True, text=True, timeout=OPTIONS.timeout)
        detail = f"命令={command}, 退出码={result.returncode}, stdout={result.stdout!r}, stderr={result.stderr!r}"
        if reason is None:
            self.assertEqual(result.returncode, 0, detail)
            self.assertEqual(result.stdout, "ASSET_ACCEPT\n", detail)
            self.assertEqual(result.stderr, "", detail)
            type(self).accepted += 1
        else:
            # 信号退出、超时、文件打不开或先被另一道门禁拒绝，都不算目标负例通过。
            self.assertEqual(result.returncode, 1, detail)
            self.assertEqual(result.stdout, "", detail)
            self.assertEqual(result.stderr, f"ASSET_REJECT {reason}\n", detail)
            type(self).rejected += 1

    def metadata_bad(self, archive, name, mutate, reason, *, rehash=True, size=None):
        metadata = bytearray(archive.metadata)
        mutate(metadata)
        if rehash:
            seal(metadata)
        path = self.temp / "metadata.bad"
        # 每例重建同一路径，避免 truncate 遗留前一例写过的物理块和尾部数据。
        with path.open("w+b") as target:
            target.write(metadata)
            target.truncate(archive.size if size is None else size)
        with self.subTest(profile=archive.label, malformed=name):
            self.invoke(path, reason)

    @contextmanager
    def real_copy(self, archive):
        """优先 reflink；不支持 CoW 的文件系统也允许普通稀疏复制并检查退出码。"""
        with tempfile.TemporaryDirectory(prefix="payload-", dir=self.temp) as directory:
            copied = pathlib.Path(directory) / "model.gpq"
            subprocess.run(["cp", "--reflink=auto", "--sparse=always", "--", str(archive.model), str(copied)],
                           check=True, capture_output=True, text=True, timeout=OPTIONS.timeout)
            self.assertEqual(copied.stat().st_size, archive.size)
            yield copied

    def payload_bad(self, archive, copied, index, name, replacement, reason, *, scale=False, rehash=False):
        record = archive.tensor(index)
        offset = record["scale_offset" if scale else "offset"]
        length = record["scale_bytes" if scale else "bytes"]
        metadata = bytearray(archive.metadata)
        with copied.open("r+b") as target:
            target.seek(offset)
            original = target.read(len(replacement))
            self.assertEqual(len(original), len(replacement))
            try:
                target.seek(offset)
                target.write(replacement)
                target.flush()
                if rehash:
                    # 数值非法例须同时更新 payload 和 metadata 的摘要，才能证明确实
                    # 到达 finite/正 scale/保留码判断，而不是仅测到了 checksum。
                    field = archive.entry(index) + (192 if scale else 144)
                    metadata[field:field + 32] = region_hash(copied, offset, length)
                    seal(metadata)
                    target.seek(0)
                    target.write(metadata)
                    target.flush()
                with self.subTest(profile=archive.label, payload=name):
                    self.invoke(copied, reason, 24)
            finally:
                # 同一份真实副本可重复做多种负例；无论断言是否失败均恢复原始字节。
                target.seek(offset)
                target.write(original)
                target.seek(0)
                target.write(archive.metadata)

    def test_00_manifest_identity_and_wire_layout(self):
        frozen = json.loads((ROOT / "config/qwen2.5-0.5b-assets-v1.json").read_text())
        for archive in (self.fp32, self.mixed, self.v1):
            with self.subTest(profile=archive.label):
                manifest, metadata = archive.manifest, archive.metadata
                wanted_version = 1 if archive.label == "v1" else 2
                self.assertEqual(archive.version, wanted_version)
                self.assertEqual(archive.entry_size, 192 if wanted_version == 1 else 224)
                self.assertEqual(metadata[:8], f"GPGQWN{wanted_version}\0".encode())
                self.assertEqual(struct.unpack_from("<6I", metadata, 8),
                                 (wanted_version, 0x01020304, HEADER, archive.entry_size, TENSORS, 48))
                self.assertEqual(struct.unpack_from("<3Q", metadata, 80), (HEADER, archive.data_start, archive.size))
                self.assertEqual(archive.data_start, (HEADER + archive.entry_size * TENSORS + 63) & ~63)
                sealed = bytearray(metadata)
                seal(sealed)
                self.assertEqual(sealed, metadata)
                self.assertEqual(manifest["model_id"], frozen["model_id"])
                self.assertEqual(manifest["revision"], frozen["revision"])
                self.assertEqual(manifest["source_files"], frozen["source_files"])
                self.assertEqual(manifest["aliases"], {"lm_head.weight": "model.embed_tokens.weight"})
                self.assertEqual(manifest["container"]["bytes"], archive.size)
                self.assertEqual(region_hash(archive.model).hex(), manifest["container"]["sha256"])
                self.assertEqual(len(manifest["tensors"]), TENSORS)
                capacity = manifest["capacity"]
                names = ["model.embed_tokens.weight", "model.norm.weight", "aux.rope.cos", "aux.rope.sin"]
                names += [f"model.layers.{layer}.{field}" for layer in range(24) for field in FIELDS]
                shapes = [[151936, 896], [896], [capacity, 32], [capacity, 32]] + list(SHAPES) * 24
                selected = set()
                if archive.label == "mixed-ranked40":
                    self.assertEqual(manifest["profile"], "mixed-int4-bf16")
                    self.assertEqual(manifest["policy"], "ranked")
                    selected = set(manifest["precision_selection"]["int4_tensors"])
                    self.assertEqual(len(selected), 40)
                elif wanted_version == 2:
                    self.assertEqual(manifest["profile"], "fp32")
                    self.assertIsNone(manifest["policy"])
                self.assertEqual(metadata[136:160], bytes(24) if archive.label != "mixed-ranked40" else
                                 struct.pack("<3I", 1, 4, 32) + bytes(12))
                distributions = {"1": 0, "2": 0, "6": 0}
                for i, record in enumerate(manifest["tensors"]):
                    entry = archive.entry(i)
                    self.assertEqual(record["name"], names[i])
                    self.assertEqual(record["shape"], shapes[i])
                    self.assertEqual(metadata[entry:entry + 96], names[i].encode().ljust(96, b"\0"))
                    fmt, rank, *dimensions = struct.unpack_from("<6I", metadata, entry + 96)
                    self.assertEqual(rank, len(shapes[i]))
                    self.assertEqual(dimensions, shapes[i] + [0] * (4 - len(shapes[i])))
                    if archive.label == "mixed-ranked40":
                        sensitive = i in (1, 2, 3) or (i >= 4 and (i - 4) % 12 in (0, 2, 4, 6, 8))
                        wanted = 1 if sensitive else (6 if names[i] in selected else 2)
                    else:
                        wanted = 1
                    self.assertEqual(fmt, wanted, names[i])
                    self.assertEqual(struct.unpack_from("<2Q", metadata, entry + 128),
                                     (record["offset"], record["bytes"]))
                    self.assertEqual(metadata[entry + 144:entry + 176].hex(), record["sha256"])
                    if wanted_version == 2:
                        self.assertEqual(fmt, record["format"])
                        self.assertEqual(struct.unpack_from("<2Q", metadata, entry + 176),
                                         (record["scale_offset"], record["scale_bytes"]))
                        self.assertEqual(metadata[entry + 192:entry + 224].hex(), record["scale_sha256"])
                        distributions[str(fmt)] += record["bytes"] + record["scale_bytes"]
                if wanted_version == 2:
                    self.assertEqual(manifest["metadata_sha256"], metadata[104:136].hex())
                    self.assertEqual(manifest["format_bytes"], distributions)
                else:
                    # v1 继续按冻结 manifest 认定身份，不把新导出的 v2 当作旧证据。
                    self.assertEqual(manifest["container"], frozen["container"])
                    self.assertEqual(manifest["tensors"], frozen["tensors"])

    def test_01_real_c_accepts_all_24_layers_and_v1_prefix(self):
        lock = json.loads((ROOT / "config/qwen-full-v1.json").read_text())
        self.assertEqual(lock["format"], "gpgpu-qwen-full-acceptance-v1")
        self.assertIs(lock["frozen_before_gpu"], True)
        for profile, archive in (("fp32", self.fp32), ("mixed", self.mixed)):
            with self.subTest(profile=profile, identity="frozen-before-gpu"):
                # 正式 config 是独立于可写 build 缓存的可信身份。完整比较包括
                # 每个 tensor、scale、precision_selection、来源和其余 manifest 字段，
                # 不能同时改 model.gpq/model.json 就把另一份资产当成本轮固定输入。
                frozen_path = ROOT / f"config/qwen-full-{profile}-assets-v1.json"
                frozen = json.loads(frozen_path.read_text())
                self.assertEqual(archive.manifest, frozen, f"v2 manifest 与正式锁不同: {archive.label}")
                locked = lock["profiles"][profile]
                self.assertEqual(locked["directory"], archive.label)
                self.assertEqual(frozen["container"], locked["container"])
                self.assertEqual(locked["container"], {"name": "model.gpq", **locked["files"]["model.gpq"]})
                self.assertTrue({"model.gpq", "model.json", "reference.bin", "reference.json"}.issubset(locked["files"]))
                # 所有随模型部署的文件均核对实际长度和流式 SHA256。尤其 reference.bin
                # 约 28 MB，使用 region_hash 的有界读取，不整份装进 Python 内存。
                # 预期摘要始终来自正式锁，而不是 build 中能随文件一起改的 manifest。
                for name, expected in locked["files"].items():
                    path = archive.model.parent / name
                    with self.subTest(profile=profile, frozen_file=name):
                        self.assertEqual(path.stat().st_size, expected["bytes"], str(path))
                        self.assertEqual(region_hash(path).hex(), expected["sha256"], str(path))
                reference = json.loads((archive.model.parent / "reference.json").read_text())
                self.assertEqual(reference, locked["reference"], f"reference 内容与正式锁不同: {archive.label}")
                # JSON 内容锁和二进制 fixture 锁交叉核对，防止只验证 reference.json
                # 自报的 fixture SHA，遗漏真正用于验收的 reference.bin。
                self.assertEqual(reference["fixture"], locked["files"]["reference.bin"])
                self.assertEqual(reference["revision"], frozen["revision"])
                self.assertEqual(reference["profile"], frozen["profile"])
                self.assertEqual(reference["policy"], frozen["policy"])
                self.assertEqual(reference["capacity"], lock["context"])
                self.assertEqual(reference["steps"], lock["steps"])
                self.assertEqual(reference["rounds"], lock["greedy_rounds"])
        for archive in (self.fp32, self.mixed, self.v1):
            with self.subTest(profile=archive.label, layers=24):
                self.invoke(archive.model, layers=24)
        self.invoke(self.v1.model, layers=4)

    def test_02_sparse_control_distinguishes_open_from_verify(self):
        for archive in (self.fp32, self.mixed):
            path = self.temp / "sparse-control.bad"
            with path.open("w+b") as target:
                target.write(archive.metadata)
                target.truncate(archive.size)
            with self.subTest(profile=archive.label):
                self.invoke(path)
                self.invoke(path, "tensor SHA256错误", 24)

    def test_03_header_profile_and_metadata_hash(self):
        for archive in (self.fp32, self.mixed):
            cases = [
                ("magic", change(0, b"X"), "容器magic/version/endian错误"),
                ("version", put32(8, 3), "容器magic/version/endian错误"),
                ("v2-v1-entry-size", put32(20, 192), "容器magic/version/endian错误"),
                ("endian", put32(12, 0x04030201), "容器magic/version/endian错误"),
                ("missing-tensor", put32(24, 291), "缺失/多余tensor或目录错误"),
                ("extra-tensor", put32(24, 293), "缺失/多余tensor或目录错误"),
                ("directory-offset", put64(80, HEADER + 64), "缺失/多余tensor或目录错误"),
                ("metadata-offset", put64(88, archive.data_start + 64), "metadata长度/截断错误"),
                ("profile-unknown", put32(136, 2), "v2 profile/policy/group/reserved错误"),
                ("profile-overflow", put32(136, 0xffffffff), "v2 profile/policy/group/reserved错误"),
                ("reserved", change(148, b"\x01"), "v2 profile/policy/group/reserved错误"),
                ("capacity-zero", put32(60, 0), "非固定Qwen2.5-0.5B配置"),
                ("capacity-over-limit", put32(60, 257), "非固定Qwen2.5-0.5B配置"),
                ("wrong-epsilon", put32(64, 0), "RMS/RoPE参数错误"),
            ]
            if archive is self.fp32:
                cases += [("fp32-policy", put32(140, 4), "v2 profile/policy/group/reserved错误"),
                          ("fp32-group", put32(144, 32), "v2 profile/policy/group/reserved错误")]
            else:
                cases += [("mixed-policy-zero", put32(140, 0), "v2 profile/policy/group/reserved错误"),
                          ("mixed-policy-unknown", put32(140, 5), "v2 profile/policy/group/reserved错误"),
                          ("mixed-group-zero", put32(144, 0), "v2 profile/policy/group/reserved错误"),
                          ("mixed-group-16", put32(144, 16), "v2 profile/policy/group/reserved错误"),
                          ("mixed-group-64", put32(144, 64), "v2 profile/policy/group/reserved错误")]
            for name, mutate, reason in cases:
                self.metadata_bad(archive, name, mutate, reason)
            self.metadata_bad(archive, "metadata-checksum", change(104, bytes([archive.metadata[104] ^ 1])),
                              "metadata SHA256错误", rehash=False)

    def test_04_dtype_shape_names_and_duplicates(self):
        reason = "tensor dtype/shape/reserved错误"
        for archive in (self.fp32, self.mixed):
            first, norm = archive.entry(0), archive.entry(1)
            cases = [
                ("unknown-dtype", put32(first + 96, 99), reason),
                ("embedding-wrong-dtype", put32(first + 96, 2 if archive is self.fp32 else 1), reason),
                ("norm-bf16", put32(norm + 96, 2), reason),
                ("norm-int4", put32(norm + 96, 6), reason),
                ("rank", put32(first + 100, 1), reason),
                ("shape", put32(first + 104, 151935), reason),
                ("unused-dimension", put32(first + 112, 1), reason),
                ("entry-reserved", put32(first + 124, 1), reason),
                ("duplicate-name", change(norm, archive.metadata[first:first + 96]), "tensor名字/顺序错误"),
                ("same-shape-q-o-order", change(archive.entry(5), archive.metadata[archive.entry(11):archive.entry(11) + 96]),
                 "tensor名字/顺序错误"),
            ]
            for name, mutate, expected in cases:
                self.metadata_bad(archive, name, mutate, expected)
        # profile 和 dtype 联动：重签名后仍不能把一份 FP32 文件改标成 mixed。
        self.metadata_bad(self.fp32, "profile-dtype-mismatch", change(136, struct.pack("<3I", 1, 4, 32)), reason)
        self.metadata_bad(self.mixed, "profile-dtype-mismatch", change(136, bytes(12)), reason)
        self.metadata_bad(self.mixed, "policy-dtype-mismatch", put32(140, 1), reason)

    def test_05_tensor_offsets_lengths_overlap_and_padding(self):
        reason = "tensor越界/重叠/长度错误"
        for archive in (self.fp32, self.mixed):
            first, second = archive.entry(0), archive.entry(1)
            cases = [
                ("offset-unaligned", put64(first + 128, archive.data_start + 1), reason),
                ("offset-in-metadata", put64(first + 128, archive.data_start - 64), reason),
                ("offset-past-end", put64(first + 128, (archive.size + 63) & ~63), reason),
                ("offset-u64-overflow", put64(first + 128, U64_ALIGNED_MAX), reason),
                ("length-zero", put64(first + 136, 0), reason),
                ("length-short", put64(first + 136, archive.tensor(0)["bytes"] - 4), reason),
                ("length-overflow", put64(first + 136, (1 << 64) - 4), reason),
                ("duplicate-offset", put64(second + 128, archive.data_start), reason),
                ("overlap-previous", put64(second + 128, archive.tensor(1)["offset"] - 64), reason),
                ("gap-64", put64(first + 128, archive.data_start + 64), "非法padding"),
            ]
            for name, mutate, expected in cases:
                self.metadata_bad(archive, name, mutate, expected)

    def test_06_scale_metadata_boundaries(self):
        for archive in (self.fp32, self.mixed):
            entry = archive.entry(1)
            for name, mutate in (("f32-scale-offset", put64(entry + 176, archive.data_start)),
                                 ("f32-scale-size", put64(entry + 184, 4)),
                                 ("f32-scale-hash", change(entry + 192, b"\x01"))):
                self.metadata_bad(archive, name, mutate, "无scale格式携带scale字段")
        archive = self.mixed
        index = next(i for i, record in enumerate(archive.manifest["tensors"]) if record["format"] == 6)
        record, entry = archive.tensor(index), archive.entry(index)
        reason = "INT4 scale越界/重叠/shape错误"
        for name, mutate in (
            ("scale-missing", put64(entry + 176, 0)),
            ("scale-unaligned", put64(entry + 176, record["scale_offset"] + 1)),
            ("scale-overlaps-weight", put64(entry + 176, record["offset"])),
            ("scale-offset-overflow", put64(entry + 176, U64_ALIGNED_MAX)),
            ("scale-gap-64", put64(entry + 176, record["scale_offset"] + 64)),
            ("scale-size-zero", put64(entry + 184, 0)),
            ("scale-size-short", put64(entry + 184, record["scale_bytes"] - 4)),
            ("scale-size-long", put64(entry + 184, record["scale_bytes"] + 4)),
            ("scale-size-overflow", put64(entry + 184, (1 << 64) - 4)),
        ):
            self.metadata_bad(archive, name, mutate, reason)
        self.metadata_bad(archive, "next-tensor-overlaps-scale", put64(archive.entry(index + 1) + 128, record["scale_offset"]),
                          "tensor越界/重叠/长度错误")
        size = record["scale_offset"] + record["scale_bytes"] - 4
        self.metadata_bad(archive, "scale-truncated", put64(96, size), reason, size=size)

    def test_07_truncation_and_trailing_bytes(self):
        for archive in (self.fp32, self.mixed):
            self.metadata_bad(archive, "physical-truncation", lambda buf: None, "metadata长度/截断错误", size=archive.size - 1)
            self.metadata_bad(archive, "physical-appended-byte", lambda buf: None, "metadata长度/截断错误", size=archive.size + 1)
            self.metadata_bad(archive, "signed-trailing-64", put64(96, archive.size + 64), "尾部/目录padding错误", size=archive.size + 64)
            self.metadata_bad(archive, "signed-truncated-last", put64(96, archive.size - 1), "tensor越界/重叠/长度错误", size=archive.size - 1)
            self.metadata_bad(archive, "directory-padding", change(HEADER + archive.entry_size * TENSORS, b"\x01"), "尾部/目录padding错误")
        path = self.temp / "short.bad"
        for length in (0, 3, HEADER - 1, HEADER, self.fp32.data_start - 1, (1 << 33) + 1):
            with path.open("w+b") as target:
                target.write(self.fp32.metadata[:min(length, len(self.fp32.metadata))])
                target.truncate(length)
            with self.subTest(file_bytes=length):
                self.invoke(path, "模型文件长度/类型错误" if length < HEADER or length > 1 << 33 else "metadata长度/截断错误")

    def test_08_real_tensor_and_scale_hash_failures(self):
        for archive in (self.fp32, self.mixed):
            with self.real_copy(archive) as copied:
                # 故意破坏最后一层而非仅首层，要求 C Verify(24) 确实遍历全部 292 项。
                index = TENSORS - 1
                metadata = bytearray(archive.metadata)
                metadata[archive.entry(index) + 144] ^= 1
                seal(metadata)
                with copied.open("r+b") as target:
                    target.write(metadata)
                with self.subTest(profile=archive.label, digest="last-layer-tensor"):
                    self.invoke(copied, "tensor SHA256错误", 24)
                with copied.open("r+b") as target:
                    target.write(archive.metadata)
                    target.seek(archive.tensor(index)["offset"])
                    original = target.read(1)
                self.payload_bad(archive, copied, index, "last-layer-payload", bytes([original[0] ^ 1]), "tensor SHA256错误")
                if archive is self.mixed:
                    first_int4 = next(i for i, record in enumerate(archive.manifest["tensors"]) if record["format"] == 6)
                    entry = archive.entry(first_int4)
                    metadata = bytearray(archive.metadata)
                    metadata[entry + 192] ^= 1
                    seal(metadata)
                    with copied.open("r+b") as target:
                        target.write(metadata)
                    self.invoke(copied, "scale SHA256错误", 24)
                    with copied.open("r+b") as target:
                        target.write(archive.metadata)
                        target.seek(archive.tensor(first_int4)["scale_offset"])
                        original = target.read(1)
                    self.payload_bad(archive, copied, first_int4, "scale-payload-checksum", bytes([original[0] ^ 1]),
                                     "scale SHA256错误", scale=True)

    def test_09_rehashed_nonfinite_weights_and_invalid_scales(self):
        # F32 norm 很小，重算它的摘要无需额外读取 embedding 的大块数据。
        with self.real_copy(self.fp32) as copied:
            for name, bits in (("nan", 0x7fc00000), ("positive-inf", 0x7f800000), ("negative-inf", 0xff800000)):
                self.payload_bad(self.fp32, copied, 1, "f32-" + name, struct.pack("<I", bits), "非有限F32权重", rehash=True)
        with self.real_copy(self.mixed) as copied:
            bf16 = next(i for i, record in enumerate(self.mixed.manifest["tensors"]) if i > 0 and record["format"] == 2)
            for name, bits in (("nan", 0x7fc0), ("positive-inf", 0x7f80), ("negative-inf", 0xff80)):
                self.payload_bad(self.mixed, copied, bf16, "bf16-" + name, struct.pack("<H", bits), "非有限BF16权重", rehash=True)
            int4 = next(i for i, record in enumerate(self.mixed.manifest["tensors"]) if record["format"] == 6)
            for name, bits in (("zero", 0), ("negative-zero", 0x80000000), ("negative", 0xbf800000),
                               ("nan", 0x7fc00000), ("positive-inf", 0x7f800000), ("negative-inf", 0xff800000)):
                self.payload_bad(self.mixed, copied, int4, "scale-" + name, struct.pack("<I", bits),
                                 "非正有限scale", scale=True, rehash=True)
            for name, raw in (("low-nibble-minus-eight", b"\x08"), ("high-nibble-minus-eight", b"\x80")):
                self.payload_bad(self.mixed, copied, int4, name, raw, "INT4保留码-8", rehash=True)

    def test_10_v1_metadata_contract_remains_strict(self):
        archive = self.v1
        for name, mutate, reason in (
            ("v1-profile-is-reserved", put32(136, 1), "header reserved非零"),
            ("v1-group-is-reserved", put32(144, 32), "header reserved非零"),
            ("v1-entry-v2", put32(20, 224), "容器magic/version/endian错误"),
            ("v1-capacity-17", put32(60, 17), "非固定Qwen2.5-0.5B配置"),
            ("v1-bf16", put32(archive.entry(0) + 96, 2), "tensor dtype/shape/reserved错误"),
            ("v1-entry-reserved", put32(archive.entry(0) + 176, 1), "tensor dtype/shape/reserved错误"),
        ):
            self.metadata_bad(archive, name, mutate, reason)

    def test_11_ranked_mixed_requires_at_least_one_int4(self):
        archive = self.mixed
        original_int4 = [i for i, record in enumerate(archive.manifest["tensors"]) if record["format"] == 6]
        self.assertEqual(len(original_int4), 40)
        for keep in (1, 0):
            metadata = bytearray(archive.metadata)
            cursor = archive.data_start
            remaining_int4 = set(original_int4[:keep])
            # 不只修改 dtype：把全部目录按新的 BF16 长度重新排布，并撤掉对应
            # scale 段。否则旧的 INT4 字节长度/scale 字段已足以让 Open 拒绝，
            # 无法证明“mixed 至少包含一个 INT4”的新增校验真的生效。
            for index, record in enumerate(archive.manifest["tensors"]):
                entry = archive.entry(index)
                fmt = record["format"]
                if fmt == 6 and index not in remaining_int4:
                    fmt = 2
                rows, *columns = record["shape"]
                cols = columns[0] if columns else 1
                count = rows * cols
                length = count * (4 if fmt == 1 else 2) if fmt != 6 else count // 2
                cursor = (cursor + 63) & ~63
                struct.pack_into("<I", metadata, entry + 96, fmt)
                struct.pack_into("<2Q", metadata, entry + 128, cursor, length)
                cursor += length
                if fmt == 6:
                    cursor = (cursor + 63) & ~63
                    scale_bytes = rows * (cols // 32) * 4
                    struct.pack_into("<2Q", metadata, entry + 176, cursor, scale_bytes)
                    cursor += scale_bytes
                else:
                    metadata[entry + 176:entry + 224] = bytes(48)
            struct.pack_into("<Q", metadata, 96, cursor)
            seal(metadata)
            self.assertEqual(struct.unpack_from("<3I", metadata, 136), (1, 4, 32))
            self.assertEqual(sum(struct.unpack_from("<I", metadata, archive.entry(i) + 96)[0] == 6
                                 for i in range(TENSORS)), keep)
            path = self.temp / "ranked-rebuilt.bad"
            with path.open("w+b") as target:
                target.write(metadata)
                target.truncate(cursor)
            with self.subTest(int4_tensors=keep):
                # 这是 Open 专用的稀疏结构测试，不声称零洞 payload 通过 Verify。
                # 恰好一个 INT4 是合法边界，防止误把本次 ranked40 的数量冻结成 ABI。
                self.invoke(path, None if keep else "mixed profile缺少INT4 tensor")


def main():
    global OPTIONS
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fp32-assets", type=pathlib.Path, default=OPTIONS.fp32_assets)
    parser.add_argument("--mixed-assets", type=pathlib.Path, default=OPTIONS.mixed_assets)
    parser.add_argument("--v1-assets", type=pathlib.Path, default=OPTIONS.v1_assets)
    parser.add_argument("--binary", type=pathlib.Path, default=OPTIONS.binary)
    parser.add_argument("--timeout", type=float, default=OPTIONS.timeout, help="每次 C 校验或复制的秒数上限")
    OPTIONS = parser.parse_args()
    if OPTIONS.timeout <= 0:
        parser.error("--timeout 必须大于零")
    OPTIONS.binary = OPTIONS.binary.resolve()
    result = unittest.TextTestRunner(verbosity=2).run(unittest.defaultTestLoader.loadTestsFromTestCase(QwenFullAssetsTest))
    if not result.wasSuccessful():
        return 1
    print(f"5B34_ASSET_GATE=PASS c_accept={QwenFullAssetsTest.accepted} malformed={QwenFullAssetsTest.rejected} v1=PASS", flush=True)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
