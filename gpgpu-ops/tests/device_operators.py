#!/usr/bin/env python3
"""5A-4公开PCI/GPUVM/QTest验收：独立CPU、真实RV32、真实fast。

每个fixture使用非零GPUVA offset；SYSTEM物理页故意不连续，VRAM走正式
PTE空间位。栈是独立RW BO；失败也关闭QEMU，不改历史5A23日志/镜像。
"""
import json,pathlib,struct,sys
sys.path.insert(0,str(pathlib.Path(__file__).resolve().parent))
import device_compute as base
from operator_vectors import make_cases,compare,pack,NAMES
OPS=base.OPS

def package(id):
    body=(OPS/'build/operators'/f'{NAMES[id]}.bin').read_bytes()
    return struct.pack('<IIHHIIIII',0x0400006f,0x4b504747,1,0,64,64+len(body),id,0x100+id,0)+bytes(32)+body

def prepare(d,case,backing='system'):
    slots=case['slots'].copy();regions={}
    for slot in sorted(set(case['inputs'])|set(case['expected'])):
        size=4*max(len(case['inputs'].get(slot,[])),len(case['expected'].get(slot,[])))
        va=0x500000+slot*0x40000+64
        for off in range(0,((size+64+4095)//4096)*4096,4096):
            page=(va&~4095)+off
            physical=0x400000+slot*0x80000+off*2
            if backing=='vram':
                physical=0x100000+slot*0x80000+off*2
                d.maps[page]=0x800000000+physical;d.map(page,physical,base.R|base.W|base.V)
            else:d.maps[page]=physical;d.map(page,physical,base.R|base.W)
        slots[slot]=va;regions[slot]=(va,size)
        d.va_put(va,pack(case['inputs'][slot],case['kinds'].get(slot,'f')) if slot in case['inputs'] else bytes(size))
    slots[7]=base.STACK+4096
    d.va_put(base.STACK,bytes([0xa5])*4096)
    return slots,regions

def run_case(case,backend,backing):
    d=base.Compute(backend)
    try:
        slots,regions=prepare(d,case,backing)
        d.launch(package(case['id']),slots);d.done()
        result={}
        max_error=0
        for slot,expected in case['expected'].items():
            raw=d.va_get(regions[slot][0],len(expected)*4)
            actual=struct.unpack('<'+case['kinds'].get(slot,'f')*len(expected),raw)
            max_error=max(max_error,compare(case,slot,actual));result[slot]=raw
        # 只允许有界函数帧触碰栈顶，底部大哨兵必须保持；fast完全不写guest栈。
        assert d.va_get(base.STACK,3072)==bytes([0xa5])*3072
        if backend=='fast':
            assert d.rd64(0x8e0)==1 and d.rd64(0x8e8)==0
            assert 0<d.rd64(0x908)<262144
        print('5A4_NUMERIC',case['name'],backend,backing,'PASS',json.dumps({'max_abs':max_error,'steps':d.rd64(0x8f0),'data_bytes':d.rd64(0x8f8),'object_bytes':d.rd64(0x908),'numeric_terms':d.rd64(0x900),'max_step_host_ns':d.rd64(0x910)}),flush=True)
        return result
    finally:d.close()

def numeric():
    for case in make_cases():
        for backing in ('system','vram'):
            builtin=run_case(case,'builtin',backing);fast=run_case(case,'fast',backing)
            # 同一个明确数值序列应逐bit一致；NaN均已约定canonical。
            assert builtin==fast,case['name']
    for case in make_cases(large=True):run_case(case,'fast','system')

def negatives():
    templates={case['id']:case for case in make_cases()}
    for backend in ('builtin','fast'):
      for kind in ('epsilon','odd-rope','gqa','shape-overflow','alias','stack-align','reserved','token','argmax-nan'):
        id={'epsilon':4,'odd-rope':5,'gqa':7,'token':10,'argmax-nan':12}.get(kind,6)
        case=templates[id];d=base.Compute(backend)
        try:
            p,r=prepare(d,case)
            if kind=='epsilon':p[5]=0x7f800000
            if kind=='odd-rope':p[5]=(7<<32)|2
            if kind=='gqa':p[4]=(7<<32)|(3<<16)|4
            if kind=='shape-overflow':p[2]=0xffffffffffffffff
            if kind=='alias':p[1]=p[0]
            if kind=='stack-align':p[7]+=4
            if kind=='reserved':p[6]=1
            if kind=='token':d.va_put(p[0],struct.pack('<I',case['slots'][4]))
            if kind=='argmax-nan':d.va_put(p[0],struct.pack('<I',0x7fc00000))
            d.launch(package(id),p);d.poll(lambda:d.rd(0x528)!=0)
            assert d.rd(0x528)&64 and d.rd64(0x520)==0
            print('5A4_NEGATIVE',kind,backend,'PASS',flush=True)
        finally:d.close()

def replay():
    # Softmax输出从页末开始：第一页已写改成123，恢复后不得重新归一化覆盖。
    case=next(x for x in make_cases() if x['id']==6)
    d=base.Compute('fast')
    try:
        p,r=prepare(d,case);out=p[1]&~4095;p[1]=out+4092
        # 改成页末输出后，测试自己的CPU侧写入也要有下一页backing。
        # backing存在而PTE缺失，才是在测设备GPUVM fault而非Python KeyError。
        d.maps[out+4096]=0x780000;d.map(out+4096,0x780000,base.R|base.W)
        d.va_put(p[1],bytes(len(case['expected'][1])*4));d.map(out+4096,0,base.R)
        d.launch(package(6),p);f=d.fault()
        d.va_put(p[1],pack([123.0]));d.map(out+4096,d.maps[out+4096],base.R|base.W)
        d.resume(f);d.done();raw=d.va_get(p[1],len(case['expected'][1])*4)
        assert struct.unpack_from('<f',raw)[0]==123.0
        # 第一行全mask，其余值按独立reference比较，未重写前缀。
        actual=list(struct.unpack('<'+'f'*(len(raw)//4),raw));actual[0]=0
        compare(case,1,actual)
        print('5A4_REPLAY softmax-output-prefix PASS',flush=True)
    finally:d.close()

def additional_replay():
    # 行算子/RoPE输出提交游标共用语义：先写片段不能在下一页fault后重写。
    for id in (4,5):
        case=next(x for x in make_cases() if x['id']==id)
        slot=2 if id==4 else 3;d=base.Compute('fast')
        try:
            p,r=prepare(d,case);out=p[slot]&~4095;p[slot]=out+4092
            d.maps[out+4096]=0x780000;d.map(out+4096,0x780000,base.R|base.W)
            d.va_put(p[slot],bytes(len(case['expected'][slot])*4));d.map(out+4096,0,base.R)
            d.launch(package(id),p);f=d.fault();d.va_put(p[slot],pack([123.0]))
            d.map(out+4096,d.maps[out+4096],base.R|base.W);d.resume(f);d.done()
            raw=d.va_get(p[slot],len(case['expected'][slot])*4);actual=list(struct.unpack('<'+'f'*(len(raw)//4),raw))
            assert actual[0]==123;actual[0]=case['expected'][slot][0];compare(case,slot,actual)
            print('5A4_REPLAY',NAMES[id]+'-output-prefix','PASS',flush=True)
        finally:d.close()
    # argmax归约不重读已消费前缀；改成99后重扫会错误选择index0。
    case={'id':12,'slots':[0,0,1,1025,0,0,0,0],
          'inputs':{0:[0.0]*3+[10.0]+[0.0]*1021},'expected':{1:[3]},'kinds':{1:'I'}}
    d=base.Compute('fast')
    try:
        p,r=prepare(d,case);missing=(p[0]+4095)&~4095;consumed=(4096-(p[0]&4095))//4
        d.map(missing,0,base.R);d.launch(package(12),p);f=d.fault()
        d.va_put(p[0],pack([99.0]*consumed));d.map(missing,d.maps[missing],base.R)
        d.resume(f);d.done();assert d.va_get(p[1],4)==struct.pack('<I',3)
        print('5A4_REPLAY argmax-reduction-prefix PASS',flush=True)
    finally:d.close()
    # token数组第二页才缺失，前面1008个gather输出不得重放。
    tokens=[i%7 for i in range(1025)]
    case={'id':10,'slots':[0,0,0,1025,7,1,0,0],'inputs':{0:tokens,1:[float(i) for i in range(7)]},'expected':{2:list(map(float,tokens))},'kinds':{0:'I'}}
    d=base.Compute('fast')
    try:
        p,r=prepare(d,case);missing=(p[0]+4095)&~4095;d.map(missing,0,base.R)
        d.launch(package(10),p);f=d.fault();d.va_put(p[2],pack([123.0]));d.map(missing,d.maps[missing],base.R)
        d.resume(f);d.done();actual=struct.unpack('<1025f',d.va_get(p[2],4100))
        assert actual[0]==123 and list(actual[1:])==case['expected'][2][1:]
        print('5A4_REPLAY embedding-token-prefix PASS',flush=True)
    finally:d.close()

def unsigned_division():
    # C编译器新增DIVU/REMU需求，独立常量验证除零不会变成宿主异常。
    d=base.Compute('builtin')
    try:
        for f3,lhs,rhs,expected in ((5,0xffffffff,2,0x7fffffff),(7,0xffffffff,2,1),(5,7,0,0xffffffff),(7,7,0,7)):
            d.va_put(base.A,base.words([lhs,rhs]))
            code=[base.A|(6<<7)|0x37,(6<<15)|(2<<12)|(5<<7)|0x03,
                  (4<<20)|(6<<15)|(2<<12)|(7<<7)|0x03,
                  (1<<25)|(7<<20)|(5<<15)|(f3<<12)|(8<<7)|0x33,
                  base.C|(6<<7)|0x37,(8<<20)|(6<<15)|(2<<12)|0x23,0x00100073]
            d.launch(base.words(code),[0]*8);d.done();assert d.va_get(base.C,4)==base.words([expected])
        print('5A4_ISA divu/remu/zero PASS',flush=True)
    finally:d.close()

def lm_head_replay():
    # LM head第二K页缺失，归约一半时修改已读输入和当前已保存lhs。
    # 参考值不是常数输出：1025个1*2 ->2050，重算会读到99导致错误。
    case={'id':11,'slots':[0,0,0,1,1,1025,0,0],
          'inputs':{0:[1.0]*1025,1:[2.0]*1025},'expected':{2:[2050.0]},'kinds':{}}
    d=base.Compute('fast')
    try:
        p,r=prepare(d,case);missing=(p[1]+4095)&~4095
        d.map(missing,0,base.R);d.launch(package(11),p);f=d.fault()
        # 当前K的A已读成功、B未读，必须连这一项A一起改，才能检验lhs快照。
        consumed=d.rd(0x91c)+1
        d.va_put(p[0],pack([99.0]*consumed));d.map(missing,d.maps[missing],base.R)
        d.resume(f);d.done();assert d.va_get(p[2],4)==pack([2050.0])
        print('5A4_REPLAY lm-head-k-prefix PASS',flush=True)
    finally:d.close()

def mlp_replay():
    # 在第一个G中间值已经写入后故障，改写它作为不允许重算前缀的观察标记。
    # 后续activation/down应看到改后的G；独立reference只调整这一条依赖链。
    case=next(x for x in make_cases() if x['id']==9)
    d=base.Compute('fast')
    try:
        p,r=prepare(d,case);out=p[4]&~4095;p[4]=out+4092
        d.maps[out+4096]=0x780000;d.map(out+4096,0x780000,base.R|base.W)
        tf=(case['slots'][6]&65535)*((case['slots'][6]>>32)&65535)
        d.va_put(p[4],bytes(tf*3*4));d.map(out+4096,0,base.R)
        d.launch(package(9),p);f=d.fault();assert d.rd(0x918)==1
        d.va_put(p[4],pack([123.0]));d.map(out+4096,d.maps[out+4096],base.R|base.W)
        d.resume(f);d.done()
        expected=case['expected'][4];old=expected[2*tf];expected[0]=123.0
        expected[2*tf]=123.0*expected[tf]
        h=(case['slots'][6]>>16)&65535;ff=(case['slots'][6]>>32)&65535
        for j in range(h):case['expected'][5][j]+=(expected[2*tf]-old)*case['inputs'][3][j*ff]
        for slot in (4,5):
            n=len(case['expected'][slot]);actual=struct.unpack('<'+'f'*n,d.va_get(p[slot],n*4));compare(case,slot,actual)
        print('5A4_REPLAY mlp-intermediate-prefix PASS',flush=True)
    finally:d.close()

if __name__=='__main__':
    numeric();negatives();replay();additional_replay();unsigned_division();lm_head_replay();mlp_replay();print('5A4_DEVICE=PASS')
