#!/usr/bin/env python3
"""从已冻结的完整FP32资产导出layer0真实Q投影片段，CPU仅生成独立验收参考。
不改原资产、不缩完整模型：这里明确是5B-6的46页投影片段，非完整Qwen替身。
输入使用官方Qwen2RMSNorm对Hello embedding处理，输出是不含后续bias的Q投影。
"""
import argparse,hashlib,json,pathlib,struct,sys
import numpy as np
import torch
from transformers.models.qwen2.modeling_qwen2 import Qwen2RMSNorm
ROOT=pathlib.Path(__file__).resolve().parents[1]

def digest(p):
    h=hashlib.sha256()
    with p.open('rb') as f:
        for b in iter(lambda:f.read(4<<20),b''):h.update(b)
    return h.hexdigest()

def main():
    p=argparse.ArgumentParser(description=__doc__);p.add_argument('--output',type=pathlib.Path,required=True);a=p.parse_args()
    a.output.mkdir(parents=True,exist_ok=False)
    lock=json.loads((ROOT/'config/qwen-full-v1.json').read_text());assets=ROOT/'build/5b34/fp32'
    m=json.loads((assets/'model.json').read_text());model=assets/'model.gpq'
    assert digest(model)==lock['profiles']['fp32']['files']['model.gpq']['sha256']
    entries={t['name']:t for t in m['tensors']}
    def tensor(name):
        t=entries[name];assert t['format']==1
        return np.memmap(model,dtype='<f4',mode='r',offset=t['offset'],shape=tuple(t['shape']))
    torch.set_num_threads(4);torch.set_num_interop_threads(1);torch.use_deterministic_algorithms(True)
    name='model.layers.0.self_attn.q_proj.weight';w=np.array(tensor(name)[:48],copy=True)
    layer=Qwen2RMSNorm(896,eps=1e-6)
    with torch.no_grad():
        layer.weight.copy_(torch.tensor(np.array(tensor('model.layers.0.input_layernorm.weight'),copy=True)))
        x=layer(torch.tensor(np.array(tensor('model.embed_tokens.weight')[9707],copy=True))[None,:]).repeat(2,1)
        expected=torch.nn.functional.linear(x,torch.tensor(w)).numpy()
    data=x.numpy().astype('<f4').tobytes()+w.astype('<f4').tobytes()+expected.astype('<f4').tobytes()
    header=bytearray(128);header[:8]=b'QWFRAG1\0'
    struct.pack_into('<8I',header,8,1,128,2,48,896,7168,172032,384)
    struct.pack_into('<Q',header,40,len(data));header[48:80]=hashlib.sha256(data).digest();header[80:112]=bytes.fromhex(m['metadata_sha256'])
    target=a.output/'fragment.bin';target.write_bytes(header+data)
    t=entries[name];record={'format':'gpgpu-qwen-managed-fragment-v1','revision':m['revision'] if 'revision'in m else lock['profiles']['fp32']['reference']['revision'],
        'model_sha256':m['container']['sha256'],'metadata_sha256':m['metadata_sha256'],'tensor':name,'tensor_offset':t['offset'],'tensor_bytes':t['bytes'],'tensor_sha256':t['sha256'],
        'stage':'layer0.Q_pre_bias','token':9707,'m':2,'n':48,'k':896,'arena_pages':46,'stack_page':45,'slice_offset':t['offset'],'slice_bytes':w.nbytes,'slice_sha256':hashlib.sha256(w.astype('<f4').tobytes()).hexdigest(),
        'input':'official Qwen2RMSNorm(embed(Hello)), duplicated rows for same-job weight reuse','atol':1e-4,'rtol':1e-4,
        'fixture':{'bytes':target.stat().st_size,'sha256':digest(target)},'generator_sha256':digest(pathlib.Path(__file__))}
    (a.output/'fragment.json').write_text(json.dumps(record,ensure_ascii=False,indent=2)+'\n')
    print('5B56_FRAGMENT_EXPORT=PASS',record['fixture'],flush=True)
if __name__=='__main__':main()
