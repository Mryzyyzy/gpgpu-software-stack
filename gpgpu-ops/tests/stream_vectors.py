#!/usr/bin/env python3
"""5A-5/6独立CPU reference：公式解码、Python round-to-even与double求和。
不读取C查表或调用host量化库；实现误差与原FP32量化损失分开报告。
"""
import math,random,struct
from operator_vectors import f32,bits
NAMES={14:'qmat',15:'online',16:'gate',17:'silu',18:'multiply'}
def decode(fmt,code):
    if fmt==1:return struct.unpack('<f',struct.pack('<I',code))[0]
    if fmt==2:return struct.unpack('<f',struct.pack('<I',code<<16))[0]
    if fmt==6:
        if code==8:raise ValueError('reserved INT4 -8')
        return float(code-16 if code&8 else code)
    sign=-1 if code&(8 if fmt==5 else 128) else 1
    mag=code&(7 if fmt==5 else 127)
    e,m,bias={3:(4,3,7),4:(5,2,15),5:(2,1,1)}[fmt]
    exp,mant=mag>>m,mag&((1<<m)-1)
    if fmt==3 and mag==127:return math.nan
    if fmt==4 and exp==31:return math.nan if mant else sign*math.inf
    return sign*math.ldexp(mant/(1<<m) if exp==0 else 1+mant/(1<<m),(1-bias) if exp==0 else exp-bias)
def encode(fmt,x):
    if fmt==2:
        b=bits(x)
        return 0x7fc0 if math.isnan(x) else ((b+0x7fff+((b>>16)&1))>>16)&65535
    if fmt==6:return max(-7,min(7,round(x)))&15
    if math.isnan(x):
        if fmt==5:raise ValueError('FP4 NaN')
        return 127 if fmt==3 else 126
    sign=(8 if fmt==5 else 128) if math.copysign(1,x)<0 else 0
    maximum={3:126,4:123,5:7}[fmt]
    # 参考故意枚举，生产C二分，两者不共享候选选择逻辑。
    if abs(x)>=decode(fmt,maximum):return maximum|sign
    code=min(range(maximum+1),key=lambda c:(abs(abs(x)-decode(fmt,c)),c&1,c)) if math.isfinite(x) else maximum
    return code|sign
def quantize(fmt,src,n,k):
    if fmt==1:return struct.pack('<'+'f'*len(src),*src),[]
    groups=(k+31)//32;row=(k+1)//2 if fmt>=5 else k*(2 if fmt==2 else 1)
    data=bytearray(row*n);scales=[]
    for r in range(n):
        ss=[]
        if fmt>=3:
            for g in range(groups):
                maximum=max(abs(x) for x in src[r*k+g*32:r*k+min(k,(g+1)*32)])
                ss.append(max(f32(maximum/{3:448,4:57344,5:6,6:7}[fmt]),2**-126) if maximum else 1.0)
            scales+=ss
        for z in range(k):
            x=f32(src[r*k+z]/ss[z//32]) if fmt>=3 else src[r*k+z]
            code=encode(fmt,x)
            if fmt==2:
                if code&0x7fff>=0x7f80:code=(code&0x8000)|0x7f7f
                struct.pack_into('<H',data,r*row+z*2,code)
            elif fmt>=5:data[r*row+z//2]|=code<<((z&1)*4)
            else:data[r*row+z]=code
    return bytes(data),scales
def decode_rows(fmt,data,scales,n,k):
    row=(k+1)//2 if fmt>=5 else k*(4 if fmt==1 else 2 if fmt==2 else 1);out=[];groups=(k+31)//32
    for r in range(n):
      for z in range(k):
        code=struct.unpack_from('<I' if fmt==1 else '<H',data,r*row+z*(4 if fmt==1 else 2))[0] if fmt<=2 else ((data[r*row+z//2]>>((z&1)*4))&15 if fmt>=5 else data[r*row+z])
        out.append(f32(decode(fmt,code)*(scales[r*groups+z//32] if fmt>=3 else 1)))
    return out
def cases():
    rng=random.Random(0x5a560001);out=[]
    for fmt in range(1,7):
      for m,k in ((1,7),(3,35)):
        n=5;a=[f32(rng.uniform(-1,1)) for _ in range(m*k)];w=[f32(rng.uniform(-1,1)) for _ in range(n*k)]
        # 第一组全0，验证scale=1及尾组，而不是仅随机数据。
        w[:min(32,k)]=[0.0]*min(32,k)
        data,scales=quantize(fmt,w,n,k);decoded=decode_rows(fmt,data,scales,n,k)
        for flags in (0,7):
            initial=[f32(0.125*(i+1)) for i in range(m*n)]
            ref=[math.fsum(a[r*k+z]*decoded[c*k+z] for z in range(k))+(initial[r*n+c] if flags&1 else 0) for r in range(m) for c in range(n)]
            original=[math.fsum(a[r*k+z]*w[c*k+z] for z in range(k))+(initial[r*n+c] if flags&1 else 0) for r in range(m) for c in range(n)]
            out.append(dict(id=14,name=f'qmat-f{fmt}-m{m}-k{k}-flags{flags}',slots=[0,0,0,0,(n<<32)|m,(fmt<<32)|k,flags,0],
                inputs={0:struct.pack('<'+'f'*len(a),*a),1:data,**({2:struct.pack('<'+'f'*len(scales),*scales)} if scales else {}),3:struct.pack('<'+'f'*len(initial),*initial)},expected={3:ref},quality=math.sqrt(math.fsum((x-y)**2 for x,y in zip(ref,original))/len(ref))))
    tq,tk,hq,hkv,d,pos=2,33,4,2,7,3
    q=[f32(rng.uniform(-1,1)) for _ in range(tq*hq*d)];key=[f32(rng.uniform(-1,1)) for _ in range(tk*hkv*d)];v=[f32(rng.uniform(-1,1)) for _ in range(tk*hkv*d)];scale=f32(1/math.sqrt(d))
    for flags in (0,1,2):
        ref=[]
        for r in range(tq):
          for h in range(hq):
            scores=[math.fsum(q[(r*hq+h)*d+z]*key[(i*hkv+h//(hq//hkv))*d+z] for z in range(d))*scale for i in range(tk)]
            valid=[i for i in range(tk) if not(flags&2) and (not(flags&1) or i<=pos+r)]
            max_s=max((scores[i] for i in valid),default=0);probs=[math.exp(scores[i]-max_s) if i in valid else 0 for i in range(tk)];den=math.fsum(probs)
            ref += [math.fsum(probs[i]*v[(i*hkv+h//(hq//hkv))*d+z] for i in range(tk))/den if den else 0 for z in range(d)]
        out.append(dict(id=15,name='online-flags'+str(flags),slots=[0,0,0,0,(tk<<32)|tq,(d<<32)|(hkv<<16)|hq,(pos<<34)|(flags<<32)|bits(scale),0],inputs={0:struct.pack('<'+'f'*len(q),*q),1:struct.pack('<'+'f'*len(key),*key),2:struct.pack('<'+'f'*len(v),*v)},expected={3:ref},quality=0))
    x=[f32(rng.uniform(-10,10)) for _ in range(33)];u=[f32(rng.uniform(-1,1)) for _ in x]
    for id in (16,17,18):
        ref=[a/(1+math.exp(-a))*b if id==16 else a/(1+math.exp(-a)) if id==17 else a*b for a,b in zip(x,u)]
        out.append(dict(id=id,name='pointwise-'+str(id),slots=[0,0,0,len(x),0,0,0,0],inputs={0:struct.pack('<33f',*x),**({1:struct.pack('<33f',*u)} if id!=17 else {})},expected={2:ref},quality=0))
    return out
