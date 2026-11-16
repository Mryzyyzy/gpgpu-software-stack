"""host日志门禁，与guest数值程序分开；严格检查集合/次数/实际后端。
只有末尾PASS不足以通过，缺一层/一个trace/一轮greedy都会拒绝。
"""
import re
CASES=['prefill','input-change','sequence']+[f'decode-{i}' for i in range(5)]+['weight-change']
GREEDY={1:[1]*8,2:[3]*6+[1,1],4:[3]*8}
def validate_tiny(text,layers,backend):
    assert '\n5A78_GUEST=PASS\n' in text and '\n5A78_GUEST_RESULT=0\n' in text
    assert f'5A78_BACKEND={backend}' in text
    traces=re.findall(r'^5A78_TRACE layers=(\d+) case=(\S+) tensors=(\d+) .* PASS$',text,re.M)
    assert sorted((int(l),c,int(n)) for l,c,n in traces)==sorted((l,c,3+17*l) for l in layers for c in CASES)
    for tag in ('KV','STATE','RESOURCE','ALLOC','NUMERIC_ERROR'):
        found=list(map(int,re.findall(r'^5A78_'+tag+r' layers=(\d+) .* PASS$',text,re.M)))
        assert sorted(found)==sorted(layers),(tag,found)
    greedy=re.findall(r'^5A78_GREEDY layers=(\d+) round=(\d+) tokens=([\d,]+) PASS$',text,re.M)
    assert sorted((int(l),int(r)) for l,r,_ in greedy)==sorted((l,r) for l in layers for r in range(3))
    for l,_,tokens in greedy:assert list(map(int,tokens.split(',')))==GREEDY[int(l)]
    benches=re.findall(r'^5A78_BENCH layers=(\d+) round=(\d+) .* dispatches=(\d+) .* PASS$',text,re.M)
    assert sorted((int(l),int(r),int(n)) for l,r,n in benches)==sorted((l,r,8*(4+20*l)) for l in layers for r in range(3))
    counts=re.search(r'^5A78_COUNTS=(0x\w+),(0x\w+)$',text,re.M);assert counts
    assert tuple(int(x,16) for x in counts.groups())==(sum(36*(4+20*l)+9 for l in layers) if backend==2 else 0,0)
