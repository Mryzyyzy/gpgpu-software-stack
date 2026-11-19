"""终端文字入口：文字层在host，GPU执行和KV由guest worker拥有。
stdout只写回答/用户命令结果，stderr写状态。Ctrl-C设置停止标记，
不从信号处理器调用模型或提前销毁在途资源。
"""
import argparse
import json
from pathlib import Path
import signal
import socket
import sys
import time
from .client import Client, ChatError
from .session import Conversation
from .text import ModelText
from .protocol import Type, ProtocolError, CONTEXT
from .terminal import Terminal


def run(args, text=None, connected_socket=None, terminal=None):
    text = text or ModelText(args.manifest)
    ui=terminal or Terminal()
    log_file = Path(args.log).open('x') if args.log else None
    cancel = [False];active = [False]
    def log(event, **fields):
        if log_file:
            log_file.write(json.dumps({'event':event,'monotonic_ns':time.monotonic_ns(),**fields},ensure_ascii=False)+'\n');log_file.flush()
        ui.event(event,fields)
    def interrupt(signum, frame):
        if active[0]:
            cancel[0] = True
        else:
            raise KeyboardInterrupt
    old = signal.signal(signal.SIGINT, interrupt)
    sock = connected_socket or socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    client = None
    handshaken = False
    conversation = Conversation(text, args.system)
    last_result = None
    try:
        if connected_socket is None:
            sock.connect(args.socket)
        client = Client(sock, text.identity, text.stop_ids, log)
        client.hello()
        handshaken = True
        ui.ready(client.snapshot.get('context',CONTEXT))
        while True:
            try:
                if args.prompt is not None:
                    question = args.prompt
                else:
                    ui.prompt()
                    line = sys.stdin.readline(16385)
                    if not line:
                        break
                    if len(line) > 16384:
                        if not line.endswith('\n'):
                            while True:
                                tail=sys.stdin.readline(16385)
                                if not tail or tail.endswith('\n'):break
                        raise ValueError('输入超过16384字符，请缩短')
                    question = line.rstrip('\r\n')
                interactive = args.prompt is None
                if interactive and question == '/quit':break
                if interactive and question == '/new':
                    before=client.snapshot['creates']
                    state=client.reset();conversation.clear();last_result=None
                    # 健康Reset不上传；LOST后这个命令可能真的Close/Open。
                    # 必须按实际Create计数说明，不能始终宣称“权重保持”。
                    message=('已重建设备并重新装载权重，开始新对话。' if state['creates']>before
                             else '已清空对话，权重保持装载。')
                    ui.notice(message);continue
                if interactive and question == '/help':
                    ui.notice('\n可用命令\n  /new    清空对话，保留已加载的权重\n'
                              '  /stats  查看会话和最近一轮统计\n  /quit   退出聊天\n'
                              '  Ctrl-C  生成时请求停止，等待当前计算安全结束');continue
                if interactive and question == '/stats':
                    s=client.command(Type.INFO,Type.INFORMATION)
                    summary={k:v for k,v in s.items() if not isinstance(v,bytes)}
                    # worker累计状态与上轮实测分开；last不包含尚未完成的请求。
                    if last_result:
                        summary['last_request']={
                            'generated_tokens':len(last_result['ids']),'reason':last_result['reason'],
                            'prefill_tokens':last_result['prefill_tokens'],'reused_tokens':last_result['reused_tokens'],
                            'ttft_seconds':last_result['ttft_ns']/1e9,'total_seconds':last_result['total_ns']/1e9}
                    if ui.tty:ui.statistics(summary)
                    else:print(json.dumps(summary,ensure_ascii=False))
                    continue
                if not question.strip():
                    if not interactive:raise ValueError('问题不能为空')
                    continue
                user_started=time.monotonic_ns()
                tokens, retained, removed = conversation.prepare(question,args.max_new)
                log('question',text=question,tokens=tokens,removed_turns=removed)
                if removed:ui.notice(f'已裁剪{removed}个旧轮次，将核对并重建KV。')
                stream = text.stream();parts=[];cancel[0]=False;active[0]=True;visible=[False]
                def token(value):
                    chunk=stream.put(value);parts.append(chunk)
                    if chunk and not visible[0]:
                        ui.begin_answer()
                        visible[0]=True;log('first_visible_text',elapsed_ns=time.monotonic_ns()-user_started)
                    ui.write_answer(chunk)
                result=client.generate(tokens,args.max_new,on_token=token,stopped=lambda:cancel[0])
                last_result=result
                ending=stream.finish();parts.append(ending)
                if ending and not visible[0]:ui.begin_answer()
                ui.write_answer(ending)
                print(flush=True);ui.end_answer()
                answer=''.join(parts)
                log('answer',text=answer,reason=result['reason'])
                if answer != text.decode(result['ids']):
                    raise ValueError('增量文字与完整decode不符')
                if result['reason'] != 'stopped':conversation.commit(retained,question,answer)
                ui.finished(result)
            except KeyboardInterrupt:
                if client.active_request is not None:raise
                ui.notice('\n输入已取消。')
            except ProtocolError as error:
                # 错帧/错request不是一句用户输入的问题，不能带着未确认的
                # GPU请求继续接下一问。外层finally负责关闭/清理自己的VM。
                log('protocol_error',error_type=type(error).__name__,message=str(error)[:512])
                raise
            except (ValueError, ChatError) as error:
                if client.active_request is not None:raise
                log('frontend_error',error_type=type(error).__name__,message=str(error)[:512])
                ui.notice('错误：'+str(error))
                if args.prompt is not None:return 1
            finally:
                active[0]=False
            if args.prompt is not None:break
    finally:
        prior_failure=sys.exc_info()[0] is not None
        try:
            if client is not None and handshaken:
                try:client.close()
                except (OSError,ValueError,RuntimeError,EOFError,TimeoutError) as close_error:
                    # 原生成超时/断连是主要原因；关闭也失败时保留它，
                    # 否则用户只能看到二次BrokenPipe而不知道第一处故障。
                    if not prior_failure:raise
                    print('异常收尾未收到CLOSED：'+str(close_error),file=sys.stderr)
            else:
                sock.close()
        finally:
            signal.signal(signal.SIGINT,old)
            if log_file:log_file.close()
    return 0


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--socket',required=True);p.add_argument('--manifest',required=True)
    p.add_argument('--max-new',type=int,default=16);p.add_argument('--system',default='你是一个简洁的助手。')
    p.add_argument('--prompt');p.add_argument('--log')
    args=p.parse_args()
    if not 1<=args.max_new<=64:p.error('max-new须为1–64')
    return run(args)


if __name__=='__main__':
    raise SystemExit(main())
