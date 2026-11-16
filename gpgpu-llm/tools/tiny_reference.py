#!/usr/bin/env python3
"""独立double CPU tiny reference与受控资产生成器。
不调用设备、native算子库或共享数学helper；权重先冻结为FP32，随后用
math.fsum/exp/sqrt和完整前缀重计算。decode预期故意不复用GPU KV逻辑。
"""
import hashlib,json,math,pathlib,struct,zlib
ROOT=pathlib.Path(__file__).resolve().parents[1]
OUT=ROOT/'build';OUT.mkdir(exist_ok=True)
SEED=0x5a780001
H,F,V,HQ,HKV,D,CAP=8,12,17,2,1,4,16
EPS=1e-5;THETA=10000.0
PROMPT=[1,4,2];SEQUENCE=[1,4,2,3,6];STEPS=8
GLOBAL=0xffffffff
NAMES=['embedding','input-norm','q','k','v','q-rope','k-rope','score','prob','attention','o','residual1','post-norm','gate','up','activation','down','residual2','final-norm','logits']
def f32(x):return struct.unpack('<f',struct.pack('<f',x))[0]
def bits(x):return struct.unpack('<I',struct.pack('<f',x))[0]
def packed(xs):return struct.pack('<'+'f'*len(xs),*xs)
def make_weights(layers,variant=False):
    state=SEED
    def random(count,scale,center=0):
        nonlocal state
        a=[]
        for _ in range(count):
            state=(1664525*state+1013904223)&0xffffffff
            a.append(f32(center+scale*(((state>>8)&65535)-32768)/32768))
        return a
    cosine=[f32(math.cos(p/(THETA**(2*z/D)))) for p in range(CAP) for z in range(D//2)]
    sine=[f32(math.sin(p/(THETA**(2*z/D)))) for p in range(CAP) for z in range(D//2)]
    weights=[random(V*H,.75),random(H,.1,1),cosine,sine]
    for _ in range(layers):
        weights += [random(H,.1,1),random(H*H,.5),random(H,.05),
                    random(HKV*D*H,.5),random(HKV*D,.05),random(HKV*D*H,.5),random(HKV*D,.05),
                    random(H*H,.5),random(H,.1,1),random(F*H,.4),random(F*H,.4),random(H*F,.4)]
    if variant:
        # 改一项真实Q权重，观测最早Q偏差和最终logits变化；不是改golden输出。
        weights[5][0]=f32(weights[5][0]+.75)
    return weights

def forward(tokens,weights,layers):
    t=len(tokens);trace=[]
    def emit(layer,stage,x,width):trace.append(dict(layer=layer,stage=stage,values=list(x),width=width))
    def norm(x,w):
        y=[]
        for row in range(t):
            vals=x[row*H:(row+1)*H];inv=1/math.sqrt(math.fsum(v*v for v in vals)/H+f32(EPS))
            y += [v*inv*w[i] for i,v in enumerate(vals)]
        return y
    def linear(x,w,n,k):
        return [math.fsum(x[r*k+z]*w[col*k+z] for z in range(k)) for r in range(t) for col in range(n)]
    def bias(x,b):return [v+b[i%len(b)] for i,v in enumerate(x)]
    def rope(x,heads):
        y=[0.0]*len(x)
        for r in range(t):
          for head in range(heads):
            for z in range(D//2):
                i=(r*heads+head)*D+z;a=x[i];b=x[i+D//2];c=weights[2][r*(D//2)+z];s=weights[3][r*(D//2)+z]
                y[i]=a*c-b*s;y[i+D//2]=a*s+b*c
        return y
    x=[v for token in tokens for v in weights[0][token*H:(token+1)*H]];emit(GLOBAL,0,x,H)
    for layer in range(layers):
        w=weights[4+12*layer:4+12*(layer+1)]
        n=norm(x,w[0]);emit(layer,1,n,H)
        q=bias(linear(n,w[1],H,H),w[2]);k=bias(linear(n,w[3],HKV*D,H),w[4]);v=bias(linear(n,w[5],HKV*D,H),w[6])
        emit(layer,2,q,H);emit(layer,3,k,HKV*D);emit(layer,4,v,HKV*D)
        q=rope(q,HQ);k=rope(k,HKV);emit(layer,5,q,H);emit(layer,6,k,HKV*D)
        scores=[];probs=[];att=[0.0]*(t*H)
        scale=f32(1/math.sqrt(D))
        for head in range(HQ):
          kv=head//(HQ//HKV)
          for row in range(t):
            s=[math.fsum(q[(row*HQ+head)*D+z]*k[(key*HKV+kv)*D+z] for z in range(D))*scale if key<=row else -math.inf for key in range(t)]
            max_s=max(s);p=[math.exp(v-max_s) for v in s];den=math.fsum(p);p=[v/den for v in p]
            scores+=s;probs+=p
            for z in range(D):att[(row*HQ+head)*D+z]=math.fsum(p[key]*v[(key*HKV+kv)*D+z] for key in range(t))
        emit(layer,7,scores,0);emit(layer,8,probs,0);emit(layer,9,att,H)
        o=linear(att,w[7],H,H);emit(layer,10,o,H)
        x=[a+b for a,b in zip(x,o)];emit(layer,11,x,H)
        n=norm(x,w[8]);emit(layer,12,n,H)
        g=linear(n,w[9],F,H);u=linear(n,w[10],F,H);emit(layer,13,g,F);emit(layer,14,u,F)
        act=[a/(1+math.exp(-a))*b for a,b in zip(g,u)];emit(layer,15,act,F)
        down=linear(act,w[11],H,F);emit(layer,16,down,H)
        x=[a+b for a,b in zip(x,down)];emit(layer,17,x,H)
    n=norm(x,weights[1]);emit(GLOBAL,18,n,H)
    logits=linear(n,weights[0],V,H);emit(GLOBAL,19,logits,V)
    return trace,logits

def last_trace(trace,t):
    result=[]
    for item in trace:
        out=dict(item);values=item['values'];width=item['width']
        if width:out['values']=values[(t-1)*width:t*width]
        else:out['values']=[v for head in range(HQ) for v in values[(head*t+t-1)*t:(head*t+t)*t]]
        result.append(out)
    return result

def write_asset(path,weights,layers):
    words=[layers,H,F,V,HQ,HKV,D,CAP,bits(EPS),bits(THETA),0,0]
    body=struct.pack('<12II',*words,len(weights))
    for w in weights:body+=struct.pack('<I',len(w))+packed(w)
    data=b'GPGTNY1\0'+struct.pack('<IIII',1,len(body)+24,zlib.crc32(body),0)+body
    path.write_bytes(data)
    return hashlib.sha256(data).hexdigest()

def main():
    manifest={'format':'gpgpu-tiny-v1','seed':SEED,'config':dict(hidden=H,intermediate=F,vocab=V,heads=HQ,kv_heads=HKV,head_dim=D,capacity=CAP,epsilon=f32(EPS),theta=THETA),
              'prompt':PROMPT,'kv_sequence':SEQUENCE,'generation_steps':STEPS,'assets':{},'cases':{}}
    for layers in (1,2,4):
        w=make_weights(layers);cases=[]
        for name,tokens in [('prefill',PROMPT),('input-change',[1,4,3]),('sequence',SEQUENCE)]:
            trace,logits=forward(tokens,w,layers);cases.append(dict(name=name,tokens=tokens,trace=trace))
        for position in range(len(SEQUENCE)):
            prefix=SEQUENCE[:position+1];trace,_=forward(prefix,w,layers)
            cases.append(dict(name=f'decode-{position}',tokens=[prefix[-1]],trace=last_trace(trace,len(prefix))))
        changed=make_weights(layers,True);trace,changed_logits=forward(PROMPT,changed,layers)
        cases.append(dict(name='weight-change',tokens=PROMPT,trace=trace))
        _,baseline=forward(PROMPT,w,layers)
        assert max(abs(a-b) for a,b in zip(changed_logits,baseline))>1e-4
        state=PROMPT.copy();greedy=[];golden_logits=[]
        for _ in range(STEPS):
            _,logits=forward(state,w,layers);last=logits[-V:];token=max(range(V),key=lambda i:last[i])
            greedy.append(token);golden_logits.append(last);state.append(token)
        manifest['assets'][f'tiny-{layers}.bin']=write_asset(OUT/f'tiny-{layers}.bin',w,layers)
        manifest['assets'][f'tiny-{layers}-changed.bin']=write_asset(OUT/f'tiny-{layers}-changed.bin',changed,layers)
        data=bytearray(b'GPGGLD1\0')+struct.pack('<II',layers,len(cases))
        for case in cases:
            data+=struct.pack('<64sII',case['name'].encode(),len(case['tokens']),len(case['trace']))
            data+=struct.pack('<'+'I'*len(case['tokens']),*case['tokens'])
            for item in case['trace']:
                values=item['values'];data+=struct.pack('<III',item['layer'],item['stage'],len(values))+struct.pack('<'+'d'*len(values),*values)
        data+=struct.pack('<II',len(PROMPT),len(greedy))+struct.pack('<'+'I'*len(PROMPT),*PROMPT)+struct.pack('<'+'I'*len(greedy),*greedy)
        for logits in golden_logits:data+=struct.pack('<'+'d'*V,*logits)
        target=OUT/f'golden-{layers}.bin';target.write_bytes(data)
        manifest['assets'][target.name]=hashlib.sha256(data).hexdigest()
        manifest['cases'][str(layers)]={'names':[c['name'] for c in cases],'greedy':greedy,'trace_tensors':sum(len(c['trace']) for c in cases)}
    (OUT/'tiny-manifest.json').write_text(json.dumps(manifest,indent=2)+'\n')
    print('5A78_REFERENCE=PASS',json.dumps(manifest['cases']))
if __name__=='__main__':main()
