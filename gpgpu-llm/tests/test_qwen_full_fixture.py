#!/usr/bin/env python3
"""完整 Qwen fixture 的 host 解析回归；不执行 VM/GPU，不需要模型资产。

运行：python3 -B gpgpu-llm/tests/test_qwen_full_fixture.py
    > /tmp/gpgpu-5b34-fixture-final.log 2>&1

普通 -Wall/-Wextra/-Werror 编译，不增加 ASan 开销。每份合成文件逻辑长度
为 0..28 MiB，实际仅写 header、三组短索引；两段 8*V 个 float 用 seek 和
truncate 创建全零稀疏区。这里只测解析/边界，不将零 logits 当成模型质量证据。
负例必须 exit=1，且 stderr 精确指向对应产品 REQUIRE 的行号及表达式；
负信号退出、wrapper exit=2、超时或其他 guard 均失败。
"""

import argparse
from dataclasses import dataclass
import os
from pathlib import Path
import re
import shlex
import struct
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]
STACK = ROOT.parent
V, STEPS, EOS = 151936, 8, 151643
HEADER = struct.pack("<8s6I32s", b"QWFULL1\0", 1, 24, V, 3, STEPS, EOS, bytes(32))
LOGITS_BYTES = STEPS * V * 4
OPTIONS = argparse.Namespace(cc=os.environ.get("CC", "cc"), build_root=Path("/tmp/build"))


@dataclass(frozen=True)
class Case:
    start: int
    n: int
    tokens: int
    greedy: int
    teacher: int
    own_logits: int
    teacher_logits: int
    end: int


def sparse_fixture(path, lengths=(1, 8, 56)):
    """只构造合法基底。恶意 n 仅原位覆盖四字节，绝不按它分配内存或循环。"""
    cases = []
    with path.open("wb") as f:
        f.write(HEADER)
        for i, n in enumerate(lengths):
            assert 1 <= n <= 64 - STEPS
            start = f.tell()
            f.write(struct.pack("<2I", i, n))
            tokens = f.tell()
            f.write(bytes(n * 4))
            greedy = f.tell()
            f.write(bytes(STEPS * 4))
            teacher = f.tell()
            f.write(bytes(STEPS * 4))
            own = f.tell()
            other = own + LOGITS_BYTES
            end = other + LOGITS_BYTES
            cases.append(Case(start, n, tokens, greedy, teacher, own, other, end))
            f.seek(end)
        f.truncate()  # seek 本身不扩展文件，必须显式建立最后的稀疏尾部。
    stat = path.stat()
    assert 0 < stat.st_size < 28 * 1024 * 1024
    assert stat.st_blocks * 512 < 1024 * 1024, "fixture 意外变为整段实体写入"
    return cases


def write_at(path, offset, value):
    with path.open("r+b") as f:
        f.seek(offset)
        f.write(value)


class FullFixture(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        OPTIONS.build_root.mkdir(parents=True, exist_ok=True)
        cls.build = Path(tempfile.mkdtemp(prefix="qwen-full-fixture-", dir=OPTIONS.build_root))
        cls.binary = cls.build / "qwen-fixture-test"
        print(f"host fixture 构建/日志目录：{cls.build}", flush=True)
        command = shlex.split(OPTIONS.cc) + [
            "-std=c11", "-O2", "-Wall", "-Wextra", "-Werror", "-D_GNU_SOURCE",
            "-ffunction-sections", "-fdata-sections",
            f"-I{STACK / 'include/uapi'}", f"-I{STACK / 'gpgpu-runtime/include'}",
            str(ROOT / "tests/qwen-fixture-test.c"), "-Wl,--gc-sections", "-lm",
            "-o", str(cls.binary),
        ]
        compiled = subprocess.run(command, cwd=cls.build, capture_output=True, text=True, timeout=60)
        log = "$ " + shlex.join(command) + "\n" + compiled.stdout + compiled.stderr
        (cls.build / "compile.log").write_text(log)
        if compiled.returncode:
            raise AssertionError(f"严格编译失败（exit={compiled.returncode}）\n{log}")
        # 行号从当前实际产品源码定位，不硬编码容易随注释漂移的数字。
        # 这里只定位 guard，不对输入另做解析来替代 load_cases。
        anchors = {
            "read": "REQUIRE(fread(",
            "header": "REQUIRE(!memcmp(magic,",
            "metadata": "REQUIRE(!memcmp(digest,",
            "case": "REQUIRE(s->id==",
            "token": "REQUIRE(s->tokens[j]",
            "greedy": "REQUIRE(s->greedy[j]",
            "teacher": "REQUIRE(s->teacher[j]",
            "range": "REQUIRE(s->teacher_offset>=",
            "tail": "REQUIRE(ftello(f)==",
        }
        lines = (ROOT / "tests/gpgpu-qwen-full.c").read_text().splitlines()
        cls.guards = {}
        for name, anchor in anchors.items():
            matches = [(i, line) for i, line in enumerate(lines, 1) if anchor in line]
            if len(matches) != 1:
                raise AssertionError(f"产品 guard 无法唯一定位：{name}: {matches}")
            number, line = matches[0]
            expression = line.split("REQUIRE(", 1)[1].rsplit(")", 1)[0]
            cls.guards[name] = (number, " ".join(expression.split()))
        cls.executions = cls.accepted = cls.rejected = 0

    @classmethod
    def tearDownClass(cls):
        print(f"FIXTURE_COUNTS accepted={cls.accepted} rejected={cls.rejected} "
              f"executions={cls.executions}", flush=True)

    def fixture(self, lengths=(1, 8, 56)):
        path = self.build / f"fixture-{type(self).executions:03d}.bin"
        return path, sparse_fixture(path, lengths)

    def execute(self, label, path, guard=None, cases=None):
        cls = type(self)
        cls.executions += 1
        try:
            result = subprocess.run([str(self.binary), str(path)], cwd=self.build,
                                    capture_output=True, text=True, timeout=5)
            (self.build / f"{cls.executions:03d}-{label}.log").write_text(
                f"exit={result.returncode}\n" + result.stdout + result.stderr)
            if guard is not None:
                self.assertEqual(result.returncode, 1, (label, result.stdout, result.stderr))
                self.assertEqual(result.stdout, "", label)
                match = re.fullmatch(r"5B34 FAIL line=(\d+) (.+)\n", result.stderr)
                self.assertIsNotNone(match, (label, result.stderr))
                number, expression = self.guards[guard]
                self.assertEqual(int(match[1]), number, (label, guard, result.stderr))
                self.assertEqual(match[2], expression, (label, guard, result.stderr))
                cls.rejected += 1
                print(f"REJECT {label} exit=1 guard={guard} line={number} PASS", flush=True)
            else:
                self.assertEqual(result.returncode, 0, (label, result.stderr))
                self.assertEqual(result.stderr, "", label)
                expected = []
                for i, case in enumerate(cases):
                    expected.append(f"FIXTURE_CASE id={i} n={case.n} own={case.own_logits} "
                                    f"teacher={case.teacher_logits} first=0 last=0 "
                                    "greedy_last=0 teacher_last=0")
                expected.append("QWEN_FULL_FIXTURE_HOST=PASS cases=3")
                self.assertEqual(result.stdout.splitlines(), expected, label)
                cls.accepted += 1
                print(f"ACCEPT {label} bytes={path.stat().st_size} PASS", flush=True)
        finally:
            # 每个大逻辑文件用后删除，保留轻量编译产物/日志；不会累计数 GiB
            # 的稀疏文件长度，也不需要复制参考模型的真实权重或 logits。
            path.unlink(missing_ok=True)

    def test_valid_boundaries(self):
        for label, lengths in (("minimum", (1, 1, 1)), ("maximum", (56, 56, 56)),
                               ("mixed", (1, 8, 56))):
            with self.subTest(label=label):
                path, cases = self.fixture(lengths)
                self.execute(label, path, cases=cases)

    def test_u32_length_overflow_and_case_id(self):
        for i in (0, 2):
            for n in (0xfffffff8, 0, 57):
                label = f"case-{i}-n-{n:08x}"
                with self.subTest(label=label):
                    path, cases = self.fixture()
                    write_at(path, cases[i].start + 4, struct.pack("<I", n))
                    self.execute(label, path, "case")
        for i, value in ((0, 1), (1, 0), (2, 0xffffffff)):
            label = f"wrong-id-{i}"
            with self.subTest(label=label):
                path, cases = self.fixture()
                write_at(path, cases[i].start, struct.pack("<I", value))
                self.execute(label, path, "case")

    def test_header_identity(self):
        bad = [("magic", 0, b"X"), ("magic-terminator", 7, b"X")]
        for name, offset, value in (("version", 8, 2), ("layers", 12, 23),
                                    ("vocab", 16, V - 1), ("cases", 20, 2),
                                    ("steps", 24, 7), ("eos", 28, EOS + 1)):
            bad.append((name, offset, struct.pack("<I", value)))
        bad += [("metadata-first", 32, b"\x01"), ("metadata-last", 63, b"\x01")]
        for label, offset, value in bad:
            with self.subTest(label=label):
                path, _ = self.fixture()
                write_at(path, offset, value)
                self.execute(label, path, "metadata" if label.startswith("metadata") else "header")

    def test_token_domains(self):
        for i in (0, 2):
            for guard in ("token", "greedy", "teacher"):
                for edge in ("first", "last"):
                    for value in (V, 0xffffffff):
                        label = f"case-{i}-{guard}-{edge}-{value:08x}"
                        with self.subTest(label=label):
                            path, cases = self.fixture()
                            case = cases[i]
                            start = case.tokens if guard == "token" else getattr(case, guard)
                            count = case.n if guard == "token" else STEPS
                            offset = start + (count - 1 if edge == "last" else 0) * 4
                            write_at(path, offset, struct.pack("<I", value))
                            self.execute(label, path, guard)

    def test_truncated_headers_and_indexes(self):
        # 正确 header 的前缀被截断，只能在 readn 的完整读取 guard 失败。
        for size in (0, 1, 7, 8, 9, 11, 12, 15, 16, 19, 20, 23, 24, 27, 28, 31, 32, 33, 63):
            with self.subTest(header_bytes=size):
                path, _ = self.fixture()
                with path.open("r+b") as f: f.truncate(size)
                self.execute(f"header-cut-{size}", path, "read")
        for i in (0, 2):
            for field in ("start", "tokens", "greedy", "teacher"):
                with self.subTest(case=i, field=field):
                    path, cases = self.fixture()
                    offset = getattr(cases[i], field)
                    with path.open("r+b") as f: f.truncate(offset + 3)
                    self.execute(f"case-{i}-{field}-partial-u32", path, "read")
        # n 字段四字节必须全部存在，不能把短读的栈内容当成可信长度。
        path, cases = self.fixture()
        with path.open("r+b") as f: f.truncate(cases[0].start + 7)
        self.execute("partial-n-u32", path, "read")

    def test_logit_ranges_missing_cases_and_tail(self):
        for i in range(3):
            for edge in ("own-start", "teacher-middle", "last-byte"):
                with self.subTest(case=i, edge=edge):
                    path, cases = self.fixture()
                    case = cases[i]
                    size = {"own-start": case.own_logits,
                            "teacher-middle": case.teacher_logits + LOGITS_BYTES // 2,
                            "last-byte": case.end - 1}[edge]
                    with path.open("r+b") as f: f.truncate(size)
                    self.execute(f"case-{i}-logits-{edge}", path, "range")
        for i in (1, 2):
            with self.subTest(missing_case=i):
                path, cases = self.fixture()
                with path.open("r+b") as f: f.truncate(cases[i].start)
                self.execute(f"missing-case-{i}", path, "read")
        for length in (1, 4, 4096):
            with self.subTest(tail=length):
                path, _ = self.fixture()
                with path.open("ab") as f: f.write(bytes(length))
                self.execute(f"unexpected-tail-{length}", path, "tail")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--cc", default=OPTIONS.cc)
    parser.add_argument("--build-root", type=Path, default=OPTIONS.build_root)
    OPTIONS, remaining = parser.parse_known_args()
    OPTIONS.build_root = OPTIONS.build_root.resolve()
    unittest.main(argv=[__file__] + remaining, verbosity=2)
