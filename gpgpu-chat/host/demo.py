"""一个入口启动QEMU及文字前端；只回收本进程创建的虚拟机。
大模型/参考缺失时明确失败，运行期间不联网、不自动下载或替换权重。
"""
import argparse
from pathlib import Path
import sys
import tempfile
import uuid
from .launch import VM,STACK
from .text import ModelText
from . import cli


def main():
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--profile',choices=['mixed','fp32'],default='mixed')
    p.add_argument('--diagnostic',action='store_true')
    p.add_argument('--strategy',choices=['direct','snapshot','causal'],default='causal',help='direct基线；snapshot参数对照；causal开启可见KV范围裁剪')
    p.add_argument('--run-dir',type=Path)
    p.add_argument('--max-new',type=int,default=16)
    p.add_argument('--system',default='你是一个简洁的助手。')
    p.add_argument('--prompt',help='只回答这一问后退出；省略进入连续对话')
    a=p.parse_args()
    if not 1<=a.max_new<=64:p.error('max-new须为1–64')
    directory=a.run_dir or Path(tempfile.gettempdir())/('gchat-'+uuid.uuid4().hex[:12])
    manifest=STACK/f'gpgpu-llm/build/6-chat/{a.profile}/chat-model.json'
    print('正在检查冻结模型与tokenizer……',file=sys.stderr,flush=True)
    text=ModelText(manifest,verify_weights=True)
    mode={'direct':'worker','snapshot':'worker-snapshot','causal':'worker-causal'}[a.strategy]
    vm=VM(directory,a.profile,a.diagnostic,mode=mode)
    try:
        print(f'QEMU已启动；启动日志：{vm.run}/guest.log',file=sys.stderr,flush=True)
        # connect只等待QEMU创建本机端口，模型装载由HELLO/READY协议报告。
        # 此处探测连接必须交给同一Client使用，不能连上又关闭造成guest EOF。
        sock=vm.connect()
        args=argparse.Namespace(manifest=str(manifest),socket=str(vm.port),
            max_new=a.max_new,system=a.system,prompt=a.prompt,log=str(vm.run/'chat.jsonl'))
        result=cli.run(args,text=text,connected_socket=sock)
        vm.identity.update(application_outcome='SUCCESS' if not result else 'FAIL',application_exit_code=result)
        return result
    except BaseException as error:
        # 清理QEMU可能返回0，必须独立记录前端的原始失败，不能以进程
        # 退出码替代问答/预算结果。当前run身份由finally的close一并落盘。
        vm.identity.update(application_outcome='CANCELLED' if isinstance(error,KeyboardInterrupt) else 'FAIL',
                           application_error_type=type(error).__name__,application_error=str(error)[:512])
        raise
    finally:
        # CLI正常收到CLOSED后才结束模拟器；错误/中断时关闭自己的独立VM，
        # 原根盘及模型盘均不可变，不干扰用户其他QEMU进程。
        vm.close()


if __name__=='__main__':
    try:raise SystemExit(main())
    except KeyboardInterrupt:
        print('启动已取消，本次虚拟机已关闭。',file=sys.stderr);raise SystemExit(130)
    except (ValueError,OSError,RuntimeError,EOFError,TimeoutError) as error:
        print('聊天启动/运行失败：'+str(error),file=sys.stderr);raise SystemExit(1)
