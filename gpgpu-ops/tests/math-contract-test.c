/* SPDX-License-Identifier: MIT */
/* 算术边界只作host前置检查；GPUVM/执行/恢复由独立设备与guest测试覆盖。 */
#include <assert.h>
#include <stdio.h>
#include "../../include/compute/gpgpu_kernel_abi.h"
int main(void)
{
    uint8_t blob[4096],args[64]={0};
    for(unsigned id=2;id<=13;id++) {
        if(id!=2 && id!=3 && id!=13) {unsigned n=gpgpu_kernel_package(id,blob);assert(n && !gpgpu_kernel_validate(blob,n));continue;}
        unsigned bytes=gpgpu_kernel_package(id,blob);
        assert(bytes<=4096 && !gpgpu_kernel_validate(blob,bytes));
        blob[bytes-4]^=1;assert(gpgpu_kernel_validate(blob,bytes)==GPGPU_CONTRACT_BODY);
        for(unsigned i=0;i<3;i++)gpgpu_kernel_put64(args+i*8,0x10000+i*0x100000);
        gpgpu_kernel_put64(args+24,37);gpgpu_kernel_put64(args+32,id==13?0:1);gpgpu_kernel_put64(args+40,id==13?0:7);
        assert(!gpgpu_kernel_validate_math_args(id,args));
        /* 无穷尺寸、64位地址高部、地址末端溢出、输出别名、reserved均拒绝。 */
        gpgpu_kernel_put64(args+24,UINT64_MAX);assert(gpgpu_kernel_validate_math_args(id,args));
        gpgpu_kernel_put64(args+24,37);gpgpu_kernel_put64(args,UINT64_C(0x100000000));assert(gpgpu_kernel_validate_math_args(id,args));
        gpgpu_kernel_put64(args,0xfffffffc);assert(gpgpu_kernel_validate_math_args(id,args));
        gpgpu_kernel_put64(args,0x210000);assert(gpgpu_kernel_validate_math_args(id,args));
        gpgpu_kernel_put64(args,0x10000);gpgpu_kernel_put64(args+56,1);assert(gpgpu_kernel_validate_math_args(id,args));
        gpgpu_kernel_put64(args+56,0);
    }
    puts("5A23_CONTRACT=PASS");return 0;
}
