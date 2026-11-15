/* SPDX-License-Identifier: MIT */
/* host单测只测协议和元数据；真正执行放到guest，不用mock冒充GPU。 */
#include <assert.h>
#include <stdio.h>
#include "../include/gpgpu_ops.h"
_Static_assert(sizeof(struct gpgpu_tensor_desc)==88,"native tensor metadata");
int main(void)
{
    uint8_t p[84],args[64]={0};uint64_t span=0;
    gpgpu_kernel_add1_package(p);
    /* 独立字节期望：不能只靠生成器和校验器共享错误彼此通过。 */
    assert(p[0]==0x6f && p[3]==0x04 && p[4]==0x47 && p[7]==0x4b);
    assert(p[16]==84 && p[64]==0x83 && p[65]==0x22 && p[66]==0x05);
    assert(gpgpu_kernel_validate(p,84)==0);
    assert(gpgpu_kernel_validate(p,63)==GPGPU_CONTRACT_SHORT);
    assert(gpgpu_kernel_validate(p,83)==GPGPU_CONTRACT_SIZE);
    p[8]=2;assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_VERSION);p[8]=1;
    p[10]=1;assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_VERSION);p[10]=0;
    p[24]=2;assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_UNKNOWN);p[24]=1;
    p[28]=1;assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_RESERVED);p[28]=0;
    p[20]=99;assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_UNKNOWN);p[20]=1;
    p[32]=1;assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_RESERVED);p[32]=0;
    gpgpu_kernel_put32(p+16,UINT32_MAX);assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_SIZE);
    gpgpu_kernel_add1_package(p);p[68]^=1;assert(gpgpu_kernel_validate(p,84)==GPGPU_CONTRACT_BODY);
    assert(gpgpu_kernel_validate_args(args)==GPGPU_CONTRACT_ADDRESS);
    gpgpu_kernel_put64(args,UINT64_C(0x90000000));assert(!gpgpu_kernel_validate_args(args));
    args[4]=1;assert(gpgpu_kernel_validate_args(args)==GPGPU_CONTRACT_ADDRESS);args[4]=0;
    args[8]=1;assert(gpgpu_kernel_validate_args(args)==GPGPU_CONTRACT_RESERVED);args[8]=0;
    gpgpu_kernel_put64(args,UINT64_C(0xfffffffc));assert(!gpgpu_kernel_validate_args(args));
    gpgpu_kernel_put64(args,UINT64_C(0xfffffffe));assert(gpgpu_kernel_validate_args(args)==GPGPU_CONTRACT_ADDRESS);
    struct gpgpu_tensor_desc t={.dtype=GPGPU_DTYPE_F32,.rank=2,.shape={3,5},.stride={20,4},.storage_bytes=60};
    assert(!gpgpuTensorSpan(&t,&span) && span==60);
    t.stride[0]=4;t.stride[1]=12;assert(!gpgpuTensorSpan(&t,&span) && span==60);
    t.storage_bytes=59;assert(gpgpuTensorSpan(&t,&span));t.storage_bytes=60;
    t.shape[0]=UINT64_MAX;assert(gpgpuTensorSpan(&t,&span));
    t=(struct gpgpu_tensor_desc){.dtype=GPGPU_DTYPE_I4,.rank=1,.shape={5},.storage_bytes=3};
    assert(!gpgpuTensorSpan(&t,&span) && span==3);t.storage_bytes=2;assert(gpgpuTensorSpan(&t,&span));
    t.shape[0]=0;assert(gpgpuTensorSpan(&t,&span));
    t=(struct gpgpu_tensor_desc){.dtype=GPGPU_DTYPE_F32,.rank=1,.shape={4},.stride={4},.storage_bytes=64};
    struct gpgpu_tensor_desc other=t;other.offset=16;
    assert(!gpgpuTensorDisjoint(&t,&other));other.offset=12;assert(gpgpuTensorDisjoint(&t,&other));
    other.offset=1;assert(gpgpuTensorSpan(&other,&span));
    puts("5A1_CONTRACT=PASS");return 0;
}
