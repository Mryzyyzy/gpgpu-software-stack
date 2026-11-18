/* SPDX-License-Identifier: MIT */
/* 编入真实bind_one，只替换ioctl/poll/close的内核边界。验证“准入拒绝”与
 * “已接受后错误完成”的差别；guest测试另验证真实scheduler超时与回收。 */
#define ioctl bind_test_ioctl
#define poll bind_test_poll
#define close bind_test_close
#include "../gpgpu_runtime.c"
#undef ioctl
#undef poll
#undef close
#ifdef NDEBUG
#error "本测试必须保留assert，不能用NDEBUG绕过门禁"
#endif
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
static int fault_errno, reject;
static unsigned accepted;
int bind_test_poll(struct pollfd *p,nfds_t n,int ms)
{ (void)p;(void)ms;assert(n==1);return 1; }
int bind_test_close(int fd) { (void)fd;return 0; }
int bind_test_ioctl(int fd,unsigned long request,...)
{
    (void)fd;va_list ap;va_start(ap,request);void *arg=va_arg(ap,void *);va_end(ap);
    switch(request){
    case DRM_IOCTL_SYNCOBJ_CREATE:((struct drm_syncobj_create *)arg)->handle=1;return 0;
    case DRM_IOCTL_SYNCOBJ_DESTROY:return 0;
    case DRM_IOCTL_GPGPU_VM_BIND:
        if(reject){errno=ENOMEM;return -1;}accepted++;return 0;
    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD:((struct drm_syncobj_handle *)arg)->fd=7;return 0;
    case SYNC_IOC_FILE_INFO:{struct sync_file_info *a=arg;
        ((struct sync_fence_info *)(uintptr_t)a->sync_fence_info)->status=-fault_errno;a->num_fences=1;return 0;}
    default:assert(!"出现未经审查的新边界调用");return -1;
    }
}
int main(void)
{
    const int errors[]={0,ENOMEM,EIO,ETIMEDOUT};
    for(unsigned unmap=0;unmap<2;unmap++)for(unsigned i=0;i<4;i++){
        gpgpu_device d={0};gpgpu_buffer b={.dev=&d,.va=0x80000000,.rounded=4096,.handle=1};
        reject=i==1;fault_errno=errors[i];accepted=0;
        gpgpu_status s=bind_one(&b,unmap);
        assert(s==(i==0?GPGPU_STATUS_OK:i==1?GPGPU_STATUS_NO_MEMORY:i==2?GPGPU_STATUS_DEVICE_LOST:GPGPU_STATUS_TIMEOUT));
        assert(d.lost==(i>=2));assert(accepted==(i!=1));
        if(d.lost){assert(bind_one(&b,unmap)==GPGPU_STATUS_DEVICE_LOST);assert(accepted==1);}
    }
    puts("RUNTIME_BIND_FAILURE=PASS cases=8 preaccept_rollback=1 accepted_error_lost=1");return 0;
}
