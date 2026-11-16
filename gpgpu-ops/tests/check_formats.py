#!/usr/bin/env python3
"""冻结测试格式/误差预算，拒绝未知字段；benchmark记录还没有性能结果。"""
import json,pathlib,struct
ROOT=pathlib.Path(__file__).resolve().parents[1]
c=json.loads((ROOT/'config/contract-v1.json').read_text())
v=json.loads((ROOT/'tests/add1-vector-v1.json').read_text())
assert set(v)=={'format','case_id','seed','kernel_id','schema_id','dtype','shape','layout','input_le_hex','reference_le_hex','comparison','reference'}
assert v['format']=='gpgpu-vector-v1' and v['kernel_id']==v['schema_id']==1
assert v['seed']==c['seed'] and v['dtype']=='u32' and v['shape']==[1]
assert v['layout']=='contiguous' and v['comparison']=='exact'
# 不调用C生成器或设备执行器计算期望值，避免三方共享同一个算术错误。
a=struct.unpack('<I',bytes.fromhex(v['input_le_hex']))[0]
b=struct.unpack('<I',bytes.fromhex(v['reference_le_hex']))[0]
assert b==(a+1)&0xffffffff
assert c['budgets']['package_bytes']==4096 and c['budgets']['scratch_bytes']==262144
assert c['budgets']['task_timeout_ms']==5000 and c['budgets']['gpuva_bits']==32
print('5A1_FORMATS=PASS')

# 独立Python struct编码复核C产物，不从C生成器读取字段定义来计算期望。
import hashlib
blob=(ROOT/'build/demo-add1.bin').read_bytes()
header=struct.pack('<IIHHIIIII',0x0400006f,0x4b504747,1,0,64,84,1,1,0)+bytes(32)
body=struct.pack('<5I',0x00052283,0x0002a303,0x00130313,0x0062a023,0x00100073)
assert blob==header+body and len(blob)==84
registry=json.loads((ROOT/'config/kernel-registry-v1.json').read_text())
assert [x['id'] for x in registry['entries']]==[1,2,3,13]+list(range(4,13))+list(range(14,19))
assert registry['entries'][0]['builtin'] and not registry['entries'][0]['fast']
fields=json.loads((ROOT/'config/benchmark-fields-v1.json').read_text())['required']
assert len(set(fields))==len(fields) and 'backend_actual' in fields and 'end_to_end_ns' in fields
(ROOT/'build/demo-add1-manifest.json').write_text(json.dumps({'kernel_abi':'1.0','id':1,'bytes':84,'sha256':hashlib.sha256(blob).hexdigest()},indent=2)+'\n')
print('5A1_PACKAGE_BYTES=PASS')

for item in registry['entries'][1:]:
    body=(ROOT/'build'/item['body_file']).read_bytes() if 'body_file' in item else (ROOT/'build/rv32'/('vector-add.bin' if item['id']==13 else 'gemm.bin')).read_bytes()
    header=struct.pack('<IIHHIIIII',0x0400006f,0x4b504747,1,0,64,len(body)+64,item['id'],item['schema'],0)+bytes(32)
    assert len(header+body)==item['package_bytes']
    assert hashlib.sha256(header+body).hexdigest()==item['sha256']
print('5A23_REGISTRY=PASS complete-bytes')
