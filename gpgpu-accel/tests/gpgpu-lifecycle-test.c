// SPDX-License-Identifier: MIT
/* 只在独立guest运行：会注入故障、SIGKILL子进程、解绑和重新probe设备。 */
#include "gpgpu-test.h"
#include <linux/dma-buf.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>

static const char *node, *root;
static void write_path(const char *path,const char *value)
{
    int fd=open(path,O_WRONLY|O_CLOEXEC);
    REQUIRE(fd>=0);
    REQUIRE(write(fd,value,strlen(value))==(ssize_t)strlen(value));close(fd);
}
static void control(const char *s)
{
    char path[512];snprintf(path,sizeof(path),"%s/control",root);write_path(path,s);
}
static long long stat_value(const char *name)
{
    char path[512],key[80];long long value;
    snprintf(path,sizeof(path),"%s/stats",root);
    FILE *f=fopen(path,"r");REQUIRE(f);
    while (fscanf(f,"%79s %lld",key,&value)==2)
        if (!strcmp(key,name)) { fclose(f);return value; }
    fclose(f);REQUIRE(0);return -1;
}
static void clean(void)
{
    const char *keys[]={"contexts","jobs","images","mappings","pt_bytes","system_bytes",
        "system_bos","vram_bos","vram_bytes","attachments","dma_maps"};
    for (unsigned retry=0;retry<500;retry++) {
        bool zero=true;
        for (unsigned i=0;i<sizeof(keys)/sizeof(keys[0]);i++) zero &= stat_value(keys[i])==0;
        if (zero) { REQUIRE(stat_value("submitted")==stat_value("finished"));return; }
        usleep(10000);
    }
    for (unsigned i=0;i<sizeof(keys)/sizeof(keys[0]);i++)
        fprintf(stderr,"未回收 %s=%lld\n",keys[i],stat_value(keys[i]));
    REQUIRE(0);
}
static int open_device(void)
{ int fd=open(node,O_RDWR|O_CLOEXEC);REQUIRE(fd>=0);return fd; }
static struct bo vram(int fd)
{
    struct drm_gpgpu_bo_create a={INIT(a),.bytes=4096,.domain=GPGPU_ACCEL_DOMAIN_VRAM};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_BO_CREATE,&a));
    struct drm_gpgpu_bo_mmap_offset m={INIT(m),.handle=a.handle};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_BO_MMAP_OFFSET,&m));
    void *p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,fd,m.offset);REQUIRE(p!=MAP_FAILED);
    return (struct bo){a.handle,p,4096};
}
static void bind_pair(int fd,struct bo a,struct bo b)
{
    struct drm_gpgpu_bind_op ops[]={mapping(a,0x10000,RW),mapping(b,0x20000,RW)};
    bind_wait(fd,ops,2);
}
static void state(int fd,unsigned expected)
{
    struct drm_gpgpu_context_status a={INIT(a)};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_CONTEXT_STATUS,&a));REQUIRE(a.state==expected);
}
static int export_fence(int fd,uint32_t h)
{
    struct drm_syncobj_handle a={.handle=h,.flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    REQUIRE(!ioctl(fd,DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD,&a));return a.fd;
}
static int fd_status(int fd)
{
    struct pollfd p={.fd=fd,.events=POLLIN};REQUIRE(poll(&p,1,10000)==1);
    struct sync_fence_info leaf[8];
    struct sync_file_info a={.num_fences=8,.sync_fence_info=(uintptr_t)leaf};
    REQUIRE(!ioctl(fd,SYNC_IOC_FILE_INFO,&a));
    int result=0;for(unsigned i=0;i<a.num_fences;i++)if(leaf[i].status<0)result=leaf[i].status;
    return result;
}
static void reset_semantics(void)
{
    int fd=open_device();struct bo a=create(fd,4096),b=vram(fd);
    cpu(fd,a,0);memset(a.map,0x5a,4096);cpu(fd,a,1);bind_pair(fd,a,b);
    REQUIRE(!wait_sync(fd,copy_async(fd,0x10000,0x20000,4096)));
    control("engine_reset");state(fd,GPGPU_ACCEL_CONTEXT_LOST);
    cpu(fd,b,0);REQUIRE(b.map[0]==0x5a);cpu(fd,b,1);
    control("full_reset");state(fd,GPGPU_ACCEL_CONTEXT_CONTENT_LOST);
    cpu(fd,b,0);for(unsigned i=0;i<4096;i++)REQUIRE(b.map[i]==0);cpu(fd,b,1);
    cpu(fd,a,0);REQUIRE(a.map[0]==0x5a);cpu(fd,a,1);
    destroy(fd,a);destroy(fd,b);close(fd);clean();
    puts("3F engine保留/full清零/CONTENT_LOST/旧引用回收通过");
}
static void failures(void)
{
    for(unsigned kind=0;kind<4;kind++) {
        int fd=open_device();struct bo a=create(fd,4096),b=create(fd,4096);bind_pair(fd,a,b);
        if (kind<2) {
            long long before=stat_value("pt_bytes");
            control(kind?"fail_pt 1":"fail_pt 0");
            struct drm_gpgpu_bind_op op=mapping(a,0x30000,RW);
            struct drm_gpgpu_vm_bind v={INIT(v),.ops_ptr=(uintptr_t)&op,.op_count=1};
            REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&v)==-1 && errno==ENOMEM);
            REQUIRE(stat_value("pt_bytes")==before);
            /* 注入只生效一次，原映射未损坏，后续正常batch可用。 */
            bind_wait(fd,&op,1);REQUIRE(!wait_sync(fd,copy_async(fd,0x10000,0x20000,4)));
        } else {
            control(kind==2?"inject 1":"inject 2");
            int result=wait_sync(fd,copy_async(fd,0x10000,0x20000,4));
            REQUIRE(kind==2?result==0:result==-EIO);
        }
        destroy(fd,a);destroy(fd,b);close(fd);clean();
    }
    /* max_cycles预算是真实解释器执行超时，不是仅仅不敲doorbell。 */
    int fd=open_device();struct bo code=create(fd,4096);
    cpu(fd,code,0);((uint32_t*)code.map)[0]=0x0000006f;cpu(fd,code,1);
    struct drm_gpgpu_bind_op x=mapping(code,0x10000,GPGPU_ACCEL_PERM_EXEC|GPGPU_ACCEL_PERM_READ);
    bind_wait(fd,&x,1);uint32_t h=sync_new(fd);
    struct drm_gpgpu_submit s={INIT(s),.kernel_gpuva=0x10000,.grid={1,1,1},.block={1,1,1},.max_cycles=64,.out_syncobj=h};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_SUBMIT,&s));REQUIRE(wait_sync(fd,h)==-ETIMEDOUT);
    state(fd,GPGPU_ACCEL_CONTEXT_FAULT);destroy(fd,code);close(fd);clean();
    puts("3F 页表部分分配失败回滚/丢IRQ/坏描述符/真实kernel预算超时通过");
}
static void budgets(void)
{
    int fds[64];for(unsigned i=0;i<64;i++)fds[i]=open_device();
    REQUIRE(open(node,O_RDWR|O_CLOEXEC)==-1 && errno==ENOSPC);
    for(unsigned i=0;i<64;i++)close(fds[i]);
    clean();
    int fd=open_device();struct bo a=create(fd,4096);
    for(unsigned batch=0;batch<4;batch++) {
        struct drm_gpgpu_bind_op ops[64];
        for(unsigned i=0;i<64;i++)ops[i]=mapping(a,0x10000ULL+(batch*64+i)*4096,RW);
        bind_wait(fd,ops,64);
    }
    struct drm_gpgpu_bind_op extra=mapping(a,0x200000,RW);
    struct drm_gpgpu_vm_bind v={INIT(v),.ops_ptr=(uintptr_t)&extra,.op_count=1};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&v)==-1 && errno==E2BIG);
    destroy(fd,a);close(fd);clean();
    fd=open_device();a=create(fd,4096);struct bo b=create(fd,4096);bind_pair(fd,a,b);
    uint32_t handles[128];unsigned n=1;
    control("inject 4");handles[0]=copy_async(fd,0x10000,0x20000,4);
    for(;n<128;n++)handles[n]=copy_async(fd,0x10000,0x20000,4);
    struct drm_gpgpu_copy c={INIT(c),.src_gpuva=0x10000,.dst_gpuva=0x20000,.bytes=4};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_COPY,&c)==-1 && errno==EAGAIN);
    REQUIRE(wait_sync(fd,handles[0])==-ETIMEDOUT);
    for(unsigned i=1;i<n;i++)REQUIRE(wait_sync(fd,handles[i])<0);
    destroy(fd,a);destroy(fd,b);close(fd);clean();
    puts("3F 64context/256mapping/128job背压及hung job旧epoch全部终态通过");
}
static void killed(void)
{
    int pair[2];REQUIRE(!socketpair(AF_UNIX,SOCK_SEQPACKET,0,pair));
    pid_t child=fork();REQUIRE(child>=0);
    if(!child) {
        close(pair[0]);int fd=open_device();struct bo a=create(fd,4096),b=create(fd,4096);bind_pair(fd,a,b);
        control("inject 4");uint32_t h=copy_async(fd,0x10000,0x20000,4);
        int fence=export_fence(fd,h);
        char ch='x',buf[CMSG_SPACE(sizeof(int))]={0};struct iovec iov={&ch,1};
        struct msghdr msg={.msg_iov=&iov,.msg_iovlen=1,.msg_control=buf,.msg_controllen=sizeof(buf)};
        struct cmsghdr *cm=CMSG_FIRSTHDR(&msg);cm->cmsg_level=SOL_SOCKET;cm->cmsg_type=SCM_RIGHTS;
        cm->cmsg_len=CMSG_LEN(sizeof(int));memcpy(CMSG_DATA(cm),&fence,sizeof(fence));
        REQUIRE(sendmsg(pair[1],&msg,0)==1);for(;;)pause();
    }
    close(pair[1]);char ch,buf[CMSG_SPACE(sizeof(int))];struct iovec iov={&ch,1};
    struct msghdr msg={.msg_iov=&iov,.msg_iovlen=1,.msg_control=buf,.msg_controllen=sizeof(buf)};
    REQUIRE(recvmsg(pair[0],&msg,0)==1);int fence;memcpy(&fence,CMSG_DATA(CMSG_FIRSTHDR(&msg)),sizeof(fence));
    REQUIRE(!kill(child,SIGKILL));int status;REQUIRE(waitpid(child,&status,0)==child && WIFSIGNALED(status));
    REQUIRE(fd_status(fence)<0);close(fence);close(pair[0]);clean();
    puts("3F SIGKILL后sync_file独立存活/在途任务停止/所有资源归零通过");
}
static void pt_budget(void)
{
    int fds[63];struct bo bos[63];unsigned opened=0;bool exhausted=false;
    /* 4KiB BO别名到不同4MiB目录，真实分配稀疏L2，不能只测映射节点数量。 */
    for(unsigned context=0;context<63 && !exhausted;context++) {
        int fd=fds[opened]=open_device();bos[opened++]=create(fd,4096);
        for(unsigned batch=0;batch<4;batch++) {
            struct drm_gpgpu_bind_op ops[64];
            for(unsigned i=0;i<64;i++)ops[i]=mapping(bos[opened-1],
                0x10000ULL+(batch*64+i)*0x400000ULL,RW);
            uint32_t h=sync_new(fd);
            struct drm_gpgpu_vm_bind v={INIT(v),.ops_ptr=(uintptr_t)ops,.op_count=64,.out_syncobj=h};
            if(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&v)) {
                REQUIRE(errno==ENOSPC);exhausted=true;
                struct drm_syncobj_destroy d={.handle=h};REQUIRE(!ioctl(fd,DRM_IOCTL_SYNCOBJ_DESTROY,&d));break;
            }
            REQUIRE(!wait_sync(fd,h));
        }
    }
    REQUIRE(exhausted);REQUIRE(stat_value("pt_bytes")<=(64LL<<20));
    for(unsigned i=0;i<opened;i++){destroy(fds[i],bos[i]);close(fds[i]);}
    clean();puts("3F 64MiB真实页表预算耗尽/失败回滚/释放后全部归零通过");
}
static void unplug(void)
{
    int fd=open_device();struct bo a=create(fd,4096),b=vram(fd);bind_pair(fd,a,b);
    struct drm_prime_handle p={.handle=a.h,.flags=DRM_CLOEXEC|DRM_RDWR};
    REQUIRE(!ioctl(fd,DRM_IOCTL_PRIME_HANDLE_TO_FD,&p));
    control("inject 4");uint32_t h=copy_async(fd,0x10000,0x20000,4);int fence=export_fence(fd,h);
    write_path("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0");
    REQUIRE(fd_status(fence)==-ENODEV);close(fence);
    struct drm_gpgpu_query q={INIT(q)};REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_QUERY,&q)==-1 && errno==ENODEV);
    struct dma_buf_sync sync={.flags=DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ};
    REQUIRE(ioctl(p.fd,DMA_BUF_IOCTL_SYNC,&sync)==-1 && errno==ENODEV);
    pid_t child=fork();REQUIRE(child>=0);
    if(!child) { volatile unsigned char value=b.map[0];(void)value;_exit(0); }
    int status;REQUIRE(waitpid(child,&status,0)==child && WIFSIGNALED(status) && WTERMSIG(status)==SIGBUS);
    /* SYSTEM VMA的RAM可继续安全释放；不把这种引用延长误记成泄漏。 */
    /* unplug后DRM核心拒绝包括GEM_CLOSE在内的ioctl；最终close统一销毁handle表。 */
    REQUIRE(!munmap(a.map,a.bytes));REQUIRE(!munmap(b.map,b.bytes));
    close(p.fd);close(fd);usleep(200000);
    for(unsigned step=1;step<=3;step++) {
        char value[8];snprintf(value,sizeof(value),"%u",step);
        write_path("/sys/module/gpgpu_accel/parameters/fail_probe_step",value);
        int f=open("/sys/bus/pci/drivers/gpgpu_accel/bind",O_WRONLY);REQUIRE(f>=0);
        REQUIRE(write(f,"0000:00:04.0",12)==-1);close(f);
    }
    write_path("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");clean();
    puts("3F pending拔除/保留VMA及dma-buf/错误fence/三个probe unwind/重新绑定通过");
}
int main(int argc,char **argv)
{
    REQUIRE(argc==3 || argc==4);node=argv[1];root=argv[2];clean();
    if(argc==4)return 0;
    reset_semantics();failures();budgets();pt_budget();killed();unplug();clean();
    puts("阶段 3F 生命周期/恢复/配额验收通过");return 0;
}
