#!/usr/bin/env python3
"""独立double数学reference/固定种子数据。不导入设备或RV32实现helper。

所有权重按数学output-major索引直接求点积，不复用fast地址生成器。
fixture同时供QTest和真实guest使用，避免guest只跑全1矩阵或常量输出。
"""
import math,random,struct
SEED=0x5a400001
NAMES={4:'rmsnorm',5:'rope',6:'softmax',7:'qk',8:'pv',9:'mlp',10:'embedding',11:'lm-head',12:'argmax'}
def f32(x):return struct.unpack('<f',struct.pack('<f',x))[0]
def bits(x):return struct.unpack('<I',struct.pack('<f',x))[0]
def pack(x,kind='f'):return struct.pack('<'+kind*len(x),*x)
def softmax(row):
    if any(math.isnan(x) for x in row):return [math.nan]*len(row)
    inf=sum(x==math.inf for x in row)
    if inf:return [1/inf if x==math.inf else 0 for x in row]
    m=max(row)
    if m==-math.inf:return [0.0]*len(row)
    exp=[math.exp(x-m) for x in row];denom=math.fsum(exp)
    return [x/denom for x in exp]
def project(x,w,t,outputs,inputs):
    return [math.fsum(x[r*inputs+z]*w[j*inputs+z] for z in range(inputs)) for r in range(t) for j in range(outputs)]
def make_cases(large=False):
    rng=random.Random(SEED)
    def randoms(n):return [f32(rng.uniform(-0.8,0.8)) for _ in range(n)]
    cases=[]
    def add(id,label,scalars,inputs,expected,kinds=None):
        cases.append(dict(id=id,name=NAMES[id]+'-'+label,slots=scalars,
            inputs=inputs,expected=expected,kinds=kinds or {},large=large))
    # RMS采用独立double公式；包含0、极小、很大有限输入，不能让FP32 x*x溢出。
    n=1025 if large else 7;rows=4;eps=f32(1e-6)
    x=[0.0]*n+[f32(1e-30*(i%3-1)) for i in range(n)]+[f32(1e30*(i%5-2)) for i in range(n)]+randoms(n)
    w=randoms(n);expected=[]
    for r in range(rows):
        denom=math.sqrt(math.fsum(a*a for a in x[r*n:(r+1)*n])/n+eps)
        expected.extend(x[r*n+j]/denom*w[j] for j in range(n))
    add(4,'stable-extremes',[0,0,0,rows,n,bits(eps),0,0],{0:x,1:w},{2:expected})
    if not large:
        add(4,'nan-inf-policy',[0,0,0,2,3,bits(eps),0,0],
            {0:[math.nan,1,2,math.inf,3,4],1:[1,1,1]},{2:[math.nan]*6})
    # RoPE既检查共享表的值，又用输入表做独立半区旋转，覆盖非零绝对位置。
    t,h,d,pos=(3,3,34,7) if large else (3,2,6,5);x=randoms(t*h*d);half=d//2
    c=[f32(math.cos(i/(10000**(2*j/d)))) for i in range(pos+t) for j in range(half)]
    s=[f32(math.sin(i/(10000**(2*j/d)))) for i in range(pos+t) for j in range(half)]
    assert max(abs(c[i*half+j]-math.cos(i/(10000**(2*j/d)))) for i in range(pos+t) for j in range(half))<1e-7
    assert max(abs(s[i*half+j]-math.sin(i/(10000**(2*j/d)))) for i in range(pos+t) for j in range(half))<1e-7
    # 另加已知常量角度，避免把生成表与读取同一张错表当成独立验证。
    assert c[0]==1.0 and s[0]==0.0
    assert abs(c[half]-0.5403023058681398)<1e-7 and abs(s[half]-0.8414709848078965)<1e-7
    y=[0.0]*len(x)
    for i in range(t):
      for head in range(h):
       for j in range(half):
        base=(i*h+head)*d+j;co,si=c[(pos+i)*half+j],s[(pos+i)*half+j]
        y[base]=x[base]*co-x[base+half]*si;y[base+half]=x[base+half]*co+x[base]*si
    add(5,'position-tail',[0,0,0,0,t,(d<<32)|h,pos,0],{0:x,1:c,2:s},{3:y})
    if not large:
        for token in range(t):
            add(5,'decode-'+str(token),[0,0,0,0,1,(d<<32)|h,pos+token,0],
                {0:x[token*h*d:(token+1)*h*d],1:c,2:s},{3:y[token*h*d:(token+1)*h*d]})
    n=1025 if large else 33
    x=[-math.inf]*n+[1000.0]*n+[f32((i-n/2)*100) for i in range(n)]
    y=sum((softmax(x[i*n:(i+1)*n]) for i in range(3)),[])
    add(6,'all-mask-equal-extreme',[0,0,3,n,0,0,0,0],{0:x},{1:y})
    if not large:
        x=[math.inf,2,math.inf,-math.inf,math.nan,1,2,3]
        add(6,'nan-inf',[0,0,2,4,0,0,0,0],{0:x},{1:softmax(x[:4])+softmax(x[4:])})
    tq,tk,hq,hkv,d=(3,31,8,2,17) if large else (2,5,4,2,7)
    pos=2;shape=(d<<32)|(hkv<<16)|hq;ts=(tk<<32)|tq;scale=f32(1/math.sqrt(d))
    q=randoms(tq*hq*d);k=randoms(tk*hkv*d);v=randoms(tk*hkv*d);scores=[]
    for head in range(hq):
      for query in range(tq):
       for key in range(tk):
        if key>pos+query:scores.append(-math.inf)
        else:scores.append(math.fsum(q[(query*hq+head)*d+j]*k[(key*hkv+head//(hq//hkv))*d+j] for j in range(d))*scale)
    add(7,'gqa-causal-decode',[0,0,0,ts,shape,(1<<32)|bits(scale),pos,0],{0:q,1:k},{2:scores})
    probabilities=sum((softmax(scores[i*tk:(i+1)*tk]) for i in range(hq*tq)),[])
    probabilities=list(map(f32,probabilities));out=[]
    for query in range(tq):
      for head in range(hq):
       for j in range(d):out.append(math.fsum(probabilities[(head*tq+query)*tk+key]*v[(key*hkv+head//(hq//hkv))*d+j] for key in range(tk)))
    add(8,'gqa-tail',[0,0,0,ts,shape,0,0,0],{0:probabilities,1:v},{2:out})
    t,h,ff=(1,127,257) if large else (2,7,11)
    x=randoms(t*h);wg=randoms(ff*h);wu=randoms(ff*h);wd=randoms(h*ff)
    gate=project(x,wg,t,ff,h);up=project(x,wu,t,ff,h)
    activated=[g/(1+math.exp(-g))*u for g,u in zip(gate,up)]
    y=project(activated,wd,t,h,ff)
    add(9,'full-projections',[0,0,0,0,0,0,(ff<<32)|(h<<16)|t,0],{0:x,1:wg,2:wu,3:wd},{4:gate+up+activated,5:y})
    t,vocab,h=(3,257,127) if large else (3,31,7)
    token=[0,vocab-1,3];weight=randoms(vocab*h);x=randoms(t*h)
    add(10,'gather-last-token',[0,0,0,t,vocab,h,0,0],{0:token,1:weight},{2:sum((weight[i*h:(i+1)*h] for i in token),[])},{0:'I'})
    add(11,'output-major',[0,0,0,t,vocab,h,0,0],{0:x,1:weight},{2:project(x,weight,t,vocab,h)})
    n=1025 if large else 7;rows=3
    x=randoms(n)+[-math.inf]*n+[-1.0]*n
    x[1]=x[n-1]=3.0
    expected=[1,0,0]
    add(12,'stable-tie-tail',[0,0,rows,n,0,0,0,0],{0:x},{1:expected},{1:'I'})
    return cases

def compare(case,slot,actual):
    expected=case['expected'][slot]
    assert len(actual)==len(expected)
    if case['kinds'].get(slot)=='I':assert list(actual)==expected;return 0.0
    # MLP经过长链近似，仍沿用已冻结FP32/norm阈值，不临时放宽门禁。
    atol,rtol=(1e-5,1e-4) if case['id']==11 else (5e-5,5e-4)
    error=0.0
    for index,(x,y) in enumerate(zip(actual,expected)):
        if math.isnan(y):assert math.isnan(x),(case['name'],index,x,y);continue
        if math.isinf(y):assert x==y,(case['name'],index,x,y);continue
        assert math.isfinite(x) and abs(x-y)<=atol+rtol*abs(y),(case['name'],slot,index,x,y,atol+rtol*abs(y))
        error=max(error,abs(x-y))
    if case['id']==6:
        n=case['slots'][3]
        for row in range(case['slots'][2]):
            ref=expected[row*n:(row+1)*n]
            if all(math.isfinite(v) for v in ref):assert abs(sum(actual[row*n:(row+1)*n])-(0 if not any(ref) else 1))<=1e-5
    return error
