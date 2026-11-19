// SPDX-License-Identifier: MIT
/* 调用真实runtime，只模拟内核边界。重点是缓存所有权而非GPU数学：
 * 两个在途job的参数不能串写，未完成/失败/LOST的页不能进入空闲池。
 * 真正的GPU数值、页表与资源清理由独立guest测试再覆盖。 */
#define ioctl cache_ioctl
#define mmap cache_mmap
#define munmap cache_munmap
#define poll cache_poll
#define close cache_close
#include "../gpgpu_runtime.c"
#undef ioctl
#undef mmap
#undef munmap
#undef poll
#undef close
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>

static uint64_t pages[32][512];
static unsigned creates, unmaps, submits, preps, finis;
static bool timeout_poll, fail_submit, fail_export;
static int leaf_status = 1;
static uint64_t expected, submitted_va[32];
void *cache_mmap(void *p,size_t n,int prot,int flags,int fd,off_t off)
{
    (void)p;(void)prot;(void)flags;(void)fd;
    assert(n==4096&&off>0&&off/4096<32);
    memset(pages[off/4096],0,4096);return pages[off/4096];
}
int cache_munmap(void *p,size_t n){assert(p&&n==4096);unmaps++;return 0;}
int cache_close(int fd){(void)fd;return 0;}
int cache_poll(struct pollfd *p,nfds_t n,int ms)
{(void)p;(void)ms;assert(n==1);return timeout_poll?0:1;}
int cache_ioctl(int fd,unsigned long request,...)
{
    (void)fd;va_list ap;va_start(ap,request);void *p=va_arg(ap,void *);va_end(ap);
    switch(request){
    case DRM_IOCTL_GPGPU_BO_CREATE:{struct drm_gpgpu_bo_create *a=p;
        assert(a->domain==GPGPU_ACCEL_DOMAIN_SYSTEM&&a->bytes==4096);
        a->handle=++creates;assert(creates<32);return 0;}
    case DRM_IOCTL_GPGPU_BO_MMAP_OFFSET:{struct drm_gpgpu_bo_mmap_offset *a=p;a->offset=a->handle*4096;return 0;}
    case DRM_IOCTL_SYNCOBJ_CREATE:((struct drm_syncobj_create *)p)->handle=1;return 0;
    case DRM_IOCTL_GPGPU_VM_BIND:return 0;
    case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD:
        if(fail_export&&submits){errno=EMFILE;return -1;}
        ((struct drm_syncobj_handle *)p)->fd=10;return 0;
    case SYNC_IOC_FILE_INFO:{struct sync_file_info *a=p;
        ((struct sync_fence_info *)(uintptr_t)a->sync_fence_info)->status=leaf_status;
        a->num_fences=1;return 0;}
    case DRM_IOCTL_GPGPU_CPU_PREP:preps++;return 0;
    case DRM_IOCTL_GPGPU_CPU_FINI:finis++;return 0;
    case DRM_IOCTL_GPGPU_SUBMIT:{struct drm_gpgpu_submit *a=p;
        /* 参数GPUVA在runtime的有序buffer表中；找到实际映射，核对CPU值
         * 与binding重定位，而不是让测试自己构造一份“等价参数”。 */
        extern gpgpu_device *active_device;
        gpgpu_buffer *b=active_device->buffers;
        while(b&&b->va!=a->args_gpuva)b=b->next;
        assert(b&&preps==finis&&le64toh(((uint64_t *)b->map)[1])==expected);
        assert(le64toh(((uint64_t *)b->map)[0])==0x90000080);
        if(fail_submit){errno=ENOMEM;return -1;}
        submitted_va[submits++]=a->args_gpuva;return 0;}
    case DRM_IOCTL_SYNCOBJ_DESTROY:case DRM_IOCTL_GEM_CLOSE:return 0;
    default:assert(!"缓存不能额外COPY或绕过已知协议");return -1;
    }
}
gpgpu_device *active_device;
int main(void)
{
    /* 首轮无缓存与第二轮单槽缓存使用同一个真实提交函数。创建次数是
     * 可断言的机制收益；本测试不把mock耗时宣称为真实性能加速。 */
    for(unsigned policy=0;policy<2;policy++){
        gpgpu_device d={0};pthread_mutex_init(&d.lock,NULL);d.tail=&d.jobs;active_device=&d;
        gpgpu_buffer code={.dev=&d,.size=4,.va=0x80000000},data={.dev=&d,.size=4096,.va=0x90000000};
        gpgpu_launch_info info={.kernel=&code,.grid={1,1,1},.block={1,1,1},
            .address_arg_mask=1,.arg_bindings={{&data,128}}};
        uint64_t values[8]={0};gpgpu_job a,b;
        creates=unmaps=submits=preps=finis=0;
        assert(gpgpuSetLaunchCache(NULL,1)==GPGPU_STATUS_INVALID);
        assert(gpgpuSetLaunchCache(&d,9)==GPGPU_STATUS_INVALID);
        assert(gpgpuSetLaunchCache(&d,policy)==GPGPU_STATUS_OK);
        /* 同时在途的两个快照必须占不同GPUVA。host数组之后修改不影响它们。 */
        values[1]=expected=11;assert(!gpgpuLaunchValues(&d,&info,values,&a));
        values[1]=expected=22;assert(!gpgpuLaunchValues(&d,&info,values,&b));
        assert(submitted_va[0]!=submitted_va[1]);
        assert(gpgpuSetLaunchCache(&d,0)==GPGPU_STATUS_BUSY);
        timeout_poll=true;
        assert(gpgpuWait(&d,a,0)==GPGPU_STATUS_TIMEOUT&&!d.launch_cache_count&&!unmaps);
        timeout_poll=false;
        assert(!gpgpuWait(&d,b,UINT64_MAX)); /* 逆序Wait也收尾前面的a，但保留其完成记录。 */
        assert(d.launch_cache_count==policy&&creates==2);
        assert(gpgpuSetLaunchCache(&d,0)==GPGPU_STATUS_BUSY);
        assert(!gpgpuWait(&d,a,UINT64_MAX));
        for(unsigned i=0;i<4;i++){
            values[1]=expected=100+i;assert(!gpgpuLaunchValues(&d,&info,values,&a));
            memset(values,0,sizeof(values));assert(!gpgpuWait(&d,a,UINT64_MAX));
        }
        assert(creates==(policy?2U:6U));
        /* 准入前ENOMEM不可毒化device，但本次页仍保守销毁，避免半完成的
         * CPU所有权或失败快照进入池。后续成功提交仍可继续。 */
        fail_submit=true;values[1]=expected=77;
        assert(gpgpuLaunchValues(&d,&info,values,&a)==GPGPU_STATUS_NO_MEMORY&&!d.lost);
        fail_submit=false;
        assert(!gpgpuLaunchValues(&d,&info,values,&a));
        leaf_status=-EIO;
        assert(gpgpuWait(&d,a,UINT64_MAX)==GPGPU_STATUS_DEVICE_LOST&&d.lost);
        assert(!d.launch_cache_count);
        assert(gpgpuLaunchValues(&d,&info,values,&a)==GPGPU_STATUS_DEVICE_LOST);
        leaf_status=1;
        assert(!d.buffers&&creates==unmaps&&d.memory.system==0);
        pthread_mutex_destroy(&d.lock);
    }
    /* 正常关闭策略必须真正UNMAP，而不是将统计清零却保留对象。 */
    gpgpu_device d={0};pthread_mutex_init(&d.lock,NULL);d.tail=&d.jobs;active_device=&d;
    gpgpu_buffer code={.dev=&d,.size=4},data={.dev=&d,.size=4096,.va=0x90000000};
    gpgpu_launch_info info={.kernel=&code,.address_arg_mask=1,.arg_bindings={{&data,128}}};
    uint64_t values[8]={0};gpgpu_job j;expected=0;
    assert(!gpgpuSetLaunchCache(&d,1));assert(!gpgpuLaunchValues(&d,&info,values,&j));
    assert(!gpgpuWait(&d,j,UINT64_MAX)&&d.memory.system==4096);
    assert(!gpgpuSetLaunchCache(&d,0)&&!d.buffers&&!d.memory.system);
    /* 导出fd耗尽发生在SUBMIT已接受之后，不能归还缓存或继续提交。 */
    assert(!gpgpuSetLaunchCache(&d,1));fail_export=true;
    /* 先保留新MAP的导出成功，随后只让COMPUTE导出失败。 */
    submits=0;
    assert(gpgpuLaunchValues(&d,&info,values,&j)==GPGPU_STATUS_IO&&d.lost);
    assert(!d.launch_cache_count&&!d.buffers);
    pthread_mutex_destroy(&d.lock);
    puts("launch cache：在途隔离/超时/逆序Wait/复用/容量/清空/ENOMEM/错误fence/EMFILE PASS");
    return 0;
}
