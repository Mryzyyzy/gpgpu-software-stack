#!/usr/bin/env python3
"""从冻结参考抽取首问第一个step作定位，不重新挑问题或改数值容限。"""
import hashlib
import json
from pathlib import Path
import struct

stack=Path(__file__).resolve().parents[2]
assets=stack/'gpgpu-llm/build/6-chat/mixed'
manifest=json.loads((assets/'chat-model.json').read_text())
raw=(assets/'reference.bin').read_bytes()
assert hashlib.sha256(raw).hexdigest()==manifest['files']['reference.bin']['sha256']
assert raw[:8]==b'GCHATRF1'
n,steps=struct.unpack_from('<II',raw,64)
assert n==28 and steps==14
tokens=raw[72:72+n*4];ids=raw[72+n*4:72+n*4+steps*4]
row=raw[72+n*4+steps*4:72+n*4+steps*4+151936*4]
header=bytearray(raw[:64]);struct.pack_into('<I',header,20,1)
probe=bytes(header)+struct.pack('<II',n,1)+tokens+ids[:4]+row
out=stack/'gpgpu-chat/build/6-chat/chat-prefill-probe.bin'
out.write_bytes(probe)
print('frozen-single-0-first-step probe SHA256='+hashlib.sha256(probe).hexdigest())
