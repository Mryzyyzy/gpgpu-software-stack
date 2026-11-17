/* SPDX-License-Identifier: MIT */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "include/gpgpu_stream.h"
/* code/args上传后等原COPY完成，不能用MMIO读回替代任务依赖。 */
static gpgpu_status upload(gpgpu_device *d,gpgpu_buffer *b,const void *p,size_t n)
{
    gpgpu_job job;
    gpgpu_status status=gpgpuMemcpyH2D(b,0,p,n,&job);
    return status==GPGPU_STATUS_OK?gpgpuWait(d,job,UINT64_MAX):status;
}
/* 共同验证在分配/提交前执行。地址不接受host指针，由runtime重定位。
 * 把验证与session生命周期分开，同步旧接口和双缓冲共用同一套规则。 */
static gpgpu_status validate(gpgpu_device *d,uint32_t id, const gpgpu_operator_params *params,
    uint8_t args[64],uint32_t *address_mask)
{
    uint64_t sizes[8]= {
        0
    };
    uint32_t addresses=0,writes=0;
    memset(args,0,64);
    gpgpu_status status;
    if (!d||!params||params->flags||id<2||id>GPGPU_KERNEL_ARGMAX_MERGE)return GPGPU_STATUS_INVALID;
    /* 在库构造的参数块中地址先留空；layout只读取标量和返回范围。
     * 不暴露runtime GPUVA，也不把Native结构直接memcpy到设备。 */
    for (unsigned i=0;i<7;i++)gpgpu_kernel_put64(args+i*8,params->scalar[i]);
    if (id>=14) {
        if (gpgpu_stream_layout(id,args,sizes,&addresses,&writes))return GPGPU_STATUS_INVALID;
    } else if (id>=4&&id<=12) {
        if (gpgpu_operator_layout(id,args,sizes,&addresses,&writes))return GPGPU_STATUS_INVALID;
    } else {
        /* 旧FP32矩阵/vector schema保留。假地址只用于共同的算术校验，
         * 真正数据地址由runtime稍后按本file BO重定位。 */
        uint8_t check[64];
        memcpy(check,args,64);
        for (unsigned i=0;i<3;i++)gpgpu_kernel_put64(check+i*8,(uint64_t)(i+1)*0x10000000U);
        if (gpgpu_kernel_validate_math_args(id,check))return GPGPU_STATUS_INVALID;
        uint64_t m=params->scalar[3],n=params->scalar[4],k=params->scalar[5];
        sizes[0]=id==13?m*4:m*k*4;
        sizes[1]=id==13?m*4:k*n*4;
        sizes[2]=id==13?m*4:m*n*4;
        addresses=7;
        writes=4;
    }
    /* 数字地址范围检查不足以发现两个view映射同一BO。让runtime用
     * handle+storage_offset检查实际区间；只读输入相互重叠可以保留。 */
    for (unsigned i=0;i<7;i++) {
        if (addresses&(1U<<i)) {
            if (params->scalar[i]||(params->binding[i].offset&3))return GPGPU_STATUS_INVALID;
            status=gpgpuCheckBufferRange(d,params->binding[i].buffer,params->binding[i].offset,sizes[i]);
            if (status!=GPGPU_STATUS_OK)return status;
        } else if (params->binding[i].buffer||params->binding[i].offset)return GPGPU_STATUS_INVALID;
        for (unsigned j=0;j<i;j++)if (sizes[i]&&sizes[j]&&((writes>>i&1U)||(writes>>j&1U))) {
            status=gpgpuCheckBufferDisjoint(d,params->binding[i].buffer,params->binding[i].offset,sizes[i],
                params->binding[j].buffer,params->binding[j].offset,sizes[j]);
            if (status!=GPGPU_STATUS_OK)return status;
        }
    }
    *address_mask=addresses;
    return GPGPU_STATUS_OK;
}
/* 每个session拥有固定code/args/stack和至多一个原runtime job。
 * 调用方负责串行使用一个session；设备并发由原file队列/fence约束。 */
struct gpgpu_operator_session {
    gpgpu_device *device;
    uint32_t id;
    gpgpu_buffer *code,*parameters,*stack;
    gpgpu_job job;
    int pending, direct_args; /* 策略只影响参数准备，不改变正式包或GPU数学。 */
};
gpgpu_status gpgpuOperatorOpen(gpgpu_device *d,uint32_t id,gpgpu_operator_session **out)
{
    if (!d||!out||id<2||id>GPGPU_KERNEL_ARGMAX_MERGE)return GPGPU_STATUS_INVALID;
    *out=NULL;
    gpgpu_compute_info info;
    gpgpu_status status=gpgpuGetComputeInfo(d,&info);
    if (status!=GPGPU_STATUS_OK)return status;
    if (info.kernel_abi!=0x10000U||!(info.builtin_mask&(UINT64_C(1)<<(id-1))))return GPGPU_STATUS_INVALID;
    uint8_t package[GPGPU_KERNEL_MAX_PACKAGE_BYTES];
    uint32_t length=gpgpu_kernel_package(id,package);
    if (!length||length>info.package_limit)return GPGPU_STATUS_INVALID;
    gpgpu_operator_session *s=calloc(1,sizeof(*s));
    if (!s)return GPGPU_STATUS_NO_MEMORY;
    s->device=d;
    s->id=id;
    status=gpgpuMalloc(d,4096,&s->code);
    if (status!=GPGPU_STATUS_OK)goto fail;
    status=gpgpuMalloc(d,4096,&s->parameters);
    if (status!=GPGPU_STATUS_OK)goto fail;
    /* 栈顶位于BO内offset4096，下面4KiB向下增长，不能绑定一过尾地址。 */
    if ((id>=4&&id<=12)||id>=14) {
        status=gpgpuMalloc(d,8192,&s->stack);
        if (status!=GPGPU_STATUS_OK)goto fail;
    }
    status=upload(d,s->code,package,length);
    if (status!=GPGPU_STATUS_OK)goto fail;
    *out=s;
    return GPGPU_STATUS_OK;
    fail: gpgpuFree(s->stack);
    gpgpuFree(s->parameters);
    gpgpuFree(s->code);
    free(s);
    return status;
}
gpgpu_status gpgpuOperatorEnqueue(gpgpu_operator_session *s,const gpgpu_operator_params *p)
{
    if (!s)return GPGPU_STATUS_INVALID;
    if (s->pending)return GPGPU_STATUS_BUSY;
    uint8_t args[64];
    uint32_t addresses;
    gpgpu_status r=validate(s->device,s->id,p,args,&addresses);
    if (r!=GPGPU_STATUS_OK)return r;
    if (!s->direct_args) {
        r=upload(s->device,s->parameters,args,64);
        if (r!=GPGPU_STATUS_OK)return r;
    }
    gpgpu_launch_info launch= {
        .kernel=s->code,.args=s->parameters,.args_size=64, .grid= {
            1,1,1
        },.block= {
            1,1,1
        },.max_cycles=1000000,.address_arg_mask=addresses
    };
    for (unsigned i=0;i<7;i++)launch.arg_bindings[i]=p->binding[i];
    if (s->stack)launch.arg_bindings[7]=(gpgpu_arg_binding) {
        s->stack,4096
    };
    if (s->direct_args) {
        uint64_t values[8];
        for (unsigned i=0;i<8;i++) values[i]=gpgpu_kernel_le64(args+i*8);
        launch.args=NULL; launch.args_size=0;
        r=gpgpuLaunchValues(s->device,&launch,values,&s->job);
    } else r=gpgpuLaunchKernel(s->device,&launch,&s->job);
    if (r==GPGPU_STATUS_OK)s->pending=1;
    return r;
}
/* 不在pending时切策略，防止用新参数覆盖旧消费者。每个session仍独占job。 */
gpgpu_status gpgpuOperatorDirectArgs(gpgpu_operator_session *s,int enabled)
{
    if (!s || (enabled!=0 && enabled!=1)) return GPGPU_STATUS_INVALID;
    if (s->pending) return GPGPU_STATUS_BUSY;
    s->direct_args=enabled;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuOperatorFinish(gpgpu_operator_session *s)
{
    if (!s)return GPGPU_STATUS_INVALID;
    if (!s->pending)return GPGPU_STATUS_OK;
    gpgpu_status r=gpgpuWait(s->device,s->job,UINT64_MAX);
    /* UINT64_MAX仍可能因设备丢失返回；不能用新fence遮盖原job错误。 */
    s->pending=0;
    return r;
}
gpgpu_status gpgpuOperatorClose(gpgpu_operator_session *s)
{
    if (!s)return GPGPU_STATUS_OK;
    gpgpu_status r=gpgpuOperatorFinish(s);
    gpgpuFree(s->stack);
    gpgpuFree(s->parameters);
    gpgpuFree(s->code);
    free(s);
    return r;
}
gpgpu_status gpgpuOperatorRun(gpgpu_device *d,uint32_t id,const gpgpu_operator_params *p)
{
    uint8_t args[64];
    uint32_t mask;
    gpgpu_status r=validate(d,id,p,args,&mask);
    if (r!=GPGPU_STATUS_OK)return r;
    gpgpu_operator_session *s=NULL;
    r=gpgpuOperatorOpen(d,id,&s);
    if (r==GPGPU_STATUS_OK)r=gpgpuOperatorEnqueue(s,p);
    gpgpu_status end=gpgpuOperatorClose(s);
    return r==GPGPU_STATUS_OK?end:r;
}
