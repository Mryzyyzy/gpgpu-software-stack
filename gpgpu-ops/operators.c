/* SPDX-License-Identifier: MIT */
#include <stdint.h>
#include <string.h>
#include "include/gpgpu_operator.h"

static gpgpu_status upload(gpgpu_device *d,gpgpu_buffer *b,const void *p,size_t n)
{
    gpgpu_job job;
    gpgpu_status status=gpgpuMemcpyH2D(b,0,p,n,&job);
    return status==GPGPU_STATUS_OK?gpgpuWait(d,job,UINT64_MAX):status;
}

gpgpu_status gpgpuOperatorRun(gpgpu_device *d,uint32_t id,const gpgpu_operator_params *params)
{
    uint64_t sizes[8]={0};uint32_t addresses=0,writes=0;
    uint8_t args[64]={0},package[GPGPU_KERNEL_MAX_PACKAGE_BYTES];
    gpgpu_buffer *code=NULL,*parameters=NULL,*stack=NULL;
    gpgpu_compute_info info;
    gpgpu_status status;
    if(!d||!params||params->flags||id<2||id>13)return GPGPU_STATUS_INVALID;
    /* 在库构造的参数块中地址先留空；layout只读取标量和返回范围。
     * 不暴露runtime GPUVA，也不把Native结构直接memcpy到设备。 */
    for(unsigned i=0;i<7;i++)gpgpu_kernel_put64(args+i*8,params->scalar[i]);
    if(id>=4&&id<=12) {
        if(gpgpu_operator_layout(id,args,sizes,&addresses,&writes))return GPGPU_STATUS_INVALID;
    } else {
        /* 旧FP32矩阵/vector schema保留。假地址只用于共同的算术校验，
         * 真正数据地址由runtime稍后按本file BO重定位。 */
        uint8_t check[64];memcpy(check,args,64);
        for(unsigned i=0;i<3;i++)gpgpu_kernel_put64(check+i*8,(uint64_t)(i+1)*0x10000000U);
        if(gpgpu_kernel_validate_math_args(id,check))return GPGPU_STATUS_INVALID;
        uint64_t m=params->scalar[3],n=params->scalar[4],k=params->scalar[5];
        sizes[0]=id==13?m*4:m*k*4;sizes[1]=id==13?m*4:k*n*4;sizes[2]=id==13?m*4:m*n*4;
        addresses=7;writes=4;
    }
    /* 数字地址范围检查不足以发现两个view映射同一BO。让runtime用
     * handle+storage_offset检查实际区间；只读输入相互重叠可以保留。 */
    for(unsigned i=0;i<7;i++) {
        if(addresses&(1U<<i)) {
            if(params->scalar[i]||(params->binding[i].offset&3))return GPGPU_STATUS_INVALID;
            status=gpgpuCheckBufferRange(d,params->binding[i].buffer,params->binding[i].offset,sizes[i]);
            if(status!=GPGPU_STATUS_OK)return status;
        } else if(params->binding[i].buffer||params->binding[i].offset)return GPGPU_STATUS_INVALID;
        for(unsigned j=0;j<i;j++)if(sizes[i]&&sizes[j]&&((writes>>i&1U)||(writes>>j&1U))) {
            status=gpgpuCheckBufferDisjoint(d,params->binding[i].buffer,params->binding[i].offset,sizes[i],
                params->binding[j].buffer,params->binding[j].offset,sizes[j]);
            if(status!=GPGPU_STATUS_OK)return status;
        }
    }
    status=gpgpuGetComputeInfo(d,&info);
    if(status!=GPGPU_STATUS_OK)return status;
    if(info.kernel_abi!=0x10000U||!(info.builtin_mask&(UINT64_C(1)<<(id-1))))return GPGPU_STATUS_INVALID;
    uint32_t length=gpgpu_kernel_package(id,package);
    if(!length||length>info.package_limit)return GPGPU_STATUS_INVALID;
    status=gpgpuMalloc(d,4096,&code);if(status!=GPGPU_STATUS_OK)goto done;
    status=gpgpuMalloc(d,4096,&parameters);if(status!=GPGPU_STATUS_OK)goto done;
    /* 分配8KiB、绑定offset=4KiB作为栈顶：绑定本身落在BO内，下面4KiB
     * 为实际向下增长栈，避免使用“BO末尾的一过尾指针”绕过重定位检查。 */
    if(addresses&(1U<<7)){status=gpgpuMalloc(d,8192,&stack);if(status!=GPGPU_STATUS_OK)goto done;}
    status=upload(d,code,package,length);if(status!=GPGPU_STATUS_OK)goto done;
    status=upload(d,parameters,args,64);if(status!=GPGPU_STATUS_OK)goto done;
    gpgpu_launch_info launch={.kernel=code,.args=parameters,.args_size=64,
        .grid={1,1,1},.block={1,1,1},.max_cycles=1000000,.address_arg_mask=addresses};
    for(unsigned i=0;i<7;i++)launch.arg_bindings[i]=params->binding[i];
    if(stack)launch.arg_bindings[7]=(gpgpu_arg_binding){stack,4096};
    gpgpu_job job;
    status=gpgpuLaunchKernel(d,&launch,&job);
    if(status==GPGPU_STATUS_OK)status=gpgpuWait(d,job,UINT64_MAX);
done:
    /* 本函数没有把内部BO交给应用，错误也必须经过相同回收路径。
     * UINT64_MAX等待沿用原runtime终态/LOST语义，不自建轮询或CPU算子。 */
    gpgpuFree(stack);gpgpuFree(parameters);gpgpuFree(code);return status;
}
