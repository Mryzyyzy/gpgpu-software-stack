#!/usr/bin/env python3
"""完整24层独立CPU参考与量化质量门禁。GPU运行前冻结greedy、teacher-forcing、
逐步全词表logits和EOS策略。CPU可展开量化权重作reference；该内存不能混入
2GiB guest的峰值报告，guest只读取单独的压缩盘且不得创建这些FP32参数。
"""
import argparse,gc,json,pathlib,struct,sys
import numpy as np
import torch
from qwen_reference import ROOT,TOL,official,AutoModelForCausalLM,AutoConfig,AutoTokenizer,reference_identity,verify_source,sha

def exported_model(source,assets):
    manifest=json.loads((assets/'model.json').read_text());cfg=AutoConfig.from_pretrained(source,local_files_only=True)
    with torch.device('meta'):model=AutoModelForCausalLM.from_config(cfg,attn_implementation='eager')
    state={};maps=[]
    for r in manifest['tensors']:
        name=r['name']
        if name.startswith('aux.'):continue
        shape=tuple(r['shape']);fmt=r['format']
        if fmt==1:
            a=np.memmap(assets/'model.gpq',dtype='<f4',mode='c',offset=r['offset'],shape=shape);maps.append(a);value=torch.from_numpy(a)
        elif fmt==2:
            # 参考侧精确BF16拓宽；与GPU包解码实现独立。
            bits=np.memmap(assets/'model.gpq',dtype='<u2',mode='r',offset=r['offset'],shape=shape)
            value=torch.from_numpy((bits.astype(np.uint32)<<16).view(np.float32))
        else:
            n,k=shape;packed=np.memmap(assets/'model.gpq',dtype=np.uint8,mode='r',offset=r['offset'],shape=(n,k//2))
            scales=np.memmap(assets/'model.gpq',dtype='<f4',mode='r',offset=r['scale_offset'],shape=(n,k//32))
            decoded=np.empty(shape,dtype=np.float32)
            for begin in range(0,n,128):
                block=packed[begin:begin+128];codes=np.empty((len(block),k),dtype=np.int8)
                codes[:,::2]=(block&15).astype(np.int8);codes[:,1::2]=(block>>4).astype(np.int8)
                assert not (codes==8).any();codes[codes>=8]-=16
                decoded[begin:begin+128]=(codes.reshape(len(block),k//32,32).astype(np.float32)*scales[begin:begin+128,:,None]).reshape(len(block),k)
            value=torch.from_numpy(decoded)
        state[name]=value
    state['lm_head.weight']=state['model.embed_tokens.weight'];model.load_state_dict(state,assign=True,strict=True);model.tie_weights();model.eval();model._asset_maps=maps
    model.model.rotary_emb=official.Qwen2RotaryEmbedding(config=cfg,device='cpu')
    for layer in model.model.layers:layer.self_attn.rotary_emb=official.Qwen2RotaryEmbedding(config=cfg,device='cpu')
    assert all(b.device.type=='cpu' for b in model.buffers()) and len(model.model.layers)==24
    assert model.lm_head.weight.data_ptr()==model.model.embed_tokens.weight.data_ptr()
    return model

def logits(model,tokens):
    # 完整前缀重算，和GPU增量KV实现独立，避免双方共享同一个cache错误。
    with torch.inference_mode():return model(torch.tensor([tokens]),use_cache=False).logits[0,-1].float().numpy().copy()
def greedy(model,tokens):
    history=list(tokens);ids=[];outputs=[]
    for _ in range(8):
        x=logits(model,history);outputs.append(x);token=int(np.argmax(x));ids.append(token);history.append(token)
    return ids,outputs

def metrics(a,b):
    aa=a.astype(np.float64);bb=b.astype(np.float64);diff=np.abs(aa-bb)
    overlap=len(set(np.argsort(-a,kind='stable')[:5])&set(np.argsort(-b,kind='stable')[:5]))
    return {'max_abs':float(diff.max()),'max_rel':float((diff/np.maximum(np.abs(bb),1e-6)).max()),'rms':float(np.sqrt((diff**2).mean())),
            'cosine':float(np.dot(aa,bb)/np.sqrt(np.dot(aa,aa)*np.dot(bb,bb))),'top5_overlap':overlap,
            'top1_margin':float(np.sort(b)[-1]-np.sort(b)[-2])}
def write_fixture(path,manifest,cases):
    # 64B身份头之后是3个prompt，每项保存原token、8个CPU greedy ID及
    # own-greedy/original-teacher两组8xV F32。质量比较用同一original历史。
    with path.open('wb') as f:
        f.write(b'QWFULL1\0');f.write(struct.pack('<6I',1,24,151936,len(cases),8,151643));f.write(bytes.fromhex(manifest['metadata_sha256']))
        for c in cases:
            f.write(struct.pack('<2I',c['id'],len(c['tokens'])));f.write(struct.pack('<'+'I'*len(c['tokens']),*c['tokens']))
            f.write(struct.pack('<8I',*c['generated']));f.write(struct.pack('<8I',*c['teacher_tokens']))
            for kind in ('own_logits','teacher_logits'):
                for row in c[kind]:f.write(np.asarray(row,dtype='<f4').tobytes())

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--assets',type=pathlib.Path,required=True);p.add_argument('--original',type=pathlib.Path,default=ROOT/'build/5b34/original');a=p.parse_args()
    source=ROOT/'build/qwen-source';lock,config,files=verify_source(source);identity=reference_identity(source,lock)
    torch.set_num_threads(4);torch.set_num_interop_threads(1);torch.use_deterministic_algorithms(True)
    tokenizer=AutoTokenizer.from_pretrained(source,local_files_only=True);a.original.mkdir(parents=True,exist_ok=True)
    original_json=a.original/'reference.json';original_npz=a.original/'logits.npz'
    corpus=['Hello! I am learning about GPUs.','The capital of France is Paris.','你好，GPU！这是一次测试。']
    if not original_json.exists():
        original=AutoModelForCausalLM.from_pretrained(source,torch_dtype=torch.float32,attn_implementation='eager',local_files_only=True).eval()
        records=[];data={};nll=[]
        for i,text in enumerate(lock['prompts']):
            tokens=tokenizer.encode(text,add_special_tokens=False);generated,outputs=greedy(original,tokens)
            records.append({'id':i,'prompt_utf8':text,'tokens':tokens,'generated':generated,'generated_text':tokenizer.decode(generated),'eos_positions':[j for j,t in enumerate(generated) if t==151643]})
            data[str(i)]=np.stack(outputs);print('ORIGINAL_GREEDY',i,generated,flush=True)
        for text in corpus:
            ids=tokenizer.encode(text,add_special_tokens=False)
            with torch.inference_mode():out=original(torch.tensor([ids]),use_cache=False).logits[0,:-1].float()
            nll.append(float(torch.nn.functional.cross_entropy(out,torch.tensor(ids[1:]))))
        original_json.write_text(json.dumps({'model_id':lock['model_id'],'revision':lock['revision'],'reference_source':identity,'prompts':records,'corpus':corpus,'nll':nll},ensure_ascii=False,indent=2)+'\n')
        np.savez(original_npz,**data);del original;gc.collect()
    baseline=json.loads(original_json.read_text());base_logits=np.load(original_npz)
    assert baseline['revision']==lock['revision'] and baseline['reference_source']==identity
    manifest=json.loads((a.assets/'model.json').read_text());assert sha(a.assets/'model.gpq')==manifest['container']['sha256']
    model=exported_model(source,a.assets);cases=[];quality=[]
    for item in baseline['prompts']:
        i=item['id'];tokens=item['tokens'];generated,own=greedy(model,tokens)
        history=list(tokens);teacher=[]
        for step,token in enumerate(item['generated']):
            row=logits(model,history);teacher.append(row);history.append(token);metric=metrics(row,base_logits[str(i)][step]);metric.update(prompt=i,step=step);quality.append(metric)
            if manifest['profile']=='fp32':
                assert np.allclose(row,base_logits[str(i)][step],atol=TOL['atol'],rtol=TOL['rtol'])
        if manifest['profile']=='fp32':assert generated==item['generated']
        cases.append({'id':i,'prompt_utf8':item['prompt_utf8'],'tokens':tokens,'generated':generated,'generated_text':tokenizer.decode(generated),'teacher_tokens':item['generated'],'own_logits':own,'teacher_logits':teacher})
        print('PROFILE_GREEDY',manifest['profile'],i,generated,flush=True)
    nll=[]
    for text in corpus:
        ids=tokenizer.encode(text,add_special_tokens=False)
        with torch.inference_mode():out=model(torch.tensor([ids]),use_cache=False).logits[0,:-1].float()
        nll.append(float(torch.nn.functional.cross_entropy(out,torch.tensor(ids[1:]))))
    mean_cos=float(np.mean([r['cosine'] for r in quality]));mean_top=float(np.mean([r['top5_overlap'] for r in quality]));passed=mean_cos>=0.98 and mean_top>=3
    report={'format':'gpgpu-qwen-full-reference-v1','revision':lock['revision'],'reference_source':identity,'profile':manifest['profile'],'policy':manifest['policy'],
            'capacity':64,'steps':8,'rounds':3,'eos_acceptance':'固定8步，忽略EOS仅用于数量门禁；普通CLI默认EOS停止',
            'cpu_reference':'完整24层完整前缀重算；量化reference在host展开FP32，非guest内存',
            'tolerance':TOL,'quality_threshold':{'mean_cosine':0.98,'mean_top5_overlap':3},'quality_pass':passed,
            'mean_cosine':mean_cos,'mean_top5_overlap':mean_top,'nll_original':baseline['nll'],'nll_profile':nll,
            'nll_mean_delta':float(np.mean(nll)-np.mean(baseline['nll'])),'quality':quality,
            'cases':[{k:v for k,v in c.items() if not k.endswith('_logits')} for c in cases]}
    (a.assets/'reference.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    write_fixture(a.assets/'reference.bin',manifest,cases)
    import shutil
    for name in ('LICENSE','config.json','tokenizer.json','tokenizer_config.json','vocab.json','merges.txt'):shutil.copyfile(source/name,a.assets/name)
    report['fixture']={'bytes':(a.assets/'reference.bin').stat().st_size,'sha256':sha(a.assets/'reference.bin')}
    (a.assets/'reference.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    print('5B34_REFERENCE='+('PASS' if passed else 'QUALITY_FAIL'),mean_cos,mean_top,report['nll_mean_delta'],flush=True)
    if not passed:sys.exit(1)
if __name__=='__main__':main()
