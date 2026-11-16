#!/usr/bin/env python3
"""独立官方CPU参考：先全24层原资产/导出资产对照，再冻结截断逐层golden。
本工具不导入设备运算实现。hooks只观察官方结果；不向GPU送CPU激活答案。
运行前固定torch/transformers源码与数值阈值，失败即停止并保留报告。
"""
import os,pathlib
ROOT=pathlib.Path(__file__).resolve().parents[1]
os.environ['HF_HOME']=str(ROOT/'build/hf-cache')
os.environ['TRANSFORMERS_OFFLINE']='1'
os.environ['HF_HUB_OFFLINE']='1'
import argparse,hashlib,importlib.metadata,inspect,json,struct,sys
import numpy as np
import torch,transformers
from transformers import AutoModelForCausalLM,AutoTokenizer,AutoConfig
from transformers.models.qwen2 import modeling_qwen2 as official
from qwen_assets import verify_source,sha
STAGES={'embed':0,'norm1':1,'q':2,'k':3,'v':4,'qr':5,'kr':6,'score':7,'prob':8,'att':9,'o':10,'r1':11,'norm2':12,'gate':13,'up':14,'act':15,'down':16,'r2':17,'final':18,'logits':19}
GLOBAL=0xffffffff
# 在运行GPU之前冻结，来源是5A契约中real FP32预算；不根据GPU结果调阈值。
TOL={'atol':0.01,'rtol':0.001,'cosine_min':0.999,'top5_overlap_min':4,'source':'5A contract-v1 real_fp32; frozen before GPU'}
def compare(a,b,name,exact=False):
    a=np.asarray(a,dtype=np.float32);b=np.asarray(b,dtype=np.float32)
    if a.shape!=b.shape:raise ValueError('shape '+name)
    equal=(a==b);err=np.zeros(a.shape,dtype=np.float64);np.subtract(a,b,out=err,where=~equal)
    absolute=np.abs(err);limit=0 if exact else TOL['atol']+TOL['rtol']*np.abs(b)
    if not (np.isfinite(a)|np.isneginf(a)).all() or not (equal|(absolute<=limit)).all():raise ValueError('first mismatch '+name+' '+str(np.unravel_index(absolute.argmax(),a.shape)))
    return float(absolute.max(initial=0))
def scalar_export_model(source,assets):
    """只读export映射直接绑到meta参数，避免再复制2GB；不会重用原模型参数。
    safetensors的BF16已精确拓宽FP32，tied head只绑定embedding同一storage。"""
    cfg=AutoConfig.from_pretrained(source,local_files_only=True)
    with torch.device('meta'):model=AutoModelForCausalLM.from_config(cfg,attn_implementation='eager')
    manifest=json.loads((assets/'model.json').read_text());state={};maps=[]
    for entry in manifest['tensors']:
        if entry['name'].startswith('aux.'):continue
        arr=np.memmap(assets/'model.gpq',dtype='<f4',mode='c',offset=entry['offset'],shape=tuple(entry['shape']))
        maps.append(arr);state[entry['name']]=torch.from_numpy(arr)
    state['lm_head.weight']=state['model.embed_tokens.weight']
    model.load_state_dict(state,assign=True,strict=True);model.tie_weights();model.eval();model._asset_maps=maps
    # inv_freq是non-persistent buffer，不在state_dict里；meta构建后必须用
    # 官方构造器在CPU重建，否则权重齐全也可能产生未初始化的RoPE结果。
    model.model.rotary_emb=official.Qwen2RotaryEmbedding(config=cfg,device='cpu')
    for layer in model.model.layers:
        layer.self_attn.rotary_emb=official.Qwen2RotaryEmbedding(config=cfg,device='cpu')
    assert all(b.device.type=='cpu' for b in model.buffers())
    assert model.lm_head.weight.data_ptr()==model.model.embed_tokens.weight.data_ptr()
    return model

def capture(model,tokens,layers=None):
    """观察官方forward各producer，保留token-major布局；位置来自完整prefix。
    score只作诊断：用已旋转官方Q/K和同样causal mask重建，不作为forward输入。"""
    trace={};handles=[];layer_index=[0]
    def put(l,s,value):trace[(l,STAGES[s])]=value.detach().float().cpu().numpy().copy()
    def hook(module,l,s,pre=False):
        if pre:handles.append(module.register_forward_pre_hook(lambda m,x:put(l,s,x[0])))
        else:handles.append(module.register_forward_hook(lambda m,x,y:put(l,s,y[0] if isinstance(y,tuple) else y)))
    hook(model.model.embed_tokens,GLOBAL,'embed');hook(model.model.norm,GLOBAL,'final')
    selected=model.model.layers if layers is None else model.model.layers[:layers]
    for l,layer in enumerate(selected):
        hook(layer.input_layernorm,l,'norm1')
        for field,stage in [('q_proj','q'),('k_proj','k'),('v_proj','v'),('o_proj','o')]:hook(getattr(layer.self_attn,field),l,stage)
        hook(layer.self_attn.o_proj,l,'att',True)
        hook(layer.post_attention_layernorm,l,'r1',True);hook(layer.post_attention_layernorm,l,'norm2')
        for field,stage in [('gate_proj','gate'),('up_proj','up'),('down_proj','down')]:hook(getattr(layer.mlp,field),l,stage)
        hook(layer.mlp.down_proj,l,'act',True);hook(layer,l,'r2')
        handles.append(layer.self_attn.register_forward_hook(lambda m,x,y,l=l:put(l,'prob',y[1])))
    saved=official.apply_rotary_pos_emb
    def observer(q,k,cos,sin,*a,**kw):
        qr,kr=saved(q,k,cos,sin,*a,**kw);l=layer_index[0];layer_index[0]+=1
        put(l,'qr',qr.transpose(1,2));put(l,'kr',kr.transpose(1,2))
        scores=torch.matmul(qr,official.repeat_kv(kr,model.config.num_attention_heads//model.config.num_key_value_heads).transpose(2,3))/(model.config.hidden_size//model.config.num_attention_heads)**0.5
        future=torch.triu(torch.ones(scores.shape[-2:],dtype=torch.bool),diagonal=1)
        scores=scores.masked_fill(future,float('-inf'));put(l,'score',scores)
        return qr,kr
    official.apply_rotary_pos_emb=observer
    old=model.model.layers
    if layers is not None:model.model.layers=torch.nn.ModuleList(old[:layers])
    try:
        with torch.inference_mode():result=model(torch.tensor([tokens]),use_cache=False,output_attentions=True)
        put(GLOBAL,'logits',result.logits[:,-1,:])
    finally:
        model.model.layers=old;official.apply_rotary_pos_emb=saved
        for h in handles:h.remove()
    return trace

def write_case(path,traces,tokens,layers,metadata_hash,tokenizer_hash,incremental):
    # 固定小样本协议：header+token列表+每次Append的有序阶段记录。
    # 一个tensor必须完整比较，缺失/重复/顺序错误都会令guest失败。
    with path.open('wb') as f:
        f.write(b'QWGOLD1\0');f.write(struct.pack('<4I',layers,len(tokens),len(traces),0))
        f.write(bytes.fromhex(metadata_hash));f.write(bytes.fromhex(tokenizer_hash));f.write(struct.pack('<'+'I'*len(tokens),*tokens))
        for pos,t,trace in traces:
            ordered=[(GLOBAL,0)]+[(l,s) for l in range(layers) for s in range(1,18)]+[(GLOBAL,18),(GLOBAL,19)]
            f.write(struct.pack('<3I',pos,t,len(ordered)))
            for l,s in ordered:
                values=trace[(l,s)];f.write(struct.pack('<3I',l,s,values.size));f.write(np.asarray(values,dtype='<f4').tobytes())

def tail_trace(trace,pos,t,layers):
    out={}
    for (l,s),v in trace.items():
        if s in (7,8):v=v[:,:,pos:pos+t,:]
        elif s!=19:v=v[:,pos:pos+t,:]
        out[l,s]=v
    return out

def reference_identity(source,lock):
    """导出往返和FP64校核共享同一只读版本门禁，不共享数学实现。"""
    assert torch.__version__==lock['reference']['torch'] and transformers.__version__==lock['reference']['transformers']
    for package in ('numpy','tokenizers','safetensors','huggingface_hub'):
        assert importlib.metadata.version(package)==lock['reference'][package],package
    assert torch.version.git_version==lock['reference']['torch_commit']
    pinned=(source/'modeling_qwen2.py').read_bytes();assert pathlib.Path(inspect.getfile(official)).read_bytes()==pinned
    source_ref=json.loads((source/'reference-source.json').read_text())
    assert source_ref['commit']==lock['reference']['transformers_commit']
    assert hashlib.sha256(pinned).hexdigest()==lock['reference']['modeling_qwen2_sha256']
    return source_ref

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--source',type=pathlib.Path,default=ROOT/'build/qwen-source');p.add_argument('--assets',type=pathlib.Path,default=ROOT/'build/qwen-assets');a=p.parse_args()
    lock,c,files=verify_source(a.source);out=a.assets;out.mkdir(exist_ok=True)
    source_ref=reference_identity(a.source,lock)
    torch.set_num_threads(4);torch.set_num_interop_threads(1);torch.use_deterministic_algorithms(True)
    (out/'tolerances.json').write_text(json.dumps(TOL,indent=2)+'\n')
    manifest=json.loads((out/'model.json').read_text());assert sha(out/'model.gpq')==manifest['container']['sha256']
    # tokenizer文件也由固定revision的Git blob逐个验证，模型checksum不能替代它。
    for name,entry in files.items():
        if name!='model.safetensors':
            import shutil
            if not (out/name).exists():shutil.copyfile(a.source/name,out/name)
            if sha(out/name)!=entry['sha256']:raise ValueError('wrong tokenizer/config '+name)
    tok=AutoTokenizer.from_pretrained(a.source,local_files_only=True);tok2=AutoTokenizer.from_pretrained(out,local_files_only=True)
    tokenizer_cases=[]
    for text in lock['prompts']+[' a  b\n','<|endoftext|>']:
        ids=tok.encode(text,add_special_tokens=False)
        assert ids==tok2.encode(text,add_special_tokens=False)
        assert tok.decode(ids)==tok2.decode(ids)
        tokenizer_cases.append({'utf8':text,'token_ids':ids,'decoded':tok.decode(ids)})
    report={'format':'gpgpu-qwen-reference-v1','model_id':lock['model_id'],'revision':lock['revision'],'torch':torch.__version__,'torch_commit':torch.version.git_version,'transformers':transformers.__version__,'reference_source':source_ref,'tolerance':TOL,'tokenizer_cases':tokenizer_cases,'full24':[],'cases':[]}
    print('LOAD original BF16 -> FP32',flush=True)
    original=AutoModelForCausalLM.from_pretrained(a.source,torch_dtype=torch.float32,attn_implementation='eager',local_files_only=True).eval()
    exported=scalar_export_model(a.source,out)
    metadata=(out/'model.gpq').open('rb');metadata.seek(104);metadata_hash=metadata.read(32).hex();metadata.close()
    for i,text in enumerate(lock['prompts']):
        tokens=tok.encode(text,add_special_tokens=False);assert 1<=len(tokens)<=16
        print('REFERENCE full24',i,tokens,flush=True)
        base=capture(original,tokens);local=capture(exported,tokens)
        worst=max(compare(local[k],base[k],f'full24/{i}/{k}',True) for k in base)
        report['full24'].append({'prompt':i,'tokens':tokens,'tensor_count':len(base),'max_abs':worst,'original_export_exact':True})
        for layers in (1,2,4):
            print('REFERENCE prefix',i,layers,flush=True)
            trace=capture(exported,tokens,layers)
            name=f'qwen-{layers}-{i}.gold';write_case(out/name,[(0,len(tokens),trace)],tokens,layers,metadata_hash,files['tokenizer.json']['sha256'],False)
            report['cases'].append({'file':name,'layers':layers,'prompt':i,'tokens':tokens,'incremental':False,'sha256':sha(out/name),'tensors':3+17*layers})
            if i==1:
                # 完整prefix的官方结果作为每次增量参考，独立检查非零position和KV。
                traces=[]
                for count in (len(tokens)-1,len(tokens)):
                    pos=0 if count==len(tokens)-1 else count-1;t=count if pos==0 else 1
                    traces.append((pos,t,tail_trace(capture(exported,tokens[:count],layers),pos,t,layers)))
                name=f'qwen-{layers}-{i}-incremental.gold';write_case(out/name,traces,tokens,layers,metadata_hash,files['tokenizer.json']['sha256'],True)
                report['cases'].append({'file':name,'layers':layers,'prompt':i,'tokens':tokens,'incremental':True,'sha256':sha(out/name),'tensors':2*(3+17*layers)})
        (out/'reference.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    print('5B12_REFERENCE=PASS',len(report['cases']),flush=True)
if __name__=='__main__':main()
