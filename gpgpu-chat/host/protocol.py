"""与guest C端逐字节一致的有界消息协议，不携带host指针或GPUVA。

socket是字节流，一次recv不保证得到完整帧；Reader保留半帧，EOF半帧明确报错。
request_id属于连接，epoch属于KV会话，二者不可混用。
"""
import enum
import hashlib
import struct

HEADER = struct.Struct('<4sHHIIQ')
STATE = struct.Struct('<QQIIII32s32sQQ')
GENERATE = struct.Struct('<QQII32s')
TOKEN = struct.Struct('<IIQ')
DONE = struct.Struct('<IIIIQQ')
LIMIT = 65536
CONTEXT = 256
VOCAB = 151936


class ProtocolError(ValueError):
    """对端帧/状态已无法确认；应结束连接，与可纠正的用户输入错误区分。"""


class Type(enum.IntEnum):
    HELLO=1; GENERATE=2; CANCEL=3; RESET=4; INFO=5; CLOSE=6
    LOADING=256; READY=257; START=258; TOKEN=259; DONE=260
    ERROR=261; STOPPING=262; INFORMATION=263; CLOSED=264


def frame(kind, request_id, payload=b''):
    if not 0 < request_id < 1 << 64 or len(payload) > LIMIT:
        raise ValueError('消息ID或长度非法')
    return HEADER.pack(b'GCH1', 1, int(kind), len(payload), 0, request_id) + payload


class Reader:
    def __init__(self):
        self.buffer = bytearray()

    def feed(self, data):
        # 调用方按最多64KiB读取；消费完整帧后只保留一个有界半帧。
        if len(data) > LIMIT + HEADER.size:
            raise ProtocolError('单次输入过大')
        self.buffer.extend(data)
        events = []
        while len(self.buffer) >= HEADER.size:
            magic, version, kind, size, reserved, rid = HEADER.unpack_from(self.buffer)
            if magic != b'GCH1' or version != 1 or reserved or not rid or size > LIMIT:
                raise ProtocolError('消息头非法')
            if len(self.buffer) < HEADER.size + size:
                break
            payload = bytes(self.buffer[HEADER.size:HEADER.size+size])
            del self.buffer[:HEADER.size+size]
            try:kind=Type(kind)
            except ValueError as error:raise ProtocolError('未知消息类型') from error
            events.append((kind, rid, payload))
        if len(self.buffer) > LIMIT + HEADER.size:
            raise ProtocolError('接收缓冲超过上限')
        return events

    def eof(self):
        if self.buffer:
            raise EOFError('连接在半帧中断开')


def ledger_hash(tokens):
    if any(not isinstance(x, int) or isinstance(x, bool) or not 0 <= x < VOCAB for x in tokens):
        raise ValueError('token不在词表内')
    return hashlib.sha256(struct.pack('<'+'I'*len(tokens), *tokens)).digest()


def state(payload):
    if len(payload) != STATE.size:
        raise ProtocolError('state长度非法')
    values = STATE.unpack(payload)
    keys = ('epoch', 'valid', 'context', 'vocab', 'creates', 'flags',
            'ledger_sha', 'model_sha', 'dispatches', 'weight_bytes')
    out = dict(zip(keys, values))
    if not out['epoch'] or not 1 <= out['context'] <= CONTEXT or out['vocab'] != VOCAB or out['valid'] > out['context']:
        raise ProtocolError('state配置非法')
    return out


def generate(epoch, prefix, suffix, maximum):
    if not suffix or not 1 <= maximum <= 64 or len(prefix)+len(suffix)+maximum-1 > CONTEXT:
        raise ValueError('输入/生成长度超出上下文')
    ledger_hash(suffix)
    return (GENERATE.pack(epoch, len(prefix), len(suffix), maximum, ledger_hash(prefix)) +
            struct.pack('<'+'I'*len(suffix), *suffix))
