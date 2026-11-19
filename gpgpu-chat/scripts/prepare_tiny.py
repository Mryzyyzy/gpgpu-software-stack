#!/usr/bin/env python3
"""为真实GPU生命周期诊断封装独立tiny身份，不能用于用户聊天演示。"""
import hashlib
from pathlib import Path
import struct

chat=Path(__file__).resolve().parents[1]
data=(chat.parent/'gpgpu-llm/build/tiny-1.bin').read_bytes()
dest=chat/'build/6-chat'
dest.mkdir(parents=True,exist_ok=True)
(dest/'chat-tiny.bin').write_bytes(data)
# wire仍使用同一词表上界；此诊断模型只有64项，客户端只使用合法tiny ID。
# 两个未使用的stop ID确保可稳定测满指定步数。标识中写明它不是Instruct。
identity=hashlib.sha256(b'tiny-diagnostic-not-Instruct-v1').digest()
boot=(b'GCHATM1\0'+struct.pack('<6I',1,16,151936,2,151645,151643)+
      identity+bytes(32)+hashlib.sha256(data).digest())
(dest/'chat-tiny-boot.bin').write_bytes(boot)
print('tiny-diagnostic boot SHA256='+hashlib.sha256(boot).hexdigest())
