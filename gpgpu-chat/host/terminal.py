"""终端排版只消费已有状态，不计时、不发协议请求，也不接触模型。

角色标签、提示和耗时写stderr，回答仍流式写stdout。只有两个输出都连接
同一个交互终端时才右对齐日志。每条日志追加一行并保留，文件/管道保持
普通文本和原回答字节；不移动游标去覆盖或擦除历史输出。
"""
import os
import shutil
import sys
import unicodedata


def duration(seconds):
    """统一显示人能读的经过时间；使用协议实测值，不虚构进度百分比。"""
    seconds=max(0,seconds)
    if seconds<60:return f'{seconds:.1f}秒'
    minutes,rest=divmod(int(seconds),60)
    if minutes<60:return f'{minutes}分{rest:02d}秒'
    hours,minutes=divmod(minutes,60)
    return f'{hours}小时{minutes:02d}分{rest:02d}秒'


def width(text):
    # 中文通常占两列，不能用len直接对齐统计或裁剪等待行。
    return sum(0 if unicodedata.combining(c) or unicodedata.category(c) in ('Mn','Me','Cf') else
               2 if unicodedata.east_asian_width(c) in ('W','F') else 1 for c in text)


class Terminal:
    def __init__(self):
        self.out,self.err=sys.stdout,sys.stderr
        self.tty=self.out.isatty() and self.err.isatty()
        if self.tty:
            try:
                # 两个输出也可能分别指向不同终端，此时不能共用正文列位置。
                a,b=os.fstat(self.out.fileno()),os.fstat(self.err.fileno())
                self.tty=(a.st_dev,a.st_ino)==(b.st_dev,b.st_ino)
            except (OSError,ValueError):self.tty=False
        self.answer_open=False
        self.column=0              # 正文当前行的显示列，不是UTF-8字节数。

    def columns(self):
        try:return os.get_terminal_size(self.err.fileno()).columns
        except (OSError,ValueError):return shutil.get_terminal_size(fallback=(80,24)).columns

    def notice(self,message):
        if self.tty and self.answer_open and self.column:print(file=self.err)
        print(message,file=self.err,flush=True)
        self.column=0

    def status(self,message):
        if not self.tty:
            if self.answer_open:print(file=self.err)
            self.notice(message);return
        # 给最右边留一列，避免自动折行。当前行左侧若已有部分回答，
        # 用空格补到右侧日志位置；每条日志都换行，后续正文从左侧继续。
        # 没有新token时左侧自然留白，先前30/60/90秒的日志全部保留。
        start=max(0,self.columns()-1-width(message))
        if self.column and self.column+2>start:
            # 长句放不下时给日志单独一行，保留完整文字和完整日志；
            # 不裁剪消息，也不把用于排版的空格/换行写进stdout回答流。
            print(file=self.err,flush=True);self.column=0
        print(' '*max(0,start-self.column)+message,file=self.err,flush=True)
        self.column=0

    def event(self,event,fields):
        if event=='waiting':
            # 心跳在右侧逐行追加，完整事件同时写入JSONL；没有刷新线程，
            # 也不会为了刷新界面重复GENERATE或阻塞token的接收。
            phase={'loading':'正在加载模型','prefill':'正在处理问题',
                   'generating':'GPU生成中','stopping':'正在安全停止'}[fields['phase']]
            self.status(f"{phase} · 已等待 {fields['elapsed_ns']/1e9:.0f}秒")
        elif event in ('loading','prefill'):
            self.status('  '+{'loading':'正在加载模型…','prefill':'正在处理问题…'}[event])
        elif event=='stopping':
            self.status('  已请求停止，等待当前计算完成…')
        # token事件只写JSONL；界面沿用已有等待心跳，避免每个token多打一条日志。

    def ready(self,context):
        if not self.tty:
            self.notice(f'已就绪：Qwen2.5-0.5B-Instruct，上下文 {context} token');return
        line='─'*min(60,max(12,shutil.get_terminal_size().columns-1))
        self.notice(f'\n{line}\n千问 · GPGPU 本地对话\n'
                    f'模型  Qwen2.5-0.5B-Instruct    上下文 {context} token\n'
                    '/new 新对话  /stats 统计  /help 帮助  /quit 退出\n'+line)

    def prompt(self):
        print('\n你 › ' if self.tty else '你> ',end='',file=self.err,flush=True)

    def begin_answer(self):
        if self.answer_open:return
        if self.tty:self.notice('\n千问 ›')
        self.answer_open=True
        self.column=0

    def write_answer(self,chunk):
        # stdout只追加模型原始文字。记录列位置供下一条日志补齐空格，
        # 不重放上一条状态、不改写旧行；对齐空格和显示换行只走stderr。
        self.out.write(chunk);self.out.flush()
        if not self.tty:return
        columns=max(1,self.columns())
        for c in chunk:
            if c in ('\n','\r'):self.column=0
            elif c=='\t':self.column=min(columns-1,(self.column//8+1)*8)
            elif c=='\b':self.column=max(0,self.column-1)
            else:
                size=width(c)
                if size:self.column=size if self.column+size>columns else self.column+size

    def end_answer(self):
        # 调用前CLI已把剩余UTF-8与结尾换行写到stdout，之后才显示统计。
        self.answer_open=False
        self.column=0

    def finished(self,result):
        ttft=result['ttft_ns']/1e9
        total=result.get('total_ns',result['ttft_ns'])/1e9
        self.notice(f"  首 token {duration(ttft)} · 总耗时 {duration(total)} · "
                    f"生成 {len(result['ids'])} token")
        if result['reason']=='length':self.notice('  提示：已达到生成长度上限，回答可能被截断。')
        elif result['reason']=='stopped':self.notice('  已停止本轮，未将本轮回答加入对话历史。')

    def statistics(self,summary):
        def rows(title,values):
            print('\n'+title,file=self.out)
            for label,value in values:
                print('  '+label+' '*(14-width(label))+str(value),file=self.out)
        # 只展示已有事实；模型创建次数能区分正常/new与LOST后的重新装载。
        rows('会话统计',[
            ('上下文使用',f"{summary['valid']} / {summary['context']} token"),
            ('模型创建',f"{summary['creates']:,} 次"),
            ('GPU累计提交',f"{summary['dispatches']:,} 次"),
            ('权重占用',f"{summary['weight_bytes']/(1<<20):.1f} MiB"),
        ])
        last=summary.get('last_request')
        if last:
            rows('最近一轮',[
                ('首 token',duration(last['ttft_seconds'])),('总耗时',duration(last['total_seconds'])),
                ('生成数量',f"{last['generated_tokens']} token"),
                ('输入预填充',f"{last['prefill_tokens']} token"),
                ('KV复用',f"{last['reused_tokens']} token"),
                ('结束原因',{'eos':'正常完成','length':'达到长度上限','stopped':'用户停止'}[last['reason']]),
            ])
        self.out.flush()
