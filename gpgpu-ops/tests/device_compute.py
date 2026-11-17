#!/usr/bin/env python3
"""5A-2/3设备门禁：只走QTest PCI/MMIO/guest RAM，不调用内部数学函数。

CPU oracle用Python double/独立位常量；builtin和fast均消费真实descriptor。
固定散布的SYSTEM物理页可人为撤PTE，观察FQ并走原维护邮箱恢复原seq/fence。
"""
import pathlib, runpy, struct, math, random, json, time, subprocess
ROOT=pathlib.Path(__file__).resolve().parents[3]
OPS=ROOT/'gpgpu-software-stack/gpgpu-ops'
Device=runpy.run_path(str(ROOT/'gpgpu-software-stack/gpgpu-accel/scripts/验证阶段5P设备.py'))['Device']
QEMU=ROOT/'qemu-camp-2026-exper-Mryzyyzy/build/qemu-system-x86_64'
CODE,ARGS,A,B,C,STACK=0x410000,0x420000,0x430000,0x440000,0x450000,0x460000
R,W,X,V=4,8,16,32
DOORBELL=0xfeb90000
def f32(x): return struct.unpack('<f',struct.pack('<f',x))[0]
def floats(xs): return struct.pack('<'+'f'*len(xs),*xs)
def words(xs): return struct.pack('<'+'I'*len(xs),*xs)
def package(id):
    body=(OPS/'build/rv32'/('vector-add.bin' if id==13 else 'gemm.bin')).read_bytes()
    schema={13:0x103,2:0x101,3:0x102}[id]
    return struct.pack('<IIHHIIIII',0x0400006f,0x4b504747,1,0,64,64+len(body),id,schema,0)+bytes(32)+body

class Compute(Device):
    def __init__(self, backend='fast', vram=False, native=False):
        # qtest加速器本身不会跑guest指令；不加-S，否则虚拟时钟被暂停，
        # clock_step虽递增数值却不执行watchdog，无法测试真实期限。
        self.p=subprocess.Popen([str(QEMU),'-M','q35,hpet=off','-accel','qtest',
            '-display','none','-nodefaults','-qtest','stdio','-device',
            'gpgpu,addr=04.0,vram_size=64M,experimental-gpuvm=on,experimental-replay=on,'
            'experimental-maintenance=on,experimental-access=on,experimental-vram=on,'
            f'experimental-kernel-abi=on,compute-backend={backend},compute-native-rne='+('on' if native else 'off')],
            stdin=subprocess.PIPE,stdout=subprocess.PIPE,stderr=subprocess.DEVNULL,text=True)
        for reg,value in ((0x10,0xfea00004),(0x14,0),(0x18,12),(0x1c,8),(0x20,DOORBELL),(4,6)):
            self.cmd(f'outl 0xcf8 {0x80002000+reg:#x}');self.cmd(f'outl 0xcfc {value:#x}')
        self.root,self.l2,self.ring,self.fq=0x100000,0x104000,0x108000,0x109000
        self.tail=self.seq=0; self.maps={}; self.vram=vram
        self.put(self.root,bytes(8192));self.put(self.l2,bytes(8192));self.put(self.ring,bytes(4096));self.put(self.fq,bytes(4096))
        self.put64(self.root+8,self.l2|3)
        for va in (CODE,ARGS,A,B,C,STACK):
            for i in range(4):
                self.maps[va+i*4096]=0x200000+(va-CODE)*2+i*8192
                self.map(va+i*4096,self.maps[va+i*4096],R|W|X)
        self.wr(0x600,1);self.wr64(0x604,self.root);self.wr(0x60c,1)
        assert self.rd(0x610)==1
        self.epoch=self.rd64(0x620);self.reset_epoch=self.rd64(0x634)
        self.wr(0x100,1);self.wr64(0x504,self.ring);self.wr(0x50c,4);self.wr(0x518,1)
        self.wr64(0x700,self.fq);self.wr(0x708,16);self.wr(0x714,1)
    def put(self,addr,data): self.cmd(f'write {addr:#x} {len(data):#x} 0x{data.hex()}')
    def get(self,addr,n): return bytes.fromhex(self.cmd(f'read {addr:#x} {n:#x}')[0][2:])
    def put64(self,addr,value): self.put(addr,struct.pack('<Q',value))
    def wr64(self,reg,value):self.wr(reg,value&0xffffffff);self.wr(reg+4,value>>32)
    def rd64(self,reg):return self.rd(reg)|(self.rd(reg+4)<<32)
    def map(self,va,physical,perms):self.put64(self.l2+((va>>12)&1023)*8,physical|perms|1 if physical else 0)
    def va_put(self,va,data):
        while data:
            n=min(len(data),4096-(va&4095));self.put(self.maps[va&~4095]+(va&4095),data[:n]);va+=n;data=data[n:]
    def va_get(self,va,n):
        out=b''
        while n:
            chunk=min(n,4096-(va&4095));out+=self.get(self.maps[va&~4095]+(va&4095),chunk);va+=chunk;n-=chunk
        return out
    def launch(self,blob,slots,cycles=1000000,entry=CODE,args_address=ARGS):
        self.va_put(entry,blob);self.va_put(args_address,struct.pack('<8Q',*slots))
        self.seq+=2
        desc=struct.pack('<HBBHHIIQ',2,1,0,64,0,1,0,self.seq-1)
        desc+=struct.pack('<QQ6HIII',entry,args_address,1,1,1,1,1,1,0,64,cycles)
        fence=struct.pack('<HBBHHIIQ',2,3,0,64,0,1,0,self.seq)+bytes(40)
        self.put(self.ring+(self.tail%4)*64,desc)
        self.put(self.ring+((self.tail+1)%4)*64,fence)
        self.tail+=2;self.cmd(f'writel {DOORBELL:#x} {self.tail:#x}')
    def poll(self,predicate):
        for _ in range(4000):
            if predicate():return
            self.cmd('clock_step 10000')
        raise AssertionError(('poll timeout',hex(self.rd(0x528)),hex(self.rd(0x780))))
    def done(self):
        self.poll(lambda:self.rd(0x510)==self.tail or self.rd(0x528)!=0)
        assert self.rd(0x528)==0,hex(self.rd(0x528))
        assert self.rd64(0x520)==self.seq
    def fault(self,index=0):
        self.poll(lambda:self.rd(0x70c)==index+1 or self.rd(0x528)!=0)
        assert self.rd(0x528)==0
        data=self.get(self.fq+(index%16)*64,64)
        assert self.rd(0x510)==self.tail-2 and self.rd(0x780)&6==6
        f=struct.unpack_from('<4Q',data,8)
        assert f[:3]==(self.epoch,self.reset_epoch,self.seq-1)
        return f
    def control(self,command,f):
        self.wr(0x744,1);self.wr64(0x748,f[0]);self.wr64(0x750,f[2]);self.wr64(0x758,f[3])
        self.wr(0x740,command);return self.rd(0x770)
    def resume(self,f,index=0):
        # 在暂停窗口改表，再QUIESCE/INSTALL_ROOT完成TLB失效，不能私自清fault。
        self.wr(0x744,1);self.wr64(0x748,f[0]);self.wr64(0x750,f[2]);self.wr64(0x758,f[3])
        self.wr64(0x760,self.root);self.wr64(0x768,self.epoch+index+1)
        self.wr(0x740,2);assert self.rd(0x770)==1
        self.wr(0x710,index+1);assert self.control(3,f)==1

def basic():
    rng=random.Random(0x5a100001)
    for backing in ('system','vram'):
      for id,m,n,k in ((13,37,0,0),(3,5,1,7),(2,3,5,7),(2,8,8,8),(2,1,1,257)):
        av=[rng.uniform(-1,1) for _ in range(m if id==13 else m*k)]
        bv=[rng.uniform(-1,1) for _ in range(m if id==13 else k*n)]
        av,bv=list(map(f32,av)),list(map(f32,bv))
        expected=[x+y for x,y in zip(av,bv)] if id==13 else [sum(av[i*k+z]*bv[z*n+j] for z in range(k)) for i in range(m) for j in range(n)]
        results=[]
        for backend in ('builtin','fast'):
            d=Compute(backend)
            try:
                if backing=='vram':
                    # 实际目标是BAR2高64位CPU窗口，PTE中保存VRAM offset。
                    for base in (A,B,C):
                        off=0x10000+(base-A)
                        d.maps[base]=0x800000000+off
                        d.map(base,off,R|W|V)
                d.va_put(A,floats(av));d.va_put(B,floats(bv))
                started=time.monotonic_ns()
                d.launch(package(id),[A,B,C,m,n,k,0,0]);d.done()
                elapsed=time.monotonic_ns()-started
                actual=struct.unpack('<'+'f'*len(expected),d.va_get(C,len(expected)*4))
                assert all(abs(x-y)<=1e-5+1e-4*abs(y) for x,y in zip(actual,expected)),(backend,id,actual,expected)
                if backend=='fast':
                    assert d.rd64(0x8e0)==1 and d.rd64(0x8e8)==0
                    assert 0<d.rd64(0x908)<=262144
                    assert d.rd64(0x900)==(m if id==13 else m*n*k)
                    print('5A23_OBSERVATION '+json.dumps({'id':id,'shape':[m,n,k],
                        'backing':backing,'backend':backend,'fast_jobs':d.rd64(0x8e0),
                        'fallbacks':d.rd64(0x8e8),'steps':d.rd64(0x8f0),
                        'data_bytes':d.rd64(0x8f8),'mac_or_add':d.rd64(0x900),
                        'execution_object_bytes':d.rd64(0x908),'max_step_host_ns':d.rd64(0x910),
                        'qtest_driver_elapsed_ns':elapsed}),flush=True)
                results.append(actual)
            finally:d.close()
        assert results[0]==results[1]
        print('THREE_WAY',backing,id,m,n,k,'PASS',flush=True)

def replay():
    # B在第1025个K缺页；修改已读取的A前缀，恢复后必须保留旧归约。
    # C第一页末输出成功，第二页缺页；修改已写输出，恢复后必须不重写前缀。
    for kind in ('k','output','package','args','permission','reset','abort','timeout','bad-dma','bad-dma-output'):
        d=Compute()
        try:
            id,m,n,k=(3,1,1,1025) if kind=='k' else (13,2,0,0)
            out=C+4092 if kind=='output' else C
            d.va_put(A,floats([1.0]*(1025 if kind=='k' else 2)))
            d.va_put(B,floats([2.0]*(1025 if kind=='k' else 2)))
            missing=B+4096 if kind=='k' else C+4096 if kind=='output' else A
            entry=CODE+4096-68 if kind=='package' else CODE
            if kind=='package':missing=CODE+4096
            if kind=='args':
                # 参数跨页的进度由状态机保存；replay前端本身会预检查args，
                # 此例验证其缺页路径，后端页内读取仍由同一helpers完成。
                missing=ARGS
            if kind=='bad-dma':d.map(A,0x100000000000,R)
            elif kind=='bad-dma-output':d.map(C,0x100000000000,R|W)
            else:d.map(missing,0,R)
            if kind=='permission':
                missing=C;d.map(A,d.maps[A],R);d.map(C,d.maps[C],R)
            d.launch(package(id),[A,B,out,m,n,k,0,0],entry=entry)
            if kind.startswith('bad-dma'):
                d.poll(lambda:d.rd(0x528)!=0);assert d.rd(0x70c)==0
                assert d.rd64(0x8e8)==0, 'DMA错误不能切到builtin重试'
            else:
                f=d.fault()
                if kind=='k':
                    assert d.rd(0x918)==0 and d.rd(0x91c)==1024 and d.rd(0x920)==1
                    assert d.rd(0x924)==3
                    d.va_put(A,floats([99.0]*1024))
                if kind=='output':
                    assert d.rd(0x918)==1 and d.rd(0x920)==2
                    d.va_put(C+4092,floats([123.0]))
                if kind=='reset':
                    d.wr(0x640,1);assert d.control(3,f)!=1
                    d.cmd('clock_step 10000000');assert d.va_get(C,4)==bytes(4)
                elif kind=='abort':
                    assert d.control(4,f)==1
                    assert d.control(3,f)!=1
                    d.cmd('clock_step 10000000');assert d.va_get(C,4)==bytes(4)
                elif kind=='timeout':
                    d.cmd('clock_step 1100000000');assert d.rd(0x528)&256
                    assert d.control(3,f)!=1
                else:
                    if kind=='package':
                        # 已快照头不得在暂停后被guest改写，正文仍从未读片段继续。
                        d.va_put(entry,bytes(64))
                    d.map(missing,d.maps[missing],R|W|X)
                    d.resume(f);d.done();assert d.control(3,f)!=1
                    if kind=='k':assert struct.unpack('<f',d.va_get(C,4))[0]==2050.0
                    elif kind=='output':assert struct.unpack('<2f',d.va_get(out,8))==(123.0,3.0)
                    else:assert struct.unpack('<2f',d.va_get(C,8))==(3.0,3.0)
                assert d.rd64(0x908)<=262144
            print('REPLAY',kind,'PASS',flush=True)
        finally:d.close()

def revoke_and_reuse():
    # 归约暂停后降权另一页：必须再fault，不能用已缓存的宿主指针绕过W。
    d=Compute()
    try:
        d.va_put(A,floats([1.0]*1025));d.va_put(B,floats([2.0]*1025))
        d.map(B+4096,0,R);d.launch(package(3),[A,B,C,1,1,1025,0,0]);old=d.fault()
        d.map(B+4096,d.maps[B+4096],R);d.map(C,d.maps[C],R)
        d.resume(old);new=d.fault(1)
        assert d.rd(0x614)==C and (d.rd(0x61c)>>8)&255==3
        assert d.control(3,old)!=1
        d.map(C,d.maps[C],R|W);d.resume(new,1);d.done()
        assert d.va_get(C,4)==floats([2050.0])
        print('REPLAY revoke-permission stale-token PASS',flush=True)
    finally:d.close()

def metadata_snapshot():
    d=Compute()
    try:
        # 先在包正文缺页，再在args第二页缺页，分别触发两个游标的保存。
        # 已读参数前缀被guest改成B地址；恢复仍须用快照A，结果必须为3而非4。
        entry=CODE+4096-68;arg=ARGS+4096-32
        d.va_put(A,floats([1.0]));d.va_put(B,floats([2.0]))
        d.map(CODE+4096,0,R)
        d.launch(package(13),[A,B,C,1,0,0,0,0],entry=entry,args_address=arg);first=d.fault()
        d.map(CODE+4096,d.maps[CODE+4096],R|X);d.map(ARGS+4096,0,R)
        d.resume(first);second=d.fault(1)
        d.va_put(arg,struct.pack('<Q',B));d.map(ARGS+4096,d.maps[ARGS+4096],R)
        d.resume(second,1);d.done();assert d.va_get(C,4)==floats([3.0])
        print('REPLAY package-and-args-persistent-snapshot PASS',flush=True)
    finally:d.close()
    # engine reset后复用相同context/seq/GPUVA；旧epoch/token不得恢复新job。
    d=Compute()
    try:
        d.map(A,0,R);d.launch(package(13),[A,B,C,1,0,0,0,0]);old=d.fault()
        d.wr(0x640,1)
        d.wr(0x600,1);d.wr64(0x604,d.root);d.wr(0x60c,1)
        d.epoch=d.rd64(0x620);d.reset_epoch=d.rd64(0x634)
        d.tail=d.seq=0;d.wr(0x100,1);d.wr64(0x504,d.ring);d.wr(0x50c,4);d.wr(0x518,1)
        d.wr64(0x700,d.fq);d.wr(0x708,16);d.wr(0x714,1)
        d.va_put(A,floats([1.0]));d.va_put(B,floats([2.0]));d.launch(package(13),[A,B,C,1,0,0,0,0]);new=d.fault()
        assert new[3]>old[3] and new[1]!=old[1] and d.control(3,old)!=1
        d.map(A,d.maps[A],R);d.resume(new);d.done();assert d.va_get(C,4)==floats([3.0])
        print('REPLAY reset-slot-reuse PASS',flush=True)
    finally:d.close()

def deadlines_and_stop():
    d=Compute()
    try:
        d.map(A,0,R);d.launch(package(13),[A,B,C,1,0,0,0,0]);f=d.fault()
        for index in range(8):
            d.cmd('clock_step 700000000')
            if d.rd(0x528):break
            # 每次不足1秒，但原任务总期限5秒必须保持不变。
            d.resume(f,index);f=d.fault(index+1)
        assert d.rd(0x528)&256 and d.rd64(0x520)==0
        assert d.control(3,f)!=1
        print('REPLAY absolute-task-deadline PASS',flush=True)
    finally:d.close()
    d=Compute()
    try:
        # 先填控制身份，避免为测试准备邮箱时让任务自然跑到下一缺页。
        d.wr(0x744,1);d.wr64(0x748,d.epoch);d.wr64(0x750,1);d.wr64(0x758,0)
        d.va_put(A,floats([1.0]*4096));d.va_put(B,floats([2.0]*4096))
        d.launch(package(2),[A,B,C,4096,4096,1,0,0])
        d.wr(0x740,1);assert d.rd(0x770)==1
        assert d.rd(0x780)&2 and d.rd(0x70c)==0
        before=d.va_get(C,4096);d.cmd('clock_step 10000000');assert d.va_get(C,4096)==before
        f=(d.epoch,d.reset_epoch,1,d.rd64(0x774));assert d.control(4,f)==1
        d.cmd('clock_step 10000000');assert d.va_get(C,4096)==before
        print('REPLAY active-quiesce-abort-no-further-write PASS',flush=True)
    finally:d.close()

def identity():
    d=Compute()
    try:
        d.va_put(A,floats([2.0]));d.va_put(B,floats([3.0]))
        d.launch(package(13),[A,B,C,1,0,0,0,0]);d.done();assert d.va_get(C,4)==floats([5.0])
        # 同一个CODE GPUVA改成GEMM，必须重新识别，不得缓存地址->ID。
        d.launch(package(2),[A,B,C,1,1,1,0,0]);d.done();assert d.va_get(C,4)==floats([6.0])
        assert d.rd64(0x8e0)==2
    finally:d.close()
    for kind in ('unknown','body','shape','high','alias','reserved','cycles','no-x'):
        d=Compute()
        try:
            blob=bytearray(package(2));slots=[A,B,C,1,1,1,0,0]
            if kind=='unknown':struct.pack_into('<I',blob,20,99)
            if kind=='body':blob[-4]^=1
            if kind=='shape':slots[3]=0xffffffffffffffff
            if kind=='high':slots[0]=0x100000000
            if kind=='alias':slots[2]=A
            if kind=='reserved':slots[7]=1
            if kind=='cycles':slots[5]=32
            if kind=='no-x':d.map(CODE,d.maps[CODE],R)
            d.launch(blob,slots,cycles=1 if kind=='cycles' else 1000000)
            if kind=='no-x':
                f=d.fault();assert (d.rd(0x61c)>>8)&255==3
            else:
                d.poll(lambda:d.rd(0x528)!=0)
                assert d.rd(0x528)&(256 if kind=='cycles' else 64)
            print('VALIDATION',kind,'PASS',flush=True)
        finally:d.close()
    print('IDENTITY same-va PASS',flush=True)

def fp():
    # 每条期望均为独立IEEE754位常量：NX=1 UF=2 OF=4 DZ=8 NV=16。
    # 各case单独kernel初始化FCSR，避免前一case的sticky污染下一个期望。
    cases=[('sub',4,0x3f800000,0x3f000000,0,0x3f000000,0),
      ('sub-negzero',4,0x80000000,0,0,0x80000000,0),
      ('sub-tie-rne',4,0x3f800000,0xb3800000,0,0x3f800000,1),
      ('sub-tie-rmm',4,0x3f800000,0xb3800000,4,0x3f800001,1),
      ('div-third',12,0x3f800000,0x40400000,0,0x3eaaaaab,1),
      ('div-rtz',12,0x3f800000,0x40400000,1,0x3eaaaaaa,1),
      ('div-rup',12,0x3f800000,0x40400000,3,0x3eaaaaab,1),
      ('div-rdn',12,0xbf800000,0x40400000,2,0xbeaaaaab,1),
      ('div-subnormal-exact',12,2,0x40000000,0,1,0),
      ('div-underflow',12,1,0x40000000,0,0,3),
      ('div-overflow',12,0x7f7fffff,0x3f000000,0,0x7f800000,5),
      ('div-zero',12,0x3f800000,0,0,0x7f800000,8),
      ('div-invalid',12,0,0,0,0x7fc00000,16),
      ('div-inf',12,0x7f800000,0x7f800000,0,0x7fc00000,16),
      ('div-qnan',12,0x7fc00000,0x3f800000,0,0x7fc00000,0),
      ('div-snan',12,0x7f800001,0x3f800000,0,0x7fc00000,16),
      ('sqrt-four',44,0x40800000,0,0,0x40000000,0),
      ('sqrt-two',44,0x40000000,0,0,0x3fb504f3,1),
      ('sqrt-negzero',44,0x80000000,0,0,0x80000000,0),
      ('sqrt-negative',44,0xbf800000,0,0,0x7fc00000,16)]
    d=Compute('builtin')
    try:
      for name,f7,x,y,rm,expect,flags in cases:
        # t0=A，t1=C；flw f0/f1，运算到f2，fsw和csrr fflags写出。
        code=[(A&0xfffff000)|(5<<7)|0x37,(C&0xfffff000)|(6<<7)|0x37,
              (5<<15)|(2<<12)|0x07,(4<<20)|(5<<15)|(2<<12)|(1<<7)|0x07,
              (f7<<25)|((0 if f7==44 else 1)<<20)|(rm<<12)|(2<<7)|0x53,
              (2<<20)|(6<<15)|(2<<12)|0x27,0x001025f3,
              (11<<20)|(6<<15)|(2<<12)|(4<<7)|0x23,0x00100073]
        d.va_put(A,words([x,y]));d.launch(words(code),[0]*8);d.done()
        actual=struct.unpack('<2I',d.va_get(C,8));assert actual==(expect,flags),(name,tuple(hex(x) for x in actual),hex(expect),flags)
        print('SOFTFLOAT',name,'PASS',flush=True)
    finally:d.close()

def integers_and_fallback():
    # 手工编码输入，固定十六进制期望；验证新增整数位操作而非仅“能反汇编”。
    tests=[(0x33,0,0x20,0xfffffffe,3,0xfffffffb),
        (0x33,1,0,0x80000001,1,2),(0x33,5,0,0x80000000,1,0x40000000),
        (0x33,5,0x20,0x80000000,1,0xc0000000),
        (0x33,2,0,0xffffffff,1,1),(0x33,3,0,0xffffffff,1,0),
        (0x33,4,0,0xa5a5a5a5,0xff00ff00,0x5aa55aa5),
        (0x33,6,0,0xa5000000,0x00005a00,0xa5005a00),
        (0x33,7,0,0xa5a5a5a5,0xff00ff00,0xa500a500),
        (0x13,2,0,0xffffffff,1,1),(0x13,3,0,0xffffffff,-1,0),
        (0x13,4,0,0xaaaaaaaa,-1,0x55555555),
        (0x13,6,0,0xaaaa0000,0x555,0xaaaa0555),
        (0x13,7,0,0xaaaaaaaa,0x555,0),
        (0x13,5,0x20,0x80000000,1,0xc0000000)]
    d=Compute('fast')
    try:
        # 普通程序只要求X，不额外强加R；正式包才要求R/X快照权限。
        d.map(CODE,d.maps[CODE],X)
        for op,f3,f7,lhs,rhs,expected in tests:
            d.va_put(A,words([lhs,rhs&0xffffffff]))
            inst=((f7<<25)|(7<<20)|(5<<15)|(f3<<12)|(8<<7)|op) if op==0x33 else ((((rhs&4095)|(f7<<5))<<20)|(5<<15)|(f3<<12)|(8<<7)|op)
            code=[(A&0xfffff000)|(6<<7)|0x37,(6<<15)|(2<<12)|(5<<7)|0x03,
                  (4<<20)|(6<<15)|(2<<12)|(7<<7)|0x03,inst,
                  (C&0xfffff000)|(6<<7)|0x37,(8<<20)|(6<<15)|(2<<12)|0x23,0x00100073]
            d.launch(words(code),[0]*8);d.done();assert d.va_get(C,4)==words([expected]),(op,f3,f7)
        assert d.rd64(0x8e8)==len(tests) and d.rd64(0x8e0)==0
        print('INTEGER minimal-bitops PASS cases='+str(len(tests))+' x-only-fallback=checked',flush=True)
    finally:d.close()

def fast_special_values():
    # 特殊值不用误差公式比较NaN：逐位固定期望，同一数据经过两个实际后端。
    lhs=[0x7fc12345,0x7f800001,0x7f800000,0xff800000,0x80000000,1]
    rhs=[0x3f800000,0x3f800000,0x3f800000,0x7f800000,0x80000000,1]
    expected=[0x7fc00000,0x7fc00000,0x7f800000,0x7fc00000,0x80000000,2]
    for backend in ('builtin','fast'):
        d=Compute(backend)
        try:
            d.va_put(A,words(lhs));d.va_put(B,words(rhs))
            d.launch(package(13),[A,B,C,len(lhs),0,0,0,0]);d.done()
            assert d.va_get(C,len(lhs)*4)==words(expected)
        finally:d.close()
    print('THREE_WAY special-values exact-bits PASS',flush=True)

def maths():
    d=Compute('fast')
    try:
        values=[-80.0,-20.0,-10.0,-3.0,-1.0,-0.0,0.0,0.1,0.5,1.0,3.0,10.0,20.0,80.0]
        d.va_put(A,floats(values));d.va_put(STACK,bytes([0xa5])*4096)
        d.launch((OPS/'build/rv32/math.bin').read_bytes(),[A,C,STACK,len(values),0,0,0,0]);d.done()
        out=struct.unpack('<'+'f'*(2*len(values)+1),d.va_get(C,(2*len(values)+1)*4))
        for i,x in enumerate(values):
            for actual,expect in ((out[2*i],math.exp(x)),(out[2*i+1],x/(1+math.exp(-x)))):
                assert abs(actual-expect)<=5e-5+5e-4*abs(expect),(x,actual,expect)
        assert abs(out[-1]-sum(values))<1e-5
        assert d.va_get(STACK,4096)==bytes([0xa5])*4096, '受控无栈leaf意外写栈'
        assert d.rd64(0x8e8)==1 and d.rd64(0x8e0)==0
        d.va_put(A,words([0x7f800000,0xff800000,0x7fc00000]))
        d.launch((OPS/'build/rv32/math.bin').read_bytes(),[A,C,STACK,3,0,0,0,0]);d.done()
        assert d.va_get(C,28)==words([0x7f800000,0x7f800000,0,0x80000000,0x7fc00000,0x7fc00000,0x7fc00000])
        assert d.rd64(0x8e8)==2
        print('MATH exp/silu/sum independent-double PASS fallback=2 stack=0',flush=True)
    finally:d.close()

if __name__=='__main__':
    fp();integers_and_fallback();fast_special_values();maths();basic();replay();revoke_and_reuse();metadata_snapshot();deadlines_and_stop();identity()
    print('5A23_DEVICE=PASS')
