#!/usr/bin/env python3
"""host独立参考：官方CPU前缀重算，导出/量化与GPU推理分开。

输入集合和容限来自先冻结的chat-acceptance-v1.json。保存完整词表黄金值，
后续guest不能只凭token看起来合理就通过。大文件只进build/6-chat。
"""
import gc
import hashlib
import json
from pathlib import Path
import shutil
import struct
import sys
import time

STACK = Path(__file__).resolve().parents[2]
LLM = STACK / 'gpgpu-llm'
sys.path.insert(0, str(LLM / 'tools'))
import numpy as np
import torch
from qwen_assets import verify_source, sha
from qwen_reference import AutoTokenizer, AutoModelForCausalLM, reference_identity
from qwen_full_reference import exported_model, logits, metrics

ROOT = LLM / 'build/6-chat'
SOURCE = ROOT / 'source'
LOCK = LLM / 'config/qwen2.5-0.5b-instruct-v1.json'
SPEC = json.loads((LLM / 'config/chat-acceptance-v1.json').read_text())


def save_fixture(path, metadata, cases, prefix=False):
    # 头：magic8/version/layers/prefix/cases/vocab/context/metadataSHA。
    # 每例ntokens/steps，随后输入IDs、期望IDs及steps行全词表F32。
    with path.open('wb') as out:
        out.write(b'GCHATRF1')
        out.write(struct.pack('<6I', 1, prefix or 24, int(bool(prefix)), len(cases), 151936, 16 if prefix else 256))
        out.write(bytes.fromhex(metadata))
        for c in cases:
            out.write(struct.pack('<2I', len(c['tokens']), len(c['generated'])))
            out.write(struct.pack('<'+'I'*len(c['tokens']), *c['tokens']))
            out.write(struct.pack('<'+'I'*len(c['generated']), *c['generated']))
            for row in c['logits']:
                out.write(np.asarray(row, dtype='<f4').tobytes())


def run_cases(model, tokenizer):
    cases = []
    def generate(name, messages, maximum, raw=None):
        tokens = list(raw) if raw is not None else tokenizer.apply_chat_template(messages, tokenize=True, add_generation_prompt=True)
        assert len(tokens)+maximum-1 <= 256
        history = list(tokens); ids = []; rows = []
        for _ in range(maximum):
            row = logits(model, history)
            assert np.isfinite(row).all()
            token = int(np.argmax(row)); rows.append(row); ids.append(token)
            if token in SPEC['stop_ids']:
                break
            history.append(token)
        text = tokenizer.decode(ids, skip_special_tokens=True, clean_up_tokenization_spaces=False)
        result = {'name': name, 'tokens': tokens, 'generated': ids, 'text': text, 'logits': rows}
        cases.append(result)
        print('6_CPU_CASE', name, len(tokens), ids, repr(text), flush=True)
        return text
    system = {'role': 'system', 'content': '你是一个简洁的助手。'}
    for case in SPEC['cases']:
        generate(case['name'], [system, {'role': 'user', 'content': case['text']}], case['max_new'])
    messages = [system]
    for i, question in enumerate(SPEC['dialogue']):
        messages.append({'role': 'user', 'content': question})
        answer = generate('dialogue-'+str(i), messages, 8)
        messages.append({'role': 'assistant', 'content': answer})
    generate('long-256', None, 1, SPEC['long_prefill_tokens'])
    return cases


def main():
    lock, config, source_files = verify_source(SOURCE, LOCK)
    identity = reference_identity(SOURCE, lock)
    torch.set_num_threads(4); torch.set_num_interop_threads(1)
    torch.use_deterministic_algorithms(True)
    tokenizer = AutoTokenizer.from_pretrained(SOURCE, local_files_only=True)
    # 原模型先独立求出期望；不借GPU KV，不共享guest浮点实现。
    model = AutoModelForCausalLM.from_pretrained(SOURCE, torch_dtype=torch.float32,
             attn_implementation='eager', local_files_only=True).eval()
    original = run_cases(model, tokenizer)
    del model; gc.collect()
    summary = {'format': 'gpgpu-chat-reference-v1', 'model_id': lock['model_id'],
               'revision': lock['revision'], 'reference_source': identity,
               'acceptance_sha256': sha(LLM/'config/chat-acceptance-v1.json'), 'profiles': {}}
    for profile in ('fp32', 'mixed'):
        directory = ROOT / profile
        manifest = json.loads((directory/'model.json').read_text())
        model = exported_model(SOURCE, directory)
        cases = run_cases(model, tokenizer)
        quality = []
        # 原模型历史上的teacher-forcing专门衡量量化损失，不能把两条自由
        # 生成分叉后的不同历史误当同一数学输入比较。
        for base in original[:4]:
            history = list(base['tokens'])
            for token, expected in zip(base['generated'], base['logits']):
                got = logits(model, history); quality.append(metrics(got, expected));history.append(token)
        cosine = float(np.mean([r['cosine'] for r in quality]))
        top5 = float(np.mean([r['top5_overlap'] for r in quality]))
        print('6_CPU_QUALITY', profile, cosine, top5, flush=True)
        if profile == 'fp32':
            for a, b in zip(original, cases):
                assert a['tokens'] == b['tokens'] and a['generated'] == b['generated']
                for x,y in zip(a['logits'], b['logits']):
                    assert np.allclose(x,y,atol=0.01,rtol=0.001)
        else:
            assert cosine >= SPEC['quality']['cosine_min'] and top5 >= SPEC['quality']['mean_top5_min']
        save_fixture(directory/'reference.bin', manifest['metadata_sha256'], cases)
        records = [{k:v for k,v in c.items() if k != 'logits'} for c in cases]
        summary['profiles'][profile] = {'quality_cosine_mean': cosine, 'quality_top5_mean': top5, 'cases': records}
        # prefix维持既有16容量契约：真实尺寸但前1/2/4层，明确不冒充完整模型。
        all_layers = model.model.layers
        for count in (1,2,4):
            model.model.layers = torch.nn.ModuleList(list(all_layers[:count]))
            probe = SPEC['long_prefill_tokens'][:8]
            row = logits(model, probe)
            prefix = [{'tokens': probe, 'generated': [int(np.argmax(row))], 'logits': [row]}]
            save_fixture(directory/f'prefix-{count}.bin', manifest['metadata_sha256'], prefix, count)
        model.model.layers = all_layers
        del model;gc.collect()
        (directory/'reference.json').write_text(json.dumps(summary['profiles'][profile],ensure_ascii=False,indent=2)+'\n')
        # 产品只需tokenizer及身份文件，参考实现不复制进guest。
        for name in ('config.json','generation_config.json','tokenizer.json','tokenizer_config.json','merges.txt','vocab.json','LICENSE'):
            shutil.copyfile(SOURCE/name, directory/name)
        files = {p.name: {'bytes': p.stat().st_size, 'sha256': sha(p)} for p in sorted(directory.iterdir()) if p.is_file() and p.name not in ('chat-model.json','chat-model.bin')}
        chat = {'format':'gpgpu-chat-model-v1','model_id':lock['model_id'],'revision':lock['revision'],
                'context':256,'vocab':151936,'stop_ids':SPEC['stop_ids'],'metadata_sha256':manifest['metadata_sha256'],
                'chat_template_sha256':hashlib.sha256(tokenizer.chat_template.encode()).hexdigest(),
                'precision':profile,'files':files,'reference_source':identity,'source_files':source_files,
                'source_lock_sha256':sha(LOCK),'acceptance_sha256':summary['acceptance_sha256']}
        raw=(json.dumps(chat,ensure_ascii=False,indent=2)+'\n').encode();(directory/'chat-model.json').write_bytes(raw)
        boot=(b'GCHATM1\0'+struct.pack('<6I',1,256,151936,2,*SPEC['stop_ids'])+hashlib.sha256(raw).digest()+
              bytes.fromhex(manifest['metadata_sha256'])+bytes.fromhex(files['model.gpq']['sha256']))
        assert len(boot)==128;(directory/'chat-model.bin').write_bytes(boot)
    (ROOT/'reference-summary.json').write_text(json.dumps(summary,ensure_ascii=False,indent=2)+'\n')
    registry={}
    for profile in ('fp32','mixed'):
        d=ROOT/profile;m=json.loads((d/'model.json').read_text())
        registry[profile]={'manifest_sha256':sha(d/'chat-model.json'),'boot_sha256':sha(d/'chat-model.bin'),
            'container_sha256':m['container']['sha256'],'metadata_sha256':m['metadata_sha256'],
            'int4_count':len((m.get('precision_selection') or {}).get('int4_tensors',[]))}
    # 信任锚已经随实现冻结，重建工具只能核对，不能把改变的资产重新
    # 自签为“可信”。精度/参考版本改变需要单独审核新版锁与失败证据。
    expected=json.loads((LLM/'config/chat-model-assets-v1.json').read_text())
    actual={'format':'gpgpu-chat-assets-lock-v1','revision':lock['revision'],'profiles':registry}
    if actual!=expected:raise ValueError('重建资产与冻结索引不同；不得自动改写信任锚')
    print('6A_REFERENCE=PASS', flush=True)


if __name__ == '__main__':
    main()
