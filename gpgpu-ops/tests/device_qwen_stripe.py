#!/usr/bin/env python3
"""5B-2 FP32条带专项：位级基线、跨页fault前缀、C+=、真实MAC预算。
修改已经消费的W/C再恢复，能抓住错误整kernel重跑；不依靠幂等输出。
不修改官方camp题目或既有5A冻结fixture/日志。
"""
import struct,time
import device_compute as base
from device_stream import prepare,package

def numeric():
    k,n=257,7
    case=dict(id=14,slots=[0,0,0,0,(n<<32)|1,(1<<32)|k,0,0],
              inputs={0:base.floats([(i%13-6)/8 for i in range(k)]),1:base.floats([(i%17-8)/16 for i in range(k*n)]),3:base.floats([3]*n)},expected={3:[0]*n})
    results=[];samples=[]
    for cache in (0,2):
      for repeat in range(3):
        d=base.Compute('fast')
        try:
            p,r=prepare(d,case,'system');p[6]=cache
            begin=time.monotonic();d.launch(package(14),p);d.done();elapsed=time.monotonic()-begin
            result=d.va_get(p[3],n*4);results.append(result)
            samples.append({'cache':cache,'repeat':repeat,'seconds':elapsed,'steps':d.rd64(0x8f0),'macs':d.rd64(0x900)})
            print('5B12_STRIPE_NUMERIC',cache,repeat,result.hex(),samples[-1],flush=True)
        finally:d.close()
    assert len(set(results))==1
    return samples

def replay():
    # W起始位于页尾，4个已消费乘积之后fault。修改已消费W0：若重放
    # 错误从K=0重新算，结果会变成1005；正确保存sum/k只得到12。
    for backing in ('system','vram'):
      d=base.Compute('fast')
      try:
        case=dict(id=14,slots=[0,0,0,0,(2<<32)|1,(1<<32)|6,3,0],inputs={0:base.floats([1]*6),1:base.floats([2]*12),3:base.floats([10,20])},expected={3:[22,32]})
        p,r=prepare(d,case,backing);page=p[1]&~4095;p[1]=page+4080
        physical=0x790000 if backing=='system' else 0x190000
        flags=base.R|base.W|(base.V if backing=='vram' else 0)
        d.maps[page+4096]=physical if backing=='system' else 0x800000000+physical
        d.map(page+4096,physical,flags);d.va_put(p[1],case['inputs'][1]);d.map(page+4096,0,base.R)
        d.launch(package(14),p);fault=d.fault();d.va_put(p[1],base.floats([999]))
        d.map(page+4096,physical,flags);d.resume(fault);d.done()
        assert d.va_get(p[3],8)==base.floats([22,32])
        print('5B12_STRIPE_REPLAY',backing,'consumed-weight-prefix+C-accumulate PASS',flush=True)
      finally:d.close()
    d=base.Compute('fast')
    try:
      k=256;case=dict(id=14,slots=[0,0,0,0,(2<<32)|1,(1<<32)|k,2,0],inputs={0:base.floats([1]*k),1:base.floats([2]*(2*k)),3:base.floats([77]*2)},expected={3:[0]*2})
      p,r=prepare(d,case,'system');d.launch(package(14),p,cycles=k+35)
      d.poll(lambda:d.rd(0x528)!=0);assert d.rd(0x528)&256
      assert d.va_get(p[3],8)==base.floats([77]*2)
      print('5B12_STRIPE_CYCLES real-MAC-budget PASS',flush=True)
    finally:d.close()
if __name__=='__main__':
    import json
    rows=numeric();replay();print('5B12_STRIPE=PASS',json.dumps(rows))
