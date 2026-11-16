#!/usr/bin/env python3
"""冻结guest独立预期：输入原始packed bytes，输出little-endian double。
含奇数行填充/尾scale，不在guest用同一codec生成自己的正确答案。
"""
import hashlib,json,pathlib,struct
from stream_vectors import cases
OPS=pathlib.Path(__file__).resolve().parents[1]
items=cases();out=bytearray(b'GPGSV1\0\0')+struct.pack('<I',len(items))
for c in items:
    slots=sorted(set(c['inputs'])|set(c['expected']))
    out+=struct.pack('<II64s7Q',c['id'],len(slots),c['name'].encode(),*c['slots'][:7])
    for i in slots:
        src=c['inputs'].get(i,b'');gold=c['expected'].get(i,[])
        out+=struct.pack('<III',i,len(src),len(gold))+src+struct.pack('<'+'d'*len(gold),*gold)
(OPS/'build/stream-vectors.bin').write_bytes(out)
(OPS/'build/stream-vectors.json').write_text(json.dumps({'seed':'0x5a560001','sha256':hashlib.sha256(out).hexdigest(),'cases':[c['name'] for c in items],'quantization_rmse':{c['name']:c['quality'] for c in items}},indent=2)+'\n')
print('5A56_VECTORS=PASS',len(items),len(out))
