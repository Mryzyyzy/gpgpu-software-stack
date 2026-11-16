/* SPDX-License-Identifier: MIT */
/* 使用真正runtime范围/别名实现，仅替换能力查询ioctl。覆盖两view别名、
 * BO逻辑尾部、超大offset和LOST；不是用mock再写一遍范围判断。 */
#define ioctl range_mock_ioctl
#include "../../gpgpu-runtime/gpgpu_runtime.c"
#undef ioctl
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
static int failure,calls;
int range_mock_ioctl(int fd,unsigned long op,...)
{
    assert(fd==17&&op==DRM_IOCTL_GPGPU_COMPUTE_INFO);calls++;
    if(failure){errno=failure;return -1;}
    va_list ap;va_start(ap,op);struct drm_gpgpu_compute_info *p=va_arg(ap,void *);va_end(ap);
    assert(p->size==56&&p->version==1&&!p->reserved);
    p->kernel_abi=0x10000;p->backend=2;p->builtin_mask=0x1fff;p->fast_mask=0x1ffe;
    return 0;
}
int main(void)
{
    gpgpu_device d={.fd=17},other={0};assert(!pthread_mutex_init(&d.lock,NULL));
    gpgpu_buffer a={.dev=&d,.handle=7,.size=128,.rounded=4096},b={.dev=&d,.handle=7,.size=128,.storage_offset=64};
    assert(gpgpuCheckBufferRange(&d,&a,128,1)==GPGPU_STATUS_INVALID);
    assert(gpgpuCheckBufferRange(&d,&a,SIZE_MAX,1)==GPGPU_STATUS_INVALID);
    assert(gpgpuCheckBufferRange(&d,&a,64,64)==GPGPU_STATUS_OK);
    assert(gpgpuCheckBufferDisjoint(&d,&a,0,64,&b,0,64)==GPGPU_STATUS_OK);
    assert(gpgpuCheckBufferDisjoint(&d,&a,32,64,&b,0,64)==GPGPU_STATUS_INVALID);
    b.dev=&other;assert(gpgpuCheckBufferRange(&d,&b,0,1)==GPGPU_STATUS_INVALID);b.dev=&d;
    /* 统计重置不能越过在途job；失败保持调用方输出不变。 */
    gpgpu_memory_stats memory={0};d.memory.vram=4096;d.memory.peak_vram=8192;
    assert(gpgpuGetMemoryStats(&d,&memory,0)==GPGPU_STATUS_OK&&memory.peak_vram==8192);
    struct pending pending={0};d.jobs=&pending;
    assert(gpgpuGetMemoryStats(&d,&memory,1)==GPGPU_STATUS_BUSY&&memory.peak_vram==8192);
    d.jobs=NULL;
    assert(gpgpuGetMemoryStats(&d,&memory,1)==GPGPU_STATUS_OK&&memory.peak_vram==4096);
    gpgpu_compute_info info={0};assert(gpgpuGetComputeInfo(&d,&info)==GPGPU_STATUS_OK&&info.backend==2);
    gpgpu_compute_info saved=info;failure=EOPNOTSUPP;
    assert(gpgpuGetComputeInfo(&d,&info)==GPGPU_STATUS_INVALID&&!memcmp(&info,&saved,sizeof(info)));
    failure=EIO;assert(gpgpuGetComputeInfo(&d,&info)==GPGPU_STATUS_DEVICE_LOST&&d.lost);
    assert(gpgpuGetMemoryStats(&d,&memory,0)==GPGPU_STATUS_DEVICE_LOST);
    gpgpu_memory_limits limits;assert(gpgpuGetMemoryLimits(&d,&limits)==GPGPU_STATUS_DEVICE_LOST);
    int before=calls;
    assert(gpgpuGetComputeInfo(&d,&info)==GPGPU_STATUS_DEVICE_LOST&&calls==before);
    assert(gpgpuCheckBufferRange(&d,&a,0,1)==GPGPU_STATUS_DEVICE_LOST);
    assert(gpgpuCheckBufferDisjoint(&d,&a,0,1,&b,0,1)==GPGPU_STATUS_DEVICE_LOST);
    pthread_mutex_destroy(&d.lock);puts("5A4_RUNTIME_RANGE=PASS");return 0;
}
