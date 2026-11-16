#!/usr/bin/env python3
"""host ABI/codec门禁：独立Python枚举生成预期，调用实际C实现比较。
这不代替guest算子测试；它定位编码/RNE/尾组/容量及内存计划错误。
"""
import ctypes as C, math, pathlib, struct, subprocess
from stream_vectors import encode,decode,quantize
OPS=pathlib.Path(__file__).resolve().parents[1]
subprocess.run(['cc','-shared','-fPIC','-O2',str(OPS/'quantize.c'),'-lm','-o',str(OPS/'build/quantize.so')],check=True)
lib=C.CDLL(str(OPS/'build/quantize.so'))
lib.gpgpuEncodeOne.argtypes=[C.c_uint,C.c_float,C.POINTER(C.c_ushort)]
lib.gpgpuDecodeOne.argtypes=[C.c_uint,C.c_ushort,C.POINTER(C.c_float)]
lib.gpgpuQuantizeRows.argtypes=[C.c_uint,C.c_void_p,C.c_uint,C.c_uint,C.c_void_p,C.c_size_t,C.c_void_p,C.c_size_t]
checks=0
# 手写的已知字节锚点，避免formula与生产实现一起漂移。
known={2:[(1,0x3f80),(-2,0xc000)],3:[(1,0x38),(448,0x7e)],
       4:[(1,0x3c),(57344,0x7b)],5:[(1,2),(6,7)],6:[(-7,9),(7,7)]}
for fmt,items in known.items():
    for x,code in items:
        got=C.c_ushort();assert lib.gpgpuEncodeOne(fmt,x,C.byref(got))==0 and got.value==code
# 对称INT4 -1/1/-7/7与末尾0：低nibble先存，独立行补0。
src=(C.c_float*5)(1,-1,7,-7,0);dst=C.create_string_buffer(3);scale=(C.c_float*1)()
assert lib.gpgpuQuantizeRows(6,src,1,5,dst,3,scale,4)==0
assert dst.raw==bytes.fromhex('f19700') and scale[0]==1
# 生产接口不得偷偷改变调用线程的舍入方式；FE_DOWNWARD拒绝，随后恢复。
libm=C.CDLL('libm.so.6');original=libm.fegetround()
assert libm.fesetround(0x400)==0
got=C.c_ushort();assert lib.gpgpuEncodeOne(2,1,C.byref(got))==1
assert libm.fegetround()==0x400 and libm.fesetround(original)==0

for fmt in range(2,7):
    # exhaustive low-precision decode；BF16也遍历全部65536编码，包含NaN/Inf。
    for code in range(65536 if fmt==2 else 16 if fmt>=5 else 256):
        result=C.c_float();rc=lib.gpgpuDecodeOne(fmt,code,C.byref(result))
        if fmt==6 and code==8:assert rc==1;continue
        assert rc==0
        want=decode(fmt,code)
        assert (math.isnan(want) and math.isnan(result.value)) or struct.pack('<f',want)==struct.pack('<f',result.value),(fmt,code,want,result.value)
        checks+=1
    values=[0.0,-0.0,1.0,-1.0,1e-40,1e30,math.inf,-math.inf,math.nan]
    if fmt>=3:
        maximum={3:126,4:123,5:7,6:7}[fmt]
        values += [decode(fmt,c) for c in range(maximum+1)]
        values += [(decode(fmt,c)+decode(fmt,c+1))/2 for c in range(maximum)]
        values += [-x for x in values.copy()]
    for x in values:
        got=C.c_ushort();rc=lib.gpgpuEncodeOne(fmt,x,C.byref(got))
        if (fmt==5 and math.isnan(x)) or (fmt==6 and not math.isfinite(x)):assert rc==1;continue
        assert rc==0 and got.value==encode(fmt,x),(fmt,x,rc,got.value,encode(fmt,x));checks+=1
for fmt in range(1,7):
    n,k=3,35;source=[0.0 if i<32 else ((i%23)-11)*0.125 for i in range(n*k)]
    want,scales=quantize(fmt,source,n,k);src=(C.c_float*len(source))(*source)
    dst=C.create_string_buffer(len(want));ss=(C.c_float*max(1,len(scales)))()
    assert lib.gpgpuQuantizeRows(fmt,src,n,k,dst,len(want),ss,len(scales)*4)==0
    assert dst.raw==want and list(ss)[:len(scales)]==scales,fmt
    assert lib.gpgpuQuantizeRows(fmt,src,n,k,dst,len(want)-1,ss,len(scales)*4)==1
# 容量、NaN资产、别名失败不能部分改写输出。
src=(C.c_float*3)(1,2,3);dst=C.create_string_buffer(b'\xa5'*8,8)
assert lib.gpgpuQuantizeRows(2,src,1,3,dst,5,None,0)==1 and dst.raw==b'\xa5'*8
assert lib.gpgpuQuantizeRows(2,src,1,3,src,6,None,0)==1
src[1]=math.nan
assert lib.gpgpuQuantizeRows(2,src,1,3,dst,8,None,0)==1 and dst.raw==b'\xa5'*8
print('5A56_CODEC=PASS',checks)

