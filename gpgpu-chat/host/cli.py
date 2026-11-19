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
from .protocol import Type, ProtocolError


def run(args, text=None, connected_socket=None):
    text = text or ModelText(args.manifest)
    log_file = Path(args.log).open('x') if args.log else None
    cancel = [False];active = [False]
    def log(event, **fields):
        if log_file:
            log_file.write(json.dumps({'event':event,'monotonic_ns':time.monotonic_ns(),**fields},ensure_ascii=False)+'\n');log_file.flush()
        descriptions = {'loading':'模型校验/装载中……','prefill':'正在处理输入……',
                        'stopping':'已请求停止，等待当前GPU计算安全结束……'}
        if event in descriptions:
            print(descriptions[event], file=sys.stderr, flush=True)
        if event=='waiting':
            phase={'loading':'模型校验/装载','prefill':'输入预填充','generating':'GPU生成','stopping':'等待安全停止'}[fields['phase']]
            print(f"{phase}中，已等待{fields['elapsed_ns']/1e9:.0f}秒……",file=sys.stderr,flush=True)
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
        print('已就绪：Qwen2.5-0.5B-Instruct，QEMU GPGPU fast，context=256',file=sys.stderr)
        while True:
            try:
                if args.prompt is not None:
                    question = args.prompt
                else:
                    print('你> ',end='',file=sys.stderr,flush=True)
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
                    print(message,file=sys.stderr);continue
                if interactive and question == '/help':
                    print('/new 新对话；/stats 统计；/quit 退出；生成中Ctrl-C停止。',file=sys.stderr);continue
                if interactive and question == '/stats':
                    s=client.command(Type.INFO,Type.INFORMATION)
                    summary={k:v for k,v in s.items() if not isinstance(v,bytes)}
                    # worker累计状态与上轮实测分开；last不包含尚未完成的请求。
                    if last_result:
                        summary['last_request']={
                            'generated_tokens':len(last_result['ids']),'reason':last_result['reason'],
                            'prefill_tokens':last_result['prefill_tokens'],'reused_tokens':last_result['reused_tokens'],
                            'ttft_seconds':last_result['ttft_ns']/1e9,'total_seconds':last_result['total_ns']/1e9}
                    print(json.dumps(summary,ensure_ascii=False));continue
                if not question.strip():
                    if not interactive:raise ValueError('问题不能为空')
                    continue
                user_started=time.monotonic_ns()
                tokens, retained, removed = conversation.prepare(question,args.max_new)
                log('question',text=question,tokens=tokens,removed_turns=removed)
                if removed:print(f'已裁剪{removed}个旧轮次，将核对并重建KV。',file=sys.stderr)
                stream = text.stream();parts=[];cancel[0]=False;active[0]=True;visible=[False]
                def token(value):
                    chunk=stream.put(value);parts.append(chunk)
                    if chunk and not visible[0]:
                        visible[0]=True;log('first_visible_text',elapsed_ns=time.monotonic_ns()-user_started)
                    print(chunk,end='',flush=True)
                result=client.generate(tokens,args.max_new,on_token=token,stopped=lambda:cancel[0])
                last_result=result
                ending=stream.finish();parts.append(ending);print(ending,flush=True)
                answer=''.join(parts)
                log('answer',text=answer,reason=result['reason'])
                if answer != text.decode(result['ids']):
                    raise ValueError('增量文字与完整decode不符')
                if result['reason'] != 'stopped':conversation.commit(retained,question,answer)
                reason={'eos':'模型结束标记','length':'达到长度上限，回答可能被截断','stopped':'用户停止'}[result['reason']]
                print(f"[结束：{reason}；生成{len(result['ids'])} token；首token {result['ttft_ns']/1e9:.2f}秒]",file=sys.stderr)
            except KeyboardInterrupt:
                if client.active_request is not None:raise
                print('\n输入已取消。',file=sys.stderr)
            except ProtocolError as error:
                # 错帧/错request不是一句用户输入的问题，不能带着未确认的
                # GPU请求继续接下一问。外层finally负责关闭/清理自己的VM。
                log('protocol_error',error_type=type(error).__name__,message=str(error)[:512])
                raise
            except (ValueError, ChatError) as error:
                if client.active_request is not None:raise
                log('frontend_error',error_type=type(error).__name__,message=str(error)[:512])
                print('错误：'+str(error),file=sys.stderr)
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
