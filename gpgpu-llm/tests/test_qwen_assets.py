#!/usr/bin/env python3
"""host完整资产门禁+真实C解析器负例。大文件用稀疏副本/局部写，避免
每个坏header拷贝2GB。这里只校验资产，不伪造任何GPU执行成功标记。"""
import argparse,hashlib,json,pathlib,struct,subprocess,sys,tempfile
ROOT=pathlib.Path(__file__).resolve().parents[1];sys.path.insert(0,str(ROOT/'tools'))
from qwen_assets import sha,verify_source

def main():
    p=argparse.ArgumentParser();p.add_argument('--assets',type=pathlib.Path,default=ROOT/'build/qwen-assets');a=p.parse_args()
    assets=a.assets;manifest=json.loads((assets/'model.json').read_text());model=assets/'model.gpq'
    frozen=json.loads((ROOT/'config/qwen2.5-0.5b-assets-v1.json').read_text())
    assert manifest['container']==frozen['container'] and manifest['tensors']==frozen['tensors'],'asset identity differs from committed manifest'
    assert model.stat().st_size==manifest['container']['bytes'] and sha(model)==manifest['container']['sha256']
    for name,entry in manifest['source_files'].items():
        if name!='model.safetensors':assert sha(assets/name)==entry['sha256'],name
    ref=json.loads((assets/'reference.json').read_text());assert len(ref['full24'])==3 and len(ref['cases'])==12
    assert ref==json.loads((ROOT/'config/qwen2.5-0.5b-reference-v1.json').read_text()),'reference identity differs from committed samples'
    calibration=json.loads((assets/'calibration.json').read_text())
    assert calibration['revision']==ref['revision'] and calibration['tolerance']==ref['tolerance']
    assert len(calibration['records'])==87 and {r['full_k'] for r in calibration['records']}=={896,4864}
    assert all(0<=r['max_budget_fraction']<=1 for r in calibration['records']),'FP64 calibration budget'
    for c in ref['cases']:assert sha(assets/c['file'])==c['sha256']
    binary=ROOT/'build/qwen-asset-test'
    for raw in (b'',b'abc',b'x'*1000003,bytes(range(256))*7):
        assert subprocess.check_output([binary,'--hash'],input=raw).decode().strip()==hashlib.sha256(raw).hexdigest()
    subprocess.run([binary,model,'4'],check=True)
    with model.open('rb') as f:header=bytearray(f.read(56320))
    data=struct.unpack_from('<Q',header,88)[0];header=header[:data]
    assert len(header)==data
    def reject(name,mutate,rehash=True,verify=False):
        buf=bytearray(header);mutate(buf)
        if rehash:buf[104:136]=bytes(32);buf[104:136]=hashlib.sha256(buf).digest()
        with tempfile.NamedTemporaryFile(dir=ROOT/'build',suffix='.bad') as bad:
            bad.truncate(model.stat().st_size);bad.seek(0);bad.write(buf);bad.flush()
            result=subprocess.run([binary,bad.name]+(['1'] if verify else []),capture_output=True)
            assert result.returncode==1,(name,result.stdout,result.stderr)
            print('5B12_BAD_ASSET',name,result.stderr.decode().strip(),'PASS')
    reject('checksum',lambda b:b.__setitem__(104,b[104]^1),False)
    reject('missing-tensor',lambda b:struct.pack_into('<I',b,24,291))
    reject('overflow-offset',lambda b:struct.pack_into('<Q',b,160+128,2**64-64))
    reject('overflow-length',lambda b:struct.pack_into('<Q',b,160+136,2**64-4))
    reject('overlap',lambda b:struct.pack_into('<Q',b,160+192+128,data))
    reject('wrong-shape',lambda b:struct.pack_into('<I',b,160+104,151935))
    reject('duplicate-name',lambda b:b.__setitem__(slice(160+192,160+192+96),b[160:160+96]))
    reject('reserved',lambda b:b.__setitem__(160+124,1))
    reject('tensor-checksum',lambda b:None,True,True)
    with tempfile.NamedTemporaryFile(dir=ROOT/'build') as bad:
        bad.write(header);bad.flush();assert subprocess.run([binary,bad.name],capture_output=True).returncode==1
    # tokenizer同长度修改必须拒绝，证明检查的是固定内容而不是文件大小。
    import shutil
    with tempfile.TemporaryDirectory(dir=ROOT/'build') as temp:
        dst=pathlib.Path(temp);src=ROOT/'build/qwen-source'
        for file in src.iterdir():
            if file.is_file(): (dst/file.name).symlink_to(file.resolve())
        t=dst/'tokenizer.json';raw=bytearray(t.read_bytes());t.unlink();raw[-2]^=1;t.write_bytes(raw)
        try:verify_source(dst)
        except ValueError as e:assert 'tokenizer.json' in str(e)
        else:raise AssertionError('wrong tokenizer accepted')
    print('5B12_ASSET_GATE=PASS malformed=10 wrong_tokenizer=1 hash_vectors=4')
if __name__=='__main__':main()
