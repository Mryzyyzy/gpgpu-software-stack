/* SPDX-License-Identifier: MIT */
/* host：只在真实模型对象calloc处失败一次，不触及GPU，不模拟GPU数学。
 * 和QEMU执行scratch的真实错误路径测试分开：本例证明Create的host所有权；
 * 设备层另验证g_try_new0失败经错误IRQ终态、同一QEMU reset后可继续计算。 */
#ifdef NDEBUG
#error "本测试必须保留assert，不能用NDEBUG绕过门禁"
#endif
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "../include/gpgpu_tiny_asset.h"
void *__real_calloc(size_t,size_t);
static int armed;
static unsigned failures,queries;
/* 这里只提供只读能力快照，让Create走到真实calloc；不打开设备、不
 * 声称覆盖内核QUERY。真实能力协商另由guest验证。 */
gpgpu_status __wrap_gpgpuGetComputeInfo(gpgpu_device *d,gpgpu_compute_info *out)
{ assert(d==(gpgpu_device *)1);queries++;*out=(gpgpu_compute_info){.kernel_abi=0x10000,.builtin_mask=UINT64_MAX};return GPGPU_STATUS_OK; }
void *__wrap_calloc(size_t n,size_t size)
{
    if(armed){armed=0;failures++;return NULL;}
    return __real_calloc(n,size);
}
int main(int argc,char **argv)
{
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);
    assert(!fseek(f,0,SEEK_END));long n=ftell(f);assert(n>0&&n<1048576);rewind(f);
    void *raw=malloc(n);assert(raw&&fread(raw,1,n,f)==(size_t)n);fclose(f);
    gpgpu_tiny_asset *a;assert(gpgpuTinyParse(raw,n,&a)==GPGPU_STATUS_OK);free(raw);
    /* device只用于参数非空/能力桩身份检查。若错误路径意外发ioctl，测试会
     * 立即失败而不是被假设备桩吞掉；不能把这项写成真实guest显存耗尽。 */
    gpgpu_llm_model *model=(void *)1;armed=1;
    assert(gpgpuLlmCreate((gpgpu_device *)1,&a->config,a->weights,a->nweights,&model)==GPGPU_STATUS_NO_MEMORY);
    assert(!model&&failures==1&&queries==1&&!armed);gpgpuTinyFree(a);
    puts("LLM_HOST_ALLOC_FAILURE=PASS failure_once=1 no_gpu_submission=1 out_null=1");return 0;
}
