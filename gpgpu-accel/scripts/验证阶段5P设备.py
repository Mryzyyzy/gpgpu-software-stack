#!/usr/bin/env python3
"""host：直接走QTest协议和PCI BAR验证容量、清零、采样与显存VMA驻留。
不直接调用设备内部函数；每一配置独立QEMU进程，异常也保证退出。
"""
import argparse,json,os,pathlib,subprocess,re
ROOT=pathlib.Path(__file__).resolve().parents[3]
CTRL=0xfea00000
VRAM=0x800000000
# 独立公开协议测试常量，按手册固定offset；避免测试从实现状态反推期望。
VRAM_LO,VRAM_HI=0x0c,0x10
GLOBAL_CTRL,GLOBAL_STATUS=0x100,0x104
ENGINE_RESET=0x640
ACCESS_INDEX,ACCESS_DATA,ACCESS_WORDS,ACCESS_CLEAR=0x840,0x844,0x848,0x84c
ZERO_LO,ZERO_HI,ZERO_LENGTH,ZERO_SEQ=0x880,0x884,0x888,0x88c
ZERO_COMMAND,ZERO_STATUS,ZERO_DONE_SEQ=0x890,0x894,0x898
MAINT_VRAM_LO,MAINT_VRAM_HI,MAINT_LENGTH=0x808,0x80c,0x810
MAINT_VALUE,MAINT_COMMAND,MAINT_STATUS=0x814,0x818,0x81c
class Device:
    def __init__(self, qemu, size, extra=''):
        self.p=subprocess.Popen([str(qemu),'-M','q35,hpet=off','-accel','qtest',
            '-display','none','-nodefaults','-qtest','stdio','-S','-device',
            f'gpgpu,addr=04.0,vram_size={size},experimental-gpuvm=on,experimental-replay=on,experimental-maintenance=on,experimental-access=on,experimental-vram=on'+extra],
            stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,text=True)
        for reg,value in [(0x10,CTRL|4),(0x14,0),(0x18,VRAM&0xffffffff|12),(0x1c,VRAM>>32),(0x20,0xfeb90000),(4,6)]:
            self.cmd(f'outl 0xcf8 {0x80002000+reg:#x}')
            self.cmd(f'outl 0xcfc {value:#x}')
    def cmd(self,c):
        self.p.stdin.write(c+'\n'); self.p.stdin.flush()
        line=self.p.stdout.readline().strip();assert line.startswith('OK'),(c,line)
        return line.split()[1:]
    def rd(self,reg):return int(self.cmd(f'readl {CTRL+reg:#x}')[0],0)
    def wr(self,reg,v):self.cmd(f'writel {CTRL+reg:#x} {v:#x}')
    def read(self,offset):return int(self.cmd(f'readl {VRAM+offset:#x}')[0],0)
    def write(self,offset,v):self.cmd(f'writel {VRAM+offset:#x} {v:#x}')
    def memory(self):
        # 对命名VMA统计RSS+Swap，防止换出后误判为稀疏。
        lines=pathlib.Path(f'/proc/{self.p.pid}/smaps').read_text().splitlines()
        active=False; out={'Rss':0,'Swap':0,'Size':0}
        for line in lines:
            if re.match(r'^[0-9a-f]+-',line):active='[anon:gpgpu-vram]' in line
            elif active:
                key=line.partition(':')[0]
                if key in out:out[key]+=int(line.split()[1])
        assert out['Size']>0,'宿主不支持显存VMA命名，不能伪报RSS通过'
        return out
    def close(self):
        self.p.terminate()
        try:self.p.wait(timeout=5)
        except subprocess.TimeoutExpired:self.p.kill();self.p.wait()
def run(qemu,size):
    d=Device(qemu,str(size));row={'capacity':size}
    try:
        assert d.rd(VRAM_LO)+(d.rd(VRAM_HI)<<32)==size
        assert d.rd(ACCESS_WORDS)==size//4096//32
        row['initial']=d.memory(); assert row['initial']['Rss']+row['initial']['Swap']<=16384
        points={0,(64<<20)-4,64<<20,size-4096}
        if size>4<<30:points.update({(4<<30)-4,4<<30,(6<<30)})
        points={x for x in points if x<size}
        for i,x in enumerate(sorted(points)):
            assert d.read(x)==0;d.write(x,0x12340000+i)
        for i,x in enumerate(sorted(points)):assert d.read(x)==0x12340000+i
        # 独立维护RMW置位：高位页必须命中对应位图word，取样后清零。
        high=size-4096
        d.wr(MAINT_VRAM_LO,high&0xffffffff);d.wr(MAINT_VRAM_HI,high>>32);d.wr(MAINT_LENGTH,4);d.wr(MAINT_VALUE,1);d.wr(MAINT_COMMAND,3)
        assert d.rd(MAINT_STATUS)==1
        d.wr(ACCESS_INDEX,(high//4096)//32);assert d.rd(ACCESS_DATA)&(1<<((high//4096)%32))
        assert d.rd(ACCESS_DATA)==0
        d.wr(ACCESS_INDEX,d.rd(ACCESS_WORDS)); assert d.rd(ACCESS_DATA)==0; d.wr(ACCESS_CLEAR,0xffffffff)
        # 清零一页，邻页模式保持；无须实写整个大BO。
        d.write(4096,0xfeedbeef)
        d.wr(ZERO_LO,0);d.wr(ZERO_HI,0);d.wr(ZERO_LENGTH,4096);d.wr(ZERO_SEQ,7);d.wr(ZERO_COMMAND,1)
        assert d.rd(ZERO_STATUS)==1 and d.rd(ZERO_DONE_SEQ)==7 and d.read(0)==0 and d.read(4096)==0xfeedbeef
        d.wr(ZERO_LENGTH,4097);d.wr(ZERO_COMMAND,1);assert d.rd(ZERO_STATUS)==2
        # 真实写64MiB，逐页写满，测量初值/已用/reset三个阶段。
        payload='0x'+'a5'*(64<<10)
        for off in range(0,64<<20,64<<10):d.cmd(f'write {VRAM+off:#x} 0x10000 {payload}')
        row['written']=d.memory();assert row['written']['Rss']+row['written']['Swap']<=131072
        d.wr(ENGINE_RESET,1);assert d.read(0)==0xa5a5a5a5
        d.wr(GLOBAL_CTRL,2);assert d.read(0)==0 and d.read(size-4096)==0
        row['reset']=d.memory();assert row['reset']['Rss']+row['reset']['Swap']<=16384
        print(json.dumps(row),flush=True)
    finally:d.close()
def negatives(qemu):
    import resource
    for size in ('0','32M','96M','32G','18446744073709551615'):
        r=subprocess.run([str(qemu),'-M','q35','-display','none','-S','-device',f'gpgpu,vram_size={size}'],capture_output=True,timeout=15)
        assert r.returncode and b'vram_size' in r.stderr,(size,r.stderr)
        print('5P_BAD_SIZE',size,'PASS')
    d=Device(qemu,'8G',',x-vram-zero-fail-after=1')
    try:
        d.write(0,123);d.write(4096,456)
        for seq,offset,status in [(1,0,1),(2,4096,3)]:
            d.wr(ZERO_LO,offset);d.wr(ZERO_HI,0);d.wr(ZERO_LENGTH,4096);d.wr(ZERO_SEQ,seq);d.wr(ZERO_COMMAND,1)
            assert d.rd(ZERO_STATUS)==status and d.rd(ZERO_DONE_SEQ)==seq
        assert d.read(0)==0 and d.read(4096)==456
        print('5P_ZERO_INJECT PASS')
    finally:d.close()
    d=Device(qemu,'8G',',x-vram-discard-fail-after=1')
    try:
        d.write(0,123);d.wr(GLOBAL_CTRL,2)
        assert d.rd(GLOBAL_STATUS)&4 and d.read(0)!=123
        d.wr(GLOBAL_CTRL,2);assert d.read(0)==0
        print('5P_DISCARD_FAILURE PASS')
    finally:d.close()
    # 仅限制子进程地址空间，不用全局OOM验证内存不足。
    def limit():resource.setrlimit(resource.RLIMIT_AS,(2<<30,2<<30))
    r=subprocess.run([str(qemu),'-M','q35','-m','128M','-display','none','-S','-device','gpgpu,vram_size=8G'],capture_output=True,preexec_fn=limit,timeout=15)
    assert r.returncode and b'VRAM backing' in r.stderr,r.stderr
    print('5P_ALLOC_FAILURE PASS')

if __name__=='__main__':
    p=argparse.ArgumentParser();p.add_argument('--qemu',type=pathlib.Path,default=ROOT/'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64');p.add_argument('--sizes',default='67108864,1073741824,8589934592,17179869184');a=p.parse_args()
    for size in map(int,a.sizes.split(',')):run(a.qemu,size)
    negatives(a.qemu)
    print('5P_DEVICE=PASS')
