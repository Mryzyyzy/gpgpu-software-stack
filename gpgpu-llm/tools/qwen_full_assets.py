#!/usr/bin/env python3
"""5B-3/4完整模型容器v2：全24层与完整词表，分块导出FP32或INT4/BF16。
资产转换只在host进行。INT4的scale固定group32/RNE，低nibble先存；
guest以后直接消费打包数据，不借此工具生成CPU推理回退路径。
"""
import argparse,hashlib,json,pathlib,struct
import numpy as np
from qwen_assets import ROOT,verify_source,ordered,expected_shapes,sha
HEADER,ENTRY=160,224
POLICIES={'mlp':1,'gate-up':2,'up':3,'ranked':4}

def tensor_format(index,profile,policy,selected=None,names=None):
    if not profile:return 1
    if index==0:return 2  # tied embedding/head保持原始BF16，完全不损失源权重精度。
    if index<4:return 1
    slot=(index-4)%12
    if slot in (0,2,4,6,8):return 1  # norm、QKV bias为F32。
    if policy==4:return 6 if names[index] in selected else 2
    if slot in ({1:(9,10,11),2:(9,10),3:(10,)}[policy]):return 6
    return 2

def int4_rows(values):
    """独立Numpy编码器。源K896/4864都是32倍数；通用尾组由5A codec另测。
    每行独立组，F32 max/7、零组scale1、正scale下限FLT_MIN，RNE夹[-7,7]。
    不共享设备解码器/累加函数，CPU reference将另做独立解包。
    """
    rows,k=values.shape;assert k%32==0
    groups=values.reshape(rows,k//32,32)
    maximum=np.max(np.abs(groups),axis=2)
    scales=np.where(maximum==0,np.float32(1),np.maximum(maximum/np.float32(7),np.finfo(np.float32).tiny)).astype('<f4')
    rounded=np.clip(np.rint(groups/scales[:,:,None]),-7,7).astype(np.int8).reshape(rows,k)
    codes=rounded.astype(np.uint8)&15
    return (codes[:,::2]|(codes[:,1::2]<<4)).tobytes(),scales

def export(source,target,capacity,profile,policy,int4_count=40,ranking_path=None,lock_path=None):
    import torch
    from safetensors import safe_open
    # 显式独立锁让Instruct校准/导出与旧Base互不覆盖；旧调用保持默认。
    lock,c,files=verify_source(source,lock_path) if lock_path else verify_source(source)
    assert 16<=capacity<=256
    if target.exists():raise FileExistsError(target)
    target.parent.mkdir(parents=True,exist_ok=True)
    names=ordered(c);selected=None;ranking=None
    if profile and policy==4:
        # 默认复现已提交的校准选择；探索新策略需显式传入另一个ranking。
        # 不在每次构建时悄悄重新选择40项，避免不同host改变固定资产身份。
        ranking=json.loads((ranking_path or ROOT/'config/qwen-full-precision-v1.json').read_text());assert ranking['revision']==lock['revision'] and 1<=int4_count<=72
        # 排名是离线策略输入，不可信的重复项/非MLP名字会悄悄改变压缩比例。
        # 固定完整72项集合与排序，防止清单损坏却仍导出“40矩阵INT4”。
        expected={names[4+layer*12+slot] for layer in range(24) for slot in (9,10,11)}
        rows=ranking['ranking']
        assert len(rows)==72 and {r['tensor'] for r in rows}==expected
        assert all(np.isfinite(r['cosine_distance']) and 0<=r['cosine_distance']<=2 for r in rows)
        assert rows==sorted(rows,key=lambda r:(r['cosine_distance'],r['tensor']))
        selected={r['tensor'] for r in ranking['ranking'][:int4_count]}
    shapes=expected_shapes(c,capacity);data_start=(HEADER+ENTRY*len(names)+63)&~63
    d=c['hidden_size']//c['num_attention_heads']
    inv=1.0/(c['rope_theta']**(torch.arange(0,d,2,dtype=torch.float32)/d))
    phase=torch.arange(capacity,dtype=torch.float32)[:,None]*inv[None,:]
    tables={'aux.rope.cos':phase.cos().numpy(),'aux.rope.sin':phase.sin().numpy()}
    records=[];temporary=target.with_suffix('.part')
    with safe_open(str(source/'model.safetensors'),framework='pt') as sf,temporary.open('w+b') as out:
        assert set(sf.keys())==set(names)-set(tables)
        out.seek(data_start)
        for index,(name,shape) in enumerate(zip(names,shapes)):
            fmt=tensor_format(index,profile,policy,selected,names)
            if name not in tables:assert sf.get_slice(name).get_shape()==shape
            tensor=tables[name] if name in tables else sf.get_tensor(name)
            if name not in tables:assert tensor.dtype==torch.bfloat16
            out.write(bytes((-out.tell())%64));offset=out.tell();digest=hashlib.sha256();scale_chunks=[]
            # 有界256行临时区，转换/量化从不产生全模型FP32副本。
            for begin in range(0,shape[0],256):
                block=tensor[begin:begin+256]
                if fmt==2:
                    raw=block.view(torch.uint16).numpy().astype('<u2',copy=False).tobytes()
                else:
                    values=np.asarray(block if name in tables else block.float().numpy(),dtype='<f4',order='C')
                    if not np.isfinite(values).all():raise ValueError('non-finite '+name)
                    if fmt==6:raw,scales=int4_rows(values);scale_chunks.append(scales)
                    else:raw=values.tobytes()
                digest.update(raw);out.write(raw)
            length=out.tell()-offset;scale_offset=scale_bytes=0;scale_hash=bytes(32)
            if fmt==6:
                out.write(bytes((-out.tell())%64));scale_offset=out.tell();scales=np.concatenate(scale_chunks,axis=0).astype('<f4',copy=False)
                raw=scales.tobytes();scale_bytes=len(raw);scale_hash=hashlib.sha256(raw).digest();out.write(raw)
            records.append({'name':name,'shape':shape,'format':fmt,'offset':offset,'bytes':length,'sha256':digest.hexdigest(),
                            'scale_offset':scale_offset,'scale_bytes':scale_bytes,'scale_sha256':scale_hash.hex()})
            print('FULL_EXPORT',name,fmt,length,scale_bytes,flush=True)
        total=out.tell();header=bytearray(HEADER);header[:8]=b'GPGQWN2\0'
        struct.pack_into('<6I',header,8,2,0x01020304,HEADER,ENTRY,len(names),48)
        cfg=[24,896,4864,151936,14,2,64,capacity,struct.unpack('<I',struct.pack('<f',1e-6))[0],struct.unpack('<I',struct.pack('<f',1e6))[0],0,0]
        struct.pack_into('<12I',header,32,*cfg);struct.pack_into('<3Q',header,80,HEADER,data_start,total)
        struct.pack_into('<3I',header,136,profile,policy if profile else 0,32 if profile else 0)
        directory=bytearray()
        for r in records:
            e=bytearray(ENTRY);name=r['name'].encode();e[:len(name)]=name
            struct.pack_into('<2I4I2I2Q',e,96,r['format'],len(r['shape']),*(r['shape']+[0]*(4-len(r['shape']))),0,0,r['offset'],r['bytes'])
            e[144:176]=bytes.fromhex(r['sha256']);struct.pack_into('<2Q',e,176,r['scale_offset'],r['scale_bytes']);e[192:224]=bytes.fromhex(r['scale_sha256']);directory+=e
        metadata=header+directory+bytes(data_start-HEADER-len(directory));header[104:136]=hashlib.sha256(metadata).digest()
        out.seek(0);out.write(header);out.write(directory);out.write(bytes(data_start-HEADER-len(directory)))
    temporary.replace(target)
    distribution={str(fmt):sum(r['bytes']+r['scale_bytes'] for r in records if r['format']==fmt) for fmt in (1,2,6)}
    manifest={'format':'gpgpu-qwen-assets-v2','model_id':lock['model_id'],'revision':lock['revision'],'license':lock['license'],
              'profile':'fp32' if not profile else 'mixed-int4-bf16','policy':None if not profile else next(k for k,v in POLICIES.items() if v==policy),
              'config':c,'capacity':capacity,'source_files':files,'aliases':{'lm_head.weight':'model.embed_tokens.weight'},
              'container':{'name':target.name,'bytes':total,'sha256':sha(target)},'metadata_sha256':header[104:136].hex(),'tensors':records,'format_bytes':distribution,'precision_selection':None if selected is None else {'int4_tensors':sorted(selected),'ranking':ranking},
              'rules':'完整24层/完整hidden/完整词表；INT4只在device当前K块解码，敏感矩阵BF16，norm/bias/scale/activation/KV均FP32。'}
    # 早期FP32/固定策略清单没有这个可选字段，不能后来加null改变已冻结的
    # manifest SHA。不存在与显式null不是同一份JSON，不能用dict.get忽略差别。
    if selected is None:manifest.pop('precision_selection')
    target.with_suffix('.json').write_text(json.dumps(manifest,ensure_ascii=False,indent=2)+'\n')
    print('5B34_EXPORT=PASS',profile,policy,total,distribution,flush=True)

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--source',type=pathlib.Path,default=ROOT/'build/qwen-source');p.add_argument('--output',type=pathlib.Path,required=True)
    p.add_argument('--profile',choices=('fp32','mixed'),required=True);p.add_argument('--policy',choices=POLICIES,default='mlp');p.add_argument('--capacity',type=int,default=256);p.add_argument('--int4-count',type=int,default=40)
    p.add_argument('--ranking',type=pathlib.Path,help='默认使用已提交的独立校准排名；新实验需显式选择')
    a=p.parse_args()
    export(a.source,a.output,a.capacity,int(a.profile=='mixed'),POLICIES[a.policy],a.int4_count,a.ranking)
if __name__=='__main__':main()
