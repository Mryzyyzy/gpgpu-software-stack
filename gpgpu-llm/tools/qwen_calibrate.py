#!/usr/bin/env python3
"""真实大K的独立CPU FP64校核。只验证已冻结预算，不按GPU误差改阈值。
全模型前4层实际forward照常执行；仅抽样投影输出行作高精度dot检查，
没有把这些CPU标定子矩阵拿去冒称GPU完整层/完整词表验证。
"""
import argparse,pathlib,json,sys,datetime
import numpy as np
import torch
from qwen_reference import ROOT,TOL,AutoModelForCausalLM,AutoTokenizer,verify_source,reference_identity

def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--timing',choices=('before-gpu','postcheck'),default='before-gpu',help='如实标注本次校核发生的阶段，不倒填时间')
    args=parser.parse_args()
    source=ROOT/'build/qwen-source';assets=ROOT/'build/qwen-assets';lock,c,files=verify_source(source)
    identity=reference_identity(source,lock)
    torch.set_num_threads(4);torch.set_num_interop_threads(1);torch.use_deterministic_algorithms(True)
    model=AutoModelForCausalLM.from_pretrained(source,torch_dtype=torch.float32,attn_implementation='eager',local_files_only=True).eval()
    model.model.layers=torch.nn.ModuleList(model.model.layers[:4]);tokenizer=AutoTokenizer.from_pretrained(source,local_files_only=True)
    records=[];handles=[];current=[0]
    def probe(name):
        def before(module,args):
            a=args[0].detach().cpu().numpy().reshape(-1,module.in_features)
            # 输出取固定散布行，K完整保留896或4864，包含大词表末行/尾部。
            rows=np.unique(np.r_[np.arange(min(16,module.out_features)),np.linspace(0,module.out_features-1,32,dtype=int)])
            w=module.weight.detach().cpu().numpy()[rows]
            high=a.astype(np.float64)@w.astype(np.float64).T
            sequential=np.zeros((len(a),len(rows)),dtype=np.float32)
            for k in range(module.in_features):
                sequential=np.add(sequential,np.multiply(a[:,k,None],w[None,:,k],dtype=np.float32),dtype=np.float32)
            error=np.abs(sequential.astype(np.float64)-high);bound=TOL['atol']+TOL['rtol']*np.abs(high)
            assert np.isfinite(high).all() and np.isfinite(sequential).all() and (error<=bound).all(),name
            worst=np.unravel_index(error.argmax(),error.shape)
            records.append({'prompt':current[0],'tensor':name,'shape':[len(a),module.out_features,module.in_features],
                            'sampled_output_rows':rows.tolist(),'full_k':module.in_features,'max_abs':float(error.max()),
                            'max_rel':float((error/np.maximum(np.abs(high),1e-6)).max()),'rms':float(np.sqrt((error**2).mean())),
                            'worst_token':int(worst[0]),'worst_output_row':int(rows[worst[1]]),'max_budget_fraction':float((error/bound).max())})
        return before
    for name,module in model.named_modules():
        if isinstance(module,torch.nn.Linear):handles.append(module.register_forward_pre_hook(probe(name)))
    with torch.inference_mode():
        for i,text in enumerate(lock['prompts']):current[0]=i;model(torch.tensor([tokenizer.encode(text,add_special_tokens=False)]),use_cache=False)
    for h in handles:h.remove()
    assert len(records)==3*(4*7+1) and set(r['full_k'] for r in records)=={896,4864}
    report={'format':'gpgpu-qwen-fp64-calibration-v1','created_utc':datetime.datetime.now(datetime.timezone.utc).isoformat(),
            'revision':lock['revision'],'reference_source':identity,'torch':torch.__version__,'torch_commit':torch.version.git_version,'tolerance':TOL,'records':records,
            'timing':args.timing,'timing_note':'预算0.01/0.001沿用事先冻结的real FP32 contract，本工具只校核，不改预算；时间以本报告created_utc为准。',
            'scope':'CPU完整前4层forward，投影抽样行、K完整；非GPU模型替代门禁。'}
    (assets/'calibration.json').write_text(json.dumps(report,ensure_ascii=False,indent=2)+'\n')
    print('5B12_FP64_CALIBRATION=PASS',len(records),max(r['max_abs'] for r in records),max(r['max_budget_fraction'] for r in records),flush=True)
if __name__=='__main__':main()
