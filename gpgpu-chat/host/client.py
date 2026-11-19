"""单会话RPC客户端。请求ID隔离连接内事件，epoch/摘要隔离GPU KV。

TOKEN只在匹配的活跃请求内交付。DONE后验证实际输入账本，防止“最后
采样token尚未入KV”的一位偏差。取消确认和计算完成是两个独立事件。
"""
from collections import deque
import socket
import struct
import time
from . import protocol as wire
from .session import suffix_for

ERRORS = {1:'请求格式错误',2:'请求ID不是递增值',3:'worker忙',4:'模型尚未就绪',
          5:'模型身份不匹配或装载失败',6:'会话epoch过期',7:'KV前缀不一致',8:'上下文长度超限',
          9:'词表外token',10:'GPU计算失败',11:'设备LOST，需要重建',12:'协议版本错误'}


class ChatError(RuntimeError):
    def __init__(self, code, state):
        super().__init__(ERRORS.get(code, '未知worker错误'))
        self.code, self.state = code, state


class Client:
    def __init__(self, sock, identity, stop_ids=(151645,151643), log=None):
        self.sock = sock
        self.sock.settimeout(0.2)
        self.identity = identity
        self.stop_ids = set(stop_ids)
        self.log = log or (lambda event, **fields: None)
        self.reader = wire.Reader();self.pending = deque()
        self.next_id = 0;self.controls = set()
        self.active_request = None
        self.snapshot = None;self.ledger = []

    def send(self, kind, payload=b''):
        self.next_id += 1
        self.sock.sendall(wire.frame(kind, self.next_id, payload))
        self.log('request', type=kind.name, request_id=self.next_id)
        return self.next_id

    def receive(self, deadline):
        while not self.pending:
            if time.monotonic() >= deadline:
                raise TimeoutError('请求预算耗尽')
            try:
                data = self.sock.recv(wire.LIMIT)
            except socket.timeout:
                return None
            if not data:
                self.reader.eof()
                raise EOFError('guest聊天连接已断开')
            self.pending.extend(self.reader.feed(data))
        return self.pending.popleft()

    def event_for(self, rid, deadline):
        event = self.receive(deadline)
        if event is None:
            return None
        kind, identifier, payload = event
        # CANCEL可能恰好晚于生成结束，得到BAD_ID也是一个明确控制终态；
        # 留在队列中的控制回复不得污染下一轮的TOKEN/READY。
        if identifier in self.controls:
            if kind not in (wire.Type.STOPPING, wire.Type.ERROR):
                raise wire.ProtocolError('控制请求收到非控制回复')
            self.controls.remove(identifier)
            self.log('control', type=kind.name, request_id=identifier)
            return None
        if identifier != rid:
            raise wire.ProtocolError('收到其他请求的过期事件')
        if kind == wire.Type.ERROR:
            if len(payload) != 8+wire.STATE.size:
                raise wire.ProtocolError('ERROR长度非法')
            code, reset = struct.unpack_from('<II', payload)
            if reset not in (0,1) or code not in ERRORS:
                raise wire.ProtocolError('ERROR标志非法')
            self.snapshot = wire.state(payload[8:])
            self.ledger = [] if not self.snapshot['valid'] else None
            if self.active_request == rid:
                self.active_request = None
            self.log('worker_error',request_id=rid,code=code,needs_reset=reset,
                     epoch=self.snapshot['epoch'],valid=self.snapshot['valid'],message=ERRORS[code])
            raise ChatError(code, self.snapshot)
        return kind, payload

    def update(self, payload):
        snapshot = wire.state(payload)
        if snapshot['model_sha'] != self.identity:
            raise wire.ProtocolError('guest模型身份与host不符')
        self.snapshot = snapshot
        return snapshot

    def hello(self, timeout=1800):
        started = time.monotonic_ns()
        rid = self.send(wire.Type.HELLO, self.identity)
        deadline = time.monotonic()+timeout
        notice=time.monotonic()+30
        while True:
            if time.monotonic()>=notice:
                self.log('waiting',phase='loading',elapsed_ns=time.monotonic_ns()-started)
                notice=time.monotonic()+30
            event = self.event_for(rid, deadline)
            if event is None:
                continue
            kind, payload = event
            if kind == wire.Type.LOADING:
                if len(payload) != 4:
                    raise wire.ProtocolError('LOADING长度非法')
                self.log('loading', stage=struct.unpack('<I', payload)[0])
            elif kind == wire.Type.READY:
                self.update(payload)
                if self.snapshot['valid'] or self.snapshot['ledger_sha'] != wire.ledger_hash([]):
                    raise wire.ProtocolError('新worker不是空KV')
                self.log('ready', elapsed_ns=time.monotonic_ns()-started,
                         model_sha=self.identity.hex(), creates=self.snapshot['creates'])
                return self.snapshot
            else:
                raise wire.ProtocolError('握手收到错误事件')

    def command(self, kind, expected, timeout=1800):
        rid = self.send(kind);deadline = time.monotonic()+timeout
        while True:
            event = self.event_for(rid, deadline)
            if event is None:
                continue
            k, p = event
            if k != expected:
                raise wire.ProtocolError('命令收到错误终态')
            return self.update(p)

    def reset(self):
        snapshot = self.command(wire.Type.RESET, wire.Type.READY)
        self.ledger = []
        if snapshot['valid'] or snapshot['ledger_sha'] != wire.ledger_hash([]):
            raise wire.ProtocolError('RESET后的KV账本不为空')
        return snapshot

    def generate(self, tokens, maximum=16, on_token=None, stopped=None, timeout=7200):
        if self.snapshot is None:
            raise ValueError('请先完成握手')
        # 先在host检查，非法输入不能触发RESET并丢弃原健康历史。
        wire.generate(1, [], tokens, maximum)
        suffix, reused = suffix_for(self.ledger or [], tokens)
        if not reused or self.ledger is None:
            self.reset();suffix = list(tokens)
        base = list(self.ledger)
        dispatch_start=self.snapshot['dispatches']
        payload = wire.generate(self.snapshot['epoch'], base, suffix, maximum)
        # 先登记将发布的ID；sendall成功后日志回调也可能失败，不能留下
        # “guest已接收、host却认为没有活跃请求”的异常窗口。
        self.active_request = self.next_id+1
        rid = self.send(wire.Type.GENERATE, payload)
        self.log('input', request_id=rid, tokens=list(tokens), suffix=suffix,
                 base_tokens=len(base), epoch=self.snapshot['epoch'], maximum=maximum)
        waiting_started=time.monotonic_ns();notice=time.monotonic()+30
        deadline = time.monotonic()+timeout;ids = [];timings = [];cancelled = False
        callback_error=None
        while True:
            # 定时显示真实已等待时间，不猜测完成百分比，也不重发GENERATE。
            # I/O轮询仍正常接收TOKEN/CANCEL；日志不改变GPU提交边界。
            if time.monotonic()>=notice:
                self.log('waiting',phase='stopping' if cancelled else ('generating' if ids else 'prefill'),
                         elapsed_ns=time.monotonic_ns()-waiting_started)
                notice=time.monotonic()+30
            want_stop=callback_error is not None
            if stopped and not cancelled and callback_error is None:
                try:want_stop=bool(stopped())
                except BaseException as error:
                    callback_error=error;want_stop=True
                    self.log('callback_error',request_id=rid,callback='stop',
                             error_type=type(error).__name__,message=str(error)[:512])
            if want_stop and not cancelled:
                control = self.send(wire.Type.CANCEL, struct.pack('<Q', rid))
                self.controls.add(control);cancelled = True
                self.log('stopping', request_id=rid)
            event = self.event_for(rid, deadline)
            if event is None:
                continue
            kind, p = event
            if kind == wire.Type.START:
                snapshot = wire.state(p)
                if snapshot['epoch'] != self.snapshot['epoch']:
                    raise wire.ProtocolError('START改变了epoch')
                self.log('prefill', request_id=rid, suffix=len(suffix), reused=len(base))
            elif kind == wire.Type.TOKEN:
                if len(p) != wire.TOKEN.size:
                    raise wire.ProtocolError('TOKEN长度非法')
                sequence, token, elapsed = wire.TOKEN.unpack(p)
                if sequence != len(ids) or token >= wire.VOCAB or (timings and elapsed < timings[-1]):
                    raise wire.ProtocolError('TOKEN顺序/时间/词表非法')
                ids.append(token);timings.append(elapsed)
                if len(ids) > maximum:
                    raise wire.ProtocolError('worker超出生成上限')
                self.log('token', request_id=rid, token=token, index=sequence, elapsed_ns=elapsed)
                if on_token and callback_error is None:
                    try:on_token(token)
                    except BaseException as error:
                        # 解码/输出失败也是应用层取消。不能直接抛出后让UI
                        # 接受新问题：原GPU请求仍可能在途，旧TOKEN也还在队列。
                        callback_error=error
                        self.log('callback_error',request_id=rid,callback='token',
                                 error_type=type(error).__name__,message=str(error)[:512])
            elif kind == wire.Type.DONE:
                if len(p) != wire.DONE.size+wire.STATE.size:
                    raise wire.ProtocolError('DONE长度非法')
                reason, count, reset, reserved, ttft, total = wire.DONE.unpack_from(p)
                if reason not in (1,2,3) or reserved or count != len(ids) or reset != int(reason == 3):
                    raise wire.ProtocolError('DONE计数/原因不符')
                self.update(p[wire.DONE.size:])
                if reason == 1 and (not ids or ids[-1] not in self.stop_ids):
                    raise wire.ProtocolError('EOS终态缺少实际stop token')
                if reason == 2 and len(ids) != maximum:
                    raise wire.ProtocolError('长度终态少生成token')
                self.ledger = [] if reason == 3 else base+suffix+ids[:-1]
                if self.snapshot['valid'] != len(self.ledger) or self.snapshot['ledger_sha'] != wire.ledger_hash(self.ledger):
                    raise wire.ProtocolError('guest实际KV账本与host推导不符')
                result = {'ids':ids,'reason':{1:'eos',2:'length',3:'stopped'}[reason],
                          'ttft_ns':ttft,'total_ns':total,'token_elapsed_ns':timings,
                          'reused_tokens':len(base),'prefill_tokens':len(suffix),
                          'valid_tokens':len(self.ledger),'epoch':self.snapshot['epoch'],
                          'dispatches':self.snapshot['dispatches']-dispatch_start,
                          'creates':self.snapshot['creates'],
                          'weight_storage_bytes':self.snapshot['weight_bytes']}
                self.log('done', request_id=rid, **result)
                self.active_request = None
                if callback_error is not None:
                    # CANCEL可能晚于EOS/长度终态，此时显式Reset清掉失败轮。
                    # RESET的接收循环也会排空晚到的CANCEL确认/无活跃ID错误。
                    if reason!=3:self.reset()
                    raise callback_error
                return result
            else:
                raise wire.ProtocolError('生成中收到不合法事件')

    def close(self):
        try:
            rid=self.send(wire.Type.CLOSE);deadline=time.monotonic()+180
            while True:
                event=self.receive(deadline)
                if event is None:continue
                kind,identifier,payload=event
                if identifier==rid and kind==wire.Type.CLOSED:
                    return self.update(payload)
                # 错误/用户退出时可能仍有旧请求的START/TOKEN/DONE排在
                # CLOSED前。只在明确关闭流程中丢弃，不把它们显示为新回答。
                if identifier==self.active_request and kind in (wire.Type.START,wire.Type.TOKEN,wire.Type.DONE,wire.Type.ERROR):
                    continue
                if identifier in self.controls and kind in (wire.Type.STOPPING,wire.Type.ERROR):
                    self.controls.remove(identifier);continue
                raise wire.ProtocolError('关闭流程收到不相关事件')
        finally:
            self.active_request=None
            self.sock.close()
