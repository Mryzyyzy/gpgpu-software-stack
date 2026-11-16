#!/usr/bin/env python3
"""导出固定格式真实guest数据集；输入FP32字节、独立reference为double。
不把Python库放进guest；bundle和hash只进build，协议与seed记录进manifest。
"""
import hashlib,json,pathlib,struct
from operator_vectors import make_cases,pack,SEED
OPS=pathlib.Path(__file__).resolve().parents[1]
out=bytearray(b'GPGOPV1\0');cases=make_cases()
out+=struct.pack('<I',len(cases))
for case in cases:
    slots=sorted(set(case['inputs'])|set(case['expected']))
    out+=struct.pack('<II64s7Q',case['id'],len(slots),case['name'].encode(),*case['slots'][:7])
    for slot in slots:
        data=case['inputs'].get(slot,[]);expected=case['expected'].get(slot,[]);kind=case['kinds'].get(slot,'f')
        out+=struct.pack('<4I',slot,2 if kind=='I' else 1,len(data),len(expected))
        out+=pack(data,kind)+struct.pack('<'+'d'*len(expected),*expected)
target=OPS/'build/operator-vectors.bin';target.write_bytes(out)
(OPS/'build/operator-vectors.json').write_text(json.dumps({'format':'GPGOPV1','seed':SEED,
    'cases':[case['name'] for case in cases],'bytes':len(out),'sha256':hashlib.sha256(out).hexdigest()},indent=2)+'\n')
print('5A4_VECTORS=PASS',len(cases),len(out))
