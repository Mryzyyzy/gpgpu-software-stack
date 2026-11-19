#!/usr/bin/env python3
"""固定Qwen base资产身份/导出容器，host使用。大权重只进build目录。
不执行远程model code，不读取token凭据；所有网络URL固定到完整revision。
容器只含FP32原值及派生RoPE表，不把自定义格式冒称safetensors/GGUF。
"""
import argparse,hashlib,json,os,pathlib,shutil,struct,sys,urllib.request
import numpy as np
ROOT=pathlib.Path(__file__).resolve().parents[1]
LOCK=ROOT/'config/qwen2.5-0.5b-v1.json'
HEADER,ENTRY=160,192
FIELDS=['input_layernorm.weight','self_attn.q_proj.weight','self_attn.q_proj.bias',
        'self_attn.k_proj.weight','self_attn.k_proj.bias','self_attn.v_proj.weight','self_attn.v_proj.bias',
        'self_attn.o_proj.weight','post_attention_layernorm.weight','mlp.gate_proj.weight','mlp.up_proj.weight','mlp.down_proj.weight']
def sha(path):
    h=hashlib.sha256()
    with pathlib.Path(path).open('rb') as f:
        for b in iter(lambda:f.read(4<<20),b''):h.update(b)
    return h.hexdigest()
def git_blob(path):
    # HF的小文件不是LFS对象，必须按Git blob算法核对，不能只信相同长度。
    p=pathlib.Path(path);h=hashlib.sha1(b'blob '+str(p.stat().st_size).encode()+b'\0')
    with p.open('rb') as f:
        for b in iter(lambda:f.read(1<<20),b''):h.update(b)
    return h.hexdigest()
def matches(p,item):
    return p.is_file() and p.stat().st_size==item['size'] and (sha(p)==item['lfs']['sha256'] if item.get('lfs') else git_blob(p)==item['blobId'])
def ordered(config):
    return ['model.embed_tokens.weight','model.norm.weight','aux.rope.cos','aux.rope.sin']+[f'model.layers.{i}.{field}' for i in range(config['num_hidden_layers']) for field in FIELDS]
def expected_shapes(c,capacity):
    h=c['hidden_size'];f=c['intermediate_size'];v=c['vocab_size'];d=h//c['num_attention_heads'];kv=c['num_key_value_heads']*d
    layer=[[h],[h,h],[h],[kv,h],[kv],[kv,h],[kv],[h,h],[h],[f,h],[f,h],[h,f]]
    return [[v,h],[h],[capacity,d//2],[capacity,d//2]]+layer*c['num_hidden_layers']
def download(source,lock_path=LOCK):
    # 新聊天资产显式指定独立源锁；默认参数保留原Base工具的字节/行为。
    lock=json.loads(pathlib.Path(lock_path).read_text());source.mkdir(parents=True,exist_ok=True)
    url=f"https://huggingface.co/api/models/{lock['model_id']}/revision/{lock['revision']}?blobs=true"
    with urllib.request.urlopen(url,timeout=60) as f:meta=json.load(f)
    if meta['sha']!=lock['revision']:raise ValueError('revision mismatch')
    if lock.get('source_entries') is not None:
        entries={x['rfilename']:x for x in meta['siblings'] if x['rfilename']!='.gitattributes'}
        if entries!=lock['source_entries']:raise ValueError('frozen upstream entries mismatch')
    for item in meta['siblings']:
        name=item['rfilename']
        if name=='.gitattributes':continue
        target=source/name;expected=item.get('lfs',{}).get('sha256')
        if matches(target,item):continue
        print('DOWNLOAD',name,flush=True);tmp=source/(name+'.part');h=hashlib.sha256();count=0
        with urllib.request.urlopen(f"https://huggingface.co/{lock['model_id']}/resolve/{lock['revision']}/{name}",timeout=180) as r,tmp.open('wb') as out:
            while b:=r.read(4<<20):out.write(b);h.update(b);count+=len(b)
        if not matches(tmp,item):raise ValueError('upstream size/hash mismatch: '+name)
        tmp.replace(target)
    (source/'upstream-metadata.json').write_text(json.dumps(meta,indent=2)+'\n')
    # 参考框架也锁完整commit，而非未来会移动的main/tag。
    ref=lock['reference'];commit=ref['transformers_commit']
    with urllib.request.urlopen(f'https://raw.githubusercontent.com/huggingface/transformers/{commit}/src/transformers/models/qwen2/modeling_qwen2.py',timeout=60) as f:raw=f.read()
    if hashlib.sha256(raw).hexdigest()!=ref['modeling_qwen2_sha256']:raise ValueError('reference source checksum')
    (source/'modeling_qwen2.py').write_bytes(raw)
    (source/'reference-source.json').write_text(json.dumps({'tag':'v4.46.3','commit':commit,'modeling_qwen2_sha256':hashlib.sha256(raw).hexdigest()},indent=2)+'\n')
def verify_source(source,lock_path=LOCK):
    lock_path=pathlib.Path(lock_path)
    lock=json.loads(lock_path.read_text());meta=json.loads((source/'upstream-metadata.json').read_text())
    if meta['sha']!=lock['revision']:raise ValueError('source revision mismatch')
    if lock.get('source_entries') is not None:
        entries={x['rfilename']:x for x in meta['siblings'] if x['rfilename']!='.gitattributes'}
        if entries!=lock['source_entries']:raise ValueError('frozen upstream entries mismatch')
    # 已进入版本库的源摘要独立于可写build缓存。不能同时改缓存文件和
    # upstream-metadata就把另一份权重冒称固定revision。
    frozen=lock_path.with_name(lock_path.stem.removesuffix('-v1')+'-assets-v1.json')
    trusted=json.loads(frozen.read_text()) if frozen.exists() else None
    if trusted and trusted['revision']!=lock['revision']:raise ValueError('source lock/manifest revision mismatch')
    files={}
    for item in meta['siblings']:
        name=item['rfilename']
        if name=='.gitattributes':continue
        p=source/name;digest=sha(p)
        if not matches(p,item):raise ValueError('source checksum: '+name)
        if trusted and (name not in trusted['source_files'] or digest!=trusted['source_files'][name]['sha256']):raise ValueError('frozen source checksum: '+name)
        files[name]={'bytes':p.stat().st_size,'sha256':digest}
    if trusted and set(files)!=set(trusted['source_files']):raise ValueError('frozen source file set mismatch')
    config=json.loads((source/'config.json').read_text())
    if not config['tie_word_embeddings'] or config.get('use_sliding_window') or config['model_type']!='qwen2':raise ValueError('unsupported model semantic')
    return lock,config,files

def export(source,target,capacity):
    import torch
    from safetensors import safe_open
    lock,c,files=verify_source(source)
    if not 1<=capacity<=16:raise ValueError('context limit')
    if target.exists():raise FileExistsError(target)
    names=ordered(c);shapes=expected_shapes(c,capacity);offset=(HEADER+ENTRY*len(names)+63)&~63
    d=c['hidden_size']//c['num_attention_heads']
    # 和固定官方实现一样在FP32中生成inv_freq/相位，表只作为只读系数。
    inv=1.0/(c['rope_theta']**(torch.arange(0,d,2,dtype=torch.float32)/d))
    phase=torch.arange(capacity,dtype=torch.float32)[:,None]*inv[None,:]
    tables={'aux.rope.cos':phase.cos().numpy(),'aux.rope.sin':phase.sin().numpy()}
    records=[];tmp=target.with_suffix(target.suffix+'.part');target.parent.mkdir(parents=True,exist_ok=True)
    with safe_open(str(source/'model.safetensors'),framework='pt') as f,tmp.open('w+b') as out:
        original=set(f.keys());wanted=set(names)-set(tables)
        if original!=wanted:raise ValueError('tensor names missing/extra: '+str(original^wanted))
        out.seek(offset)
        for name,shape in zip(names,shapes):
            if name not in tables and f.get_slice(name).get_shape()!=shape:raise ValueError('shape: '+name)
            start=out.tell();pad=(-start)%64;out.write(bytes(pad));start+=pad;h=hashlib.sha256()
            # 每次最多4096行，BF16->FP32只产生当前块；不复制整份2GB模型。
            tensor=tables[name] if name in tables else f.get_tensor(name)
            if name not in tables and tensor.dtype!=torch.bfloat16:raise ValueError('source dtype: '+name)
            for begin in range(0,shape[0],4096):
                block=tensor[begin:begin+4096]
                values=np.asarray(block if name in tables else block.float().numpy(),dtype='<f4',order='C')
                if not np.isfinite(values).all():raise ValueError('non-finite asset: '+name)
                raw=values.tobytes();out.write(raw);h.update(raw)
            length=out.tell()-start
            if length!=int(np.prod(shape,dtype=np.uint64))*4:raise ValueError('length: '+name)
            records.append({'name':name,'shape':shape,'dtype':'F32','source_dtype':'derived' if name in tables else 'BF16','offset':start,'bytes':length,'sha256':h.hexdigest()})
            print('EXPORTED',name,length,flush=True)
        total=out.tell();header=bytearray(HEADER)
        header[:8]=b'GPGQWN1\0';struct.pack_into('<6I',header,8,1,0x01020304,HEADER,ENTRY,len(names),48)
        cfg=[c['num_hidden_layers'],c['hidden_size'],c['intermediate_size'],c['vocab_size'],c['num_attention_heads'],c['num_key_value_heads'],d,capacity,
             struct.unpack('<I',struct.pack('<f',c['rms_norm_eps']))[0],struct.unpack('<I',struct.pack('<f',c['rope_theta']))[0],0,0]
        struct.pack_into('<12I',header,32,*cfg);struct.pack_into('<3Q',header,80,HEADER,offset,total)
        directory=bytearray()
        for r in records:
            e=bytearray(ENTRY);raw=r['name'].encode('ascii');assert len(raw)<96;e[:len(raw)]=raw
            struct.pack_into('<2I4I2I2Q',e,96,1,len(r['shape']),*(r['shape']+[0]*(4-len(r['shape']))),0,0,r['offset'],r['bytes'])
            e[144:176]=bytes.fromhex(r['sha256']);directory+=e
        metadata=header+directory+bytes(offset-HEADER-len(directory));header[104:136]=hashlib.sha256(metadata).digest()
        out.seek(0);out.write(header);out.write(directory);out.write(bytes(offset-HEADER-len(directory)))
    tmp.replace(target)
    manifest={'format':'gpgpu-qwen-assets-v1','model_id':lock['model_id'],'revision':lock['revision'],'config':c,'capacity':capacity,'source_files':files,
              'tensor_count':len(records),'aliases':{'lm_head.weight':'model.embed_tokens.weight'},'container':{'name':target.name,'bytes':total,'sha256':sha(target)},
              'tensors':records,'reference_versions':lock['reference'],'rules':'完整24层资产，GPU门禁只选择前1/2/4层；不裁hidden/词表，不声称完整模型已执行'}
    target.with_suffix('.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
    for name in files:
        if name!='model.safetensors':shutil.copyfile(source/name,target.parent/name)
    print('5B12_EXPORT=PASS',total,len(records),flush=True)

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('action',choices=['download','export','verify']);p.add_argument('--source',type=pathlib.Path,default=ROOT/'build/qwen-source');p.add_argument('--output',type=pathlib.Path,default=ROOT/'build/qwen-assets/model.gpq');p.add_argument('--capacity',type=int,default=16);a=p.parse_args()
    if a.action=='download':download(a.source)
    elif a.action=='export':export(a.source,a.output,a.capacity)
    else:print('5B12_SOURCE=PASS',verify_source(a.source)[0]['revision'])
if __name__=='__main__':main()
