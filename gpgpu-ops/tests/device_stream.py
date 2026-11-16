#!/usr/bin/env python3
"""真实QTest：量化矩阵/在线attention/融合，与独立double及RV32三路对照。"""
import pathlib,struct,math,json
import device_compute as base
from stream_vectors import cases,NAMES
def package(id):
    body=(base.OPS/'build/stream'/(NAMES[id]+'.bin')).read_bytes()
    return struct.pack('<IIHHIIIII',0x0400006f,0x4b504747,1,0,64,64+len(body),id,0x100+id,0)+bytes(32)+body
def prepare(d,case,backing):
    p=case['slots'].copy();regions={}
    for slot in sorted(set(case['inputs'])|set(case['expected'])):
        size=max(len(case['inputs'].get(slot,b'')),len(case['expected'].get(slot,[]))*4);va=0x500000+slot*0x40000+64
        for off in range(0,(size+64+4095)//4096*4096,4096):
            page=(va&~4095)+off;physical=0x400000+slot*0x80000+off*2
            if backing=='vram':physical=0x100000+slot*0x80000+off*2;d.maps[page]=0x800000000+physical;d.map(page,physical,base.R|base.W|base.V)
            else:d.maps[page]=physical;d.map(page,physical,base.R|base.W)
        p[slot]=va;regions[slot]=(va,size);d.va_put(va,case['inputs'].get(slot,bytes(size)))
    p[7]=base.STACK+4096;d.va_put(base.STACK,bytes([0xa5])*4096);return p,regions
def numeric():
    for case in cases():
      for backing in ('system','vram'):
        results=[]
        for backend in ('builtin','fast'):
            d=base.Compute(backend)
            try:
                p,r=prepare(d,case,backing);d.launch(package(case['id']),p);d.done();raws=[];error=0
                for slot,ref in case['expected'].items():
                    raw=d.va_get(p[slot],len(ref)*4);actual=struct.unpack('<'+'f'*len(ref),raw);raws.append(raw)
                    atol,rtol=(1e-5,1e-4) if case['id']==14 else (5e-5,5e-4)
                    for x,y in zip(actual,ref):assert math.isfinite(x) and abs(x-y)<=atol+rtol*abs(y),(case['name'],backend,x,y);error=max(error,abs(x-y))
                assert d.va_get(base.STACK,2048)==bytes([0xa5])*2048
                results.append(raws)
                print('5A56_NUMERIC',case['name'],backend,backing,'PASS',json.dumps({'implementation_max_abs':error,'quantization_rmse':case['quality'],'bytes':d.rd64(0x8f8),'steps':d.rd64(0x8f0),'scratch':d.rd64(0x908)}),flush=True)
            finally:d.close()
        assert results[0]==results[1],case['name']

def negatives_and_replay():
    # 每个错误独立设备，不能让一次engine halt掩盖下一个错误。
    sample=next(c for c in cases() if c['id']==14 and (c['slots'][5]>>32)==6)
    import copy
    for backend in ('builtin','fast'):
      for name in ('scale-zero','scale-negative','scale-inf','scale-nan','int4-reserved','padding','weight-nan'):
        case=copy.deepcopy(sample);data=bytearray(case['inputs'][1])
        if name.startswith('scale-'):
            x={'scale-zero':0,'scale-negative':-1,'scale-inf':math.inf,'scale-nan':math.nan}[name]
            case['inputs'][2]=struct.pack('<f',x)+case['inputs'][2][4:]
        elif name=='int4-reserved':data[0]=(data[0]&240)|8;case['inputs'][1]=bytes(data)
        elif name=='padding':data[3]|=0xf0;case['inputs'][1]=bytes(data)
        else:
            case['slots'][5]=(2<<32)|7;case['inputs'].pop(2);case['inputs'][1]=struct.pack('<H',0x7fc0)*35
        d=base.Compute(backend)
        try:
            p,r=prepare(d,case,'system');d.launch(package(14),p)
            d.poll(lambda:d.rd(0x528)!=0);assert d.rd(0x528)==0x40
            print('5A56_REJECT',backend,name,'PASS',flush=True)
        finally:d.close()
      # C+=第一元素已经提交，在第二元素写缺页后修改第一元素。
      # 重新执行整个kernel或再次读取旧C都会破坏这个前缀标记。
      case=dict(id=14,slots=[0,0,0,0,(2<<32)|1,(1<<32)|3,1,0],
        inputs={0:base.floats([1]*3),1:base.floats([2]*6),3:base.floats([10,20])},expected={3:[16,26]})
      d=base.Compute(backend)
      try:
        p,r=prepare(d,case,'system');page=p[3]&~4095;p[3]=page+4092
        d.maps[page+4096]=0x780000;d.map(page+4096,0x780000,base.R|base.W)
        d.va_put(p[3],base.floats([10,20]));d.map(page+4096,0,base.R)
        d.launch(package(14),p);fault=d.fault();assert d.va_get(p[3],4)==base.floats([16])
        d.va_put(p[3],base.floats([123]));d.map(page+4096,0x780000,base.R|base.W)
        d.resume(fault);d.done();assert d.va_get(p[3],8)==base.floats([123,26])
        print('5A56_REPLAY',backend,'qmat-C-accumulate-prefix PASS',flush=True)
      finally:d.close()
      # V一行已经消费一个分量后缺页。修改已消费V0，恢复必须保存
      # max/denominator和逐维acc游标，不能重复更新分母或重读前缀。
      case=dict(id=15,slots=[0,0,0,0,(2<<32)|1,(7<<32)|(1<<16)|1,0x3f800000,0],
        inputs={0:base.floats([1]*7),1:base.floats([0]*14),2:base.floats(list(range(1,15)))},expected={3:[4.5+i for i in range(7)]})
      d=base.Compute(backend)
      try:
        p,r=prepare(d,case,'system');page=p[2]&~4095;p[2]=page+4092
        d.maps[page+4096]=0x780000;d.map(page+4096,0x780000,base.R|base.W)
        d.va_put(p[2],case['inputs'][2]);d.map(page+4096,0,base.R)
        d.launch(package(15),p);fault=d.fault();d.va_put(p[2],base.floats([999]))
        d.map(page+4096,0x780000,base.R|base.W);d.resume(fault);d.done()
        assert d.va_get(p[3],28)==base.floats(case['expected'][3])
        print('5A56_REPLAY',backend,'online-V-partial-update PASS',flush=True)
      finally:d.close()

def lifetime():
    # 新状态对象也要走原执行预算、fault修复期限、abort/reset生命周期。
    # 检查取消后无进一步写入，而非仅检查API返回一个成功值。
    for backend in ('builtin','fast'):
      for id in (14,15):
       for kind in ('cycles','repair-timeout','abort','reset'):
        case=next(c for c in cases() if c['id']==id);d=base.Compute(backend)
        try:
            p,r=prepare(d,case,'system');before=d.va_get(p[3],r[3][1])
            if kind=='cycles':
                d.launch(package(id),p,cycles=1);d.poll(lambda:d.rd(0x528)!=0)
                assert d.rd(0x528)&256
            else:
                d.map(p[0]&~4095,0,base.R);d.launch(package(id),p);f=d.fault()
                if kind=='repair-timeout':d.cmd('clock_step 1100000000');assert d.rd(0x528)&256
                elif kind=='abort':assert d.control(4,f)==1
                else:d.wr(0x640,1)
                assert d.control(3,f)!=1
            d.cmd('clock_step 10000000');assert d.va_get(p[3],r[3][1])==before
            assert d.rd64(0x908)<=262144
            print('5A56_LIFETIME',backend,id,kind,'PASS',flush=True)
        finally:d.close()

if __name__=='__main__':
    numeric();negatives_and_replay();lifetime();print('5A56_DEVICE=PASS')
