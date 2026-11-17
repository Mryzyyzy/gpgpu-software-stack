// SPDX-License-Identifier: MIT
/* 无设备的真实runtime路径测试：只替换内核边界，不重写LaunchValues。
 * 验证独占快照、重定位、原fence清理以及接受后EMFILE的LOST语义；
 * 真实数值、DMA及资源回收另外由完整Qwen/managed guest验证。 */
#define ioctl values_ioctl
#define mmap values_mmap
#define munmap values_munmap
#define poll values_poll
#define close values_close
#include "../gpgpu_runtime.c"
#undef ioctl
#undef mmap
#undef munmap
#undef poll
#undef close
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
static uint64_t backing[512],expected[8];
static unsigned accepted,exports,prep,fini,unmapped,created;
static bool fail_export;
void *values_mmap(void *p,size_t n,int prot,int flags,int fd,off_t off)
{(void)p;(void)prot;(void)flags;(void)fd;(void)off;assert(n==4096);memset(backing,0,sizeof(backing));return backing;}
int values_munmap(void *p,size_t n){assert(p==backing&&n==4096);unmapped++;return 0;}
int values_poll(struct pollfd *p,nfds_t n,int ms){(void)p;(void)ms;assert(n==1);return 1;}
int values_close(int fd){(void)fd;return 0;}
int values_ioctl(int fd,unsigned long request,...)
{
    (void)fd;va_list ap;va_start(ap,request);void *p=va_arg(ap,void *);va_end(ap);
    switch(request){
    case DRM_IOCTL_GPGPU_BO_CREATE:{struct drm_gpgpu_bo_create *a=p;assert(a->domain==GPGPU_ACCEL_DOMAIN_SYSTEM&&a->bytes==4096);a->handle=99;created++;return 0;}
    case DRM_IOCTL_GPGPU_BO_MMAP_OFFSET:((struct drm_gpgpu_bo_mmap_offset *)p)->offset=4096;return 0;
    case DRM_IOCTL_SYNCOBJ_CREATE:((struct drm_syncobj_create *)p)->handle=1;return 0;
    case DRM_IOCTL_GPGPU_VM_BIND:return 0;
    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD:
        exports++;if(fail_export&&accepted){errno=EMFILE;return -1;}
        ((struct drm_syncobj_handle *)p)->fd=10;return 0;
    case SYNC_IOC_FILE_INFO:{struct sync_file_info *a=p;((struct sync_fence_info *)(uintptr_t)a->sync_fence_info)->status=1;a->num_fences=1;return 0;}
    case DRM_IOCTL_GPGPU_CPU_PREP:prep++;return 0;
    case DRM_IOCTL_GPGPU_CPU_FINI:fini++;return 0;
    case DRM_IOCTL_GPGPU_SUBMIT:{
        struct drm_gpgpu_submit *a=p;assert(a->size==96&&!a->reserved&&a->args_bytes==64&&!a->flags);
        assert(prep==fini&&prep);for(unsigned i=0;i<8;i++)assert(le64toh(backing[i])==expected[i]);accepted++;return 0;}
    case DRM_IOCTL_SYNCOBJ_DESTROY:case DRM_IOCTL_GEM_CLOSE:return 0;
    default:assert(!"不应发生COPY或未知ioctl");return -1;
    }
}
int main(void)
{
    for(unsigned trial=0;trial<2;trial++){
        /* kernel和被绑定BO由调用者保活；临时SYSTEM参数BO由runtime拥有。
         * 标量修改不能影响已发布快照，指针槽必须使用BO GPUVA而非CPU地址。 */
        gpgpu_device d={0};assert(!pthread_mutex_init(&d.lock,NULL));d.tail=&d.jobs;
        gpgpu_buffer code={.dev=&d,.size=4,.va=0x80000000},data={.dev=&d,.size=4096,.va=0x90000000};
        gpgpu_launch_info info={.kernel=&code,.grid={1,1,1},.block={1,1,1},.address_arg_mask=1,.arg_bindings={{&data,128}}};
        uint64_t values[8]={17,2,3,4,5,6,7,8};memcpy(expected,values,sizeof(values));expected[0]=data.va+128;
        accepted=exports=prep=fini=unmapped=created=0;fail_export=trial==1;gpgpu_job job={0};
        /* 越界指针与GPU args不可混用，在分配前拒绝。 */
        info.arg_bindings[0].offset=4096;assert(gpgpuLaunchValues(&d,&info,values,&job)==GPGPU_STATUS_INVALID&&!created);
        info.arg_bindings[0].offset=128;info.args=&data;assert(gpgpuLaunchValues(&d,&info,values,&job)==GPGPU_STATUS_INVALID&&!created);info.args=NULL;
        gpgpu_status status=gpgpuLaunchValues(&d,&info,values,&job);assert(accepted==1&&created==1&&d.profile.computes==1&&!d.profile.copies);
        if(trial){assert(status==GPGPU_STATUS_IO&&d.lost&&!d.jobs&&!d.buffers&&unmapped==1);
            assert(gpgpuLaunchValues(&d,&info,values,&job)==GPGPU_STATUS_DEVICE_LOST&&accepted==1);}
        else{assert(status==GPGPU_STATUS_OK&&!d.lost&&d.jobs&&d.jobs->temporary&&!unmapped);
            memset(values,0,sizeof(values));assert(le64toh(backing[1])==2);
            assert(gpgpuWait(&d,job,UINT64_MAX)==GPGPU_STATUS_OK&&!d.jobs&&!d.buffers&&unmapped==1);}
        pthread_mutex_destroy(&d.lock);
    }
    puts("runtime CPU值快照：重定位/独占生命周期/无COPY/接受后EMFILE隔离 PASS");return 0;
}
