#!/usr/bin/env python3
"""离线混合精度敏感度：用独立校准文本逐个量化MLP矩阵，观察完整24层
最后logits变化。只选择tensor格式，不修改GPU输出或验证prompt/阈值。
校准文本与正式3条质量prompt分开；最终完整组合仍须独立质量门禁。
"""
import json,pathlib
import numpy as np
import torch
from qwen_reference import ROOT,AutoModelForCausalLM,AutoTokenizer,verify_source,reference_identity
from qwen_full_assets import int4_rows

def calibrate(source,path,lock_path=None):
    # 校准复用独立CPU公式，但源锁与输出由调用方显式选择，防止覆盖Base排名。
    lock,c,files=verify_source(source,lock_path) if lock_path else verify_source(source)
    identity=reference_identity(source,lock)
    torch.set_num_threads(4);torch.set_num_interop_threads(1)
    model=AutoModelForCausalLM.from_pretrained(source,torch_dtype=torch.float32,attn_implementation='eager',local_files_only=True).eval()
    text='In a computer, data is processed by instructions. Parallel processors can perform many independent calculations.'
    tok=AutoTokenizer.from_pretrained(source,local_files_only=True);tokens=tok.encode(text,add_special_tokens=False);x=torch.tensor([tokens])
    def forward():
        with torch.inference_mode():return model(x,use_cache=False).logits[0,-1].float().cpu().numpy().copy()
    base=forward().astype(np.float64);norm=np.dot(base,base);records=[]
    for name,module in model.named_modules():
        if not any(name.endswith('.mlp.'+field) for field in ('gate_proj','up_proj','down_proj')):continue
        original=module.weight.data;w=original.cpu().numpy();raw,scales=int4_rows(w);n,k=w.shape
        packed=np.frombuffer(raw,dtype=np.uint8).reshape(n,k//2);codes=np.empty((n,k),dtype=np.int8)
        codes[:,::2]=packed&15;codes[:,1::2]=packed>>4;codes[codes>=8]-=16
        decoded=(codes.reshape(n,k//32,32).astype(np.float32)*scales[:,:,None]).reshape(n,k)
        module.weight.data=torch.from_numpy(decoded)
        got=forward().astype(np.float64);module.weight.data=original
        score=1-float(np.dot(base,got)/np.sqrt(norm*np.dot(got,got)))
        records.append({'tensor':name+'.weight','cosine_distance':score,'weight_elements':int(n*k)})
        print('PRECISION_SENSITIVITY',name,score,flush=True)
    assert len(records)==72;records.sort(key=lambda r:(r['cosine_distance'],r['tensor']))
    report={'format':'gpgpu-qwen-precision-ranking-v1','revision':lock['revision'],'reference_source':identity,
            'calibration_utf8':text,'calibration_tokens':tokens,'selection_rule':'按独立校准文本单矩阵INT4导致的最终logits cosine距离从小到大排序；组合仍过原质量门禁','ranking':records}
    path.parent.mkdir(parents=True,exist_ok=True)
    path.write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    print('5B34_PRECISION_RANKING=PASS',len(records),flush=True)
def main():
    calibrate(ROOT/'build/qwen-source',ROOT/'build/5b34/precision-ranking.json')
if __name__=='__main__':main()
