// SPDX-License-Identifier: MIT
/* 异步managed新增所有权的真实guest门禁。测试门闩只暂停worker，不代写PTE；
 * 所有内存改变来自真实MM调用，sync_file在close/unbind后仍须安全报告负终态。 */
#include "gpgpu-test.h"
#include <time.h>
#include <sys/socket.h>
#include <sys/wait.h>
#define ROOT "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/"
struct fixture { int fd; struct bo bo; uint32_t *p, handle; };
static long statval(const char *name)
{
    FILE *f=fopen(ROOT "stats","r"); char line[256], key[80]; long v, out=-1; REQUIRE(f);
    while(fgets(line,sizeof(line),f)) if(sscanf(line,"%79s %ld",key,&v)==2 && !strcmp(key,name)) out=v;
    REQUIRE(!ferror(f)); fclose(f); REQUIRE(out>=0 || !strcmp(name,"fault_gate")); return out;
}
static void text(const char *path,const char *s)
{ int fd=open(path,O_WRONLY|O_CLOEXEC); REQUIRE(fd>=0); REQUIRE(write(fd,s,strlen(s))==(ssize_t)strlen(s)); close(fd); }
static void command(const char *s) { text(ROOT "control",s); }
static void pause_ms(unsigned ms) { struct timespec t={.tv_nsec=ms*1000000}; while(nanosleep(&t,&t)&&errno==EINTR){} }
static void gate(unsigned n) { char s[40]; snprintf(s,sizeof(s),"fault_gate %u",n); command(s); }
static void reached(unsigned n)
{
    for(unsigned i=0;i<1000;i++) { if(statval("fault_gate_reached")==n && statval("fault_gate")==-(long)n) return; pause_ms(1); }
    REQUIRE(!"fault gate not reached");
}
static void clean(void)
{
    for(unsigned i=0;i<1000;i++) {
        if(!statval("userptr_pins")&&!statval("userptr_dma_maps")&&!statval("fault_workers")) return;
        pause_ms(2);
    }
    REQUIRE(!"lease resources leaked");
}
static struct fixture setup(bool write, bool outside)
{
    struct fixture f={.fd=open("/dev/accel/accel0",O_RDWR|O_CLOEXEC)}; REQUIRE(f.fd>=0);
    f.p=mmap(NULL,8192,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0); REQUIRE(f.p!=MAP_FAILED);
    if(madvise(f.p,8192,MADV_NOHUGEPAGE)) REQUIRE(errno==EINVAL);
    f.p[0]=9; f.p[1024]=99;
    struct drm_gpgpu_userptr_register r={INIT(r),.cpu_va=(uintptr_t)f.p,.bytes=4096,
        .perms=GPGPU_ACCEL_PERM_READ|(write?GPGPU_ACCEL_PERM_WRITE:0)};
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&r)); f.handle=r.handle;
    f.bo=create(f.fd,4096);
    cpu(f.fd,f.bo,false);
    /* lw t0,0(a0); lw t1,0(t0); addi t1,t1,1; sw t1,0(t0); ebreak。
     * 第一次load和store都由设备翻译，CPU没有替代RMW。args放同BO+256。 */
    uint32_t code[]={0x00052283,0x0002a303,0x00130313,0x0062a023,0x00100073};
    memcpy(f.bo.map,code,sizeof(code));
    *(uint64_t *)(f.bo.map+256)=(uintptr_t)f.p+(outside?4096:0);
    cpu(f.fd,f.bo,true);
    struct drm_gpgpu_bind_op op=mapping(f.bo,0x80000000ULL,RW|GPGPU_ACCEL_PERM_EXEC); bind_wait(f.fd,&op,1);
    return f;
}
static struct drm_gpgpu_submit args(struct fixture f,uint32_t sync)
{ return (struct drm_gpgpu_submit){.size=sizeof(struct drm_gpgpu_submit),.version=GPGPU_ACCEL_UAPI_VERSION,.flags=GPGPU_SUBMIT_MANAGED,
    .kernel_gpuva=0x80000000,.args_gpuva=0x80000100,.args_bytes=64,.grid={1,1,1},.block={1,1,1},
    .userptr_handle=f.handle,.out_syncobj=sync}; }
static uint32_t submit(struct fixture f)
{
    uint32_t h=sync_new(f.fd); struct drm_gpgpu_submit a=args(f,h);
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)); return h;
}
static int export_sync(int fd,uint32_t h)
{
    struct drm_syncobj_handle a={.handle=h,.flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    REQUIRE(!ioctl(fd,DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD,&a)); return a.fd;
}
static void external_error(int fd)
{
    struct pollfd p={.fd=fd,.events=POLLIN}; REQUIRE(poll(&p,1,10000)==1);
    struct sync_file_info a={0}; REQUIRE(!ioctl(fd,SYNC_IOC_FILE_INFO,&a)); REQUIRE(a.status<0); close(fd);
}
static void unregister(struct fixture *f)
{
    struct drm_gpgpu_userptr_unregister u={INIT(u),.handle=f->handle};
    REQUIRE(!ioctl(f->fd,DRM_IOCTL_GPGPU_USERPTR_UNREGISTER,&u)); f->handle=0;
}
static void teardown(struct fixture f)
{
    if(f.handle) unregister(&f);
    munmap(f.p,8192); munmap(f.bo.map,f.bo.bytes); close(f.fd); clean();
}
static void pass(unsigned n,const char *s) { printf("4A6_LIFE %02u PASS %s\n",n,s); fflush(stdout); }
int main(void)
{
    struct fixture f=setup(true,false); gate(1); uint32_t h=submit(f); reached(1);
    int fd=export_sync(f.fd,h); struct pollfd p={.fd=fd,.events=POLLIN}; REQUIRE(!poll(&p,1,0)); close(fd);
    struct drm_gpgpu_submit a=args(f,0); errno=0; REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==EBUSY);
    struct drm_gpgpu_userptr_copy copy={INIT(copy),.handle=f.handle,.gpuva=0x80000200,.bytes=4};
    REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_USERPTR_COPY,&copy)==-1&&errno==EBUSY);
    gate(0); REQUIRE(!wait_sync(f.fd,h)); REQUIRE(f.p[0]==10); clean(); teardown(f);
    pass(1,"async return, unsignalled fence, managed/active-COPY backpressure");

    f=setup(true,false); gate(1); h=submit(f); reached(1); unregister(&f); gate(0);
    REQUIRE(wait_sync(f.fd,h)<0); teardown(f); pass(2,"unregister cancels paused kernel before dropping notifier");

    f=setup(true,false); gate(1); h=submit(f); reached(1); fd=export_sync(f.fd,h);
    munmap(f.bo.map,f.bo.bytes); close(f.fd); gate(0); external_error(fd); munmap(f.p,8192); clean();
    pass(3,"file close, standalone sync_file lifetime");

    f=setup(true,false); gate(2); h=submit(f); reached(2); REQUIRE(!mprotect(f.p,4096,PROT_NONE)); gate(0);
    REQUIRE(wait_sync(f.fd,h)<0); REQUIRE(!mprotect(f.p,4096,PROT_READ|PROT_WRITE)); teardown(f);
    pass(4,"mprotect after pin forbids stale PTE installation");

    f=setup(true,false); gate(3); h=submit(f); reached(3); REQUIRE(!madvise(f.p,4096,MADV_DONTNEED)); gate(0);
    REQUIRE(!wait_sync(f.fd,h)); REQUIRE(f.p[0]==1); teardown(f);
    pass(5,"madvise revokes mapped PFN and resumes on new backing");

    f=setup(true,true); h=submit(f); REQUIRE(wait_sync(f.fd,h)<0); REQUIRE(f.p[1024]==99); teardown(f);
    pass(6,"kernel cannot reach valid CPU VA outside authorized range");

    f=setup(false,false); h=submit(f); REQUIRE(wait_sync(f.fd,h)<0); REQUIRE(f.p[0]==9); teardown(f);
    pass(7,"read-only registration rejects GPU store");

    f=setup(true,false); pid_t child=fork(); REQUIRE(child>=0);
    if(!child) { struct drm_gpgpu_submit x=args(f,0); _exit(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&x)==-1&&errno==EXDEV?0:1); }
    int status; REQUIRE(waitpid(child,&status,0)==child&&WIFEXITED(status)&&!WEXITSTATUS(status)); teardown(f);
    pass(8,"fork inherited fd cannot submit using foreign mm");

    /* child注册并提交，parent通过SCM_RIGHTS保留设备file+独立完成fd。这样退出
     * 必须触发MM_RELEASE，而不是最后close顺手销毁对象掩盖mm寿命问题。 */
    int sockets[2]; REQUIRE(!socketpair(AF_UNIX,SOCK_STREAM,0,sockets)); child=fork(); REQUIRE(child>=0);
    if(!child) {
        close(sockets[0]); struct fixture x=setup(true,false); gate(1); uint32_t s=submit(x); reached(1);
        int rights[2]={x.fd,export_sync(x.fd,s)}; char ancillary[CMSG_SPACE(sizeof(rights))]={0}, byte='x';
        struct iovec io={&byte,1}; struct msghdr m={.msg_iov=&io,.msg_iovlen=1,.msg_control=ancillary,.msg_controllen=sizeof(ancillary)};
        struct cmsghdr *c=CMSG_FIRSTHDR(&m); c->cmsg_level=SOL_SOCKET; c->cmsg_type=SCM_RIGHTS; c->cmsg_len=CMSG_LEN(sizeof(rights));
        memcpy(CMSG_DATA(c),rights,sizeof(rights)); REQUIRE(sendmsg(sockets[1],&m,0)==1); _exit(0);
    }
    close(sockets[1]); char ancillary[CMSG_SPACE(2*sizeof(int))]={0}, byte; struct iovec io={&byte,1};
    struct msghdr m={.msg_iov=&io,.msg_iovlen=1,.msg_control=ancillary,.msg_controllen=sizeof(ancillary)};
    REQUIRE(recvmsg(sockets[0],&m,0)==1); struct cmsghdr *c=CMSG_FIRSTHDR(&m);
    REQUIRE(c&&c->cmsg_level==SOL_SOCKET&&c->cmsg_type==SCM_RIGHTS); int rights[2]; memcpy(rights,CMSG_DATA(c),sizeof(rights));
    REQUIRE(waitpid(child,&status,0)==child&&WIFEXITED(status)&&!WEXITSTATUS(status)); gate(0); external_error(rights[1]);
    close(rights[0]); close(sockets[0]); clean(); pass(9,"mm exit with retained DRM file and sync_file");

    f=setup(true,false); gate(1); h=submit(f); reached(1); fd=export_sync(f.fd,h);
    text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0"); external_error(fd);
    munmap(f.bo.map,f.bo.bytes); close(f.fd); munmap(f.p,8192);
    text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0"); clean();
    pass(10,"unbind stops DMA, drains worker and returns async lease slot");
    /* queued job没有pin，暂停scheduler后提交；解绑必须不依赖它先run。
     * 本环境没有SW_SYNC，外部永不signal的fence边界只作源码审计，不冒充实测。 */
    f=setup(true,false); command("sched_pause"); h=submit(f); fd=export_sync(f.fd,h);
    REQUIRE(statval("userptr_pins")==0);
    text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0"); external_error(fd);
    munmap(f.bo.map,f.bo.bytes); close(f.fd); munmap(f.p,8192);
    text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0"); clean();
    pass(11,"queued empty-root managed job cannot hold unbind hostage");

    f=setup(true,false); a=args(f,0); a.flags=GPGPU_SUBMIT_PREFETCH_4; a.reserved2=0;
    REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==EINVAL);
    a=args(f,0); a.flags|=GPGPU_SUBMIT_PREFETCH_4|GPGPU_SUBMIT_PREFETCH_16;
    REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==EINVAL);
    a=args(f,0); a.userptr_handle=0x7fffffff;
    REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==ENOENT);
    a=args(f,0); a.out_syncobj=0x7fffffff;
    REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==ENOENT);
    /* 发布失败后名额和页表均须回滚，紧接着合法提交能完成。 */
    h=submit(f); REQUIRE(!wait_sync(f.fd,h)); REQUIRE(f.p[0]==10); teardown(f);
    pass(12,"flag/reserved/handle validation, failed publish returns lease slot");
    /* 可选补页失败与硬件维护失败必须分开：前者不扩大必需访问的失败域，
     * 后者即使发生在邻页也必须reset确认停止，不能“尽力预取”后盲目RESUME。 */
    for(unsigned inject=5;inject<=6;inject++) {
        f=setup(true,false); unregister(&f);
        struct drm_gpgpu_userptr_register r={INIT(r),.cpu_va=(uintptr_t)f.p,.bytes=8192,.perms=RW};
        REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&r)); f.handle=r.handle;
        command(inject==5?"fault_inject 5":"fault_inject 6");
        h=sync_new(f.fd); a=args(f,h); a.flags|=GPGPU_SUBMIT_PREFETCH_4;
        REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a));
        int result=wait_sync(f.fd,h);
        REQUIRE(inject==5 ? result==0 : result<0); REQUIRE(f.p[0]==(inject==5?10U:9U));
        REQUIRE(f.p[1024]==99); teardown(f);
        pass(inject+8,inject==5?"optional neighbor DMA-map failure preserves required-page execution":
                                "optional neighbor INSTALL_ROOT ACK failure stops before resume");
    }
    f=setup(true,false); unregister(&f);
    struct drm_gpgpu_userptr_register r={INIT(r),.cpu_va=(uintptr_t)f.p,.bytes=8192,.perms=RW};
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&r)); f.handle=r.handle;
    REQUIRE(!mprotect(f.p+1024,4096,PROT_NONE));
    h=sync_new(f.fd); a=args(f,h); a.flags|=GPGPU_SUBMIT_PREFETCH_16;
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)); REQUIRE(!wait_sync(f.fd,h)); REQUIRE(f.p[0]==10);
    REQUIRE(!mprotect(f.p+1024,4096,PROT_READ|PROT_WRITE)); teardown(f);
    pass(15,"bounded prefetch stops at VMA permission boundary");

    text("/sys/module/gpgpu_accel/parameters/userptr_l2_cow","1");
    f=setup(true,false);
    for(unsigned retry=0;retry<1000 && statval("jobs");retry++) pause_ms(1);
    REQUIRE(!statval("jobs")); long bytes=statval("pt_bytes"); command("fail_pt 1"); a=args(f,0);
    REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==ENOMEM);
    REQUIRE(statval("pt_bytes")==bytes); h=submit(f); REQUIRE(!wait_sync(f.fd,h)); REQUIRE(f.p[0]==10);
    teardown(f); text("/sys/module/gpgpu_accel/parameters/userptr_l2_cow","0");
    pass(16,"L2 COW partial-allocation failure preserves shared baseline and returns slot");
    /* 范围授权RW并不要求所有kernel都写。当前CPU VMA只读时，合法load应成功，
     * 结果写入普通args BO证明指令真的执行；页账本记录R pin，不盲目标脏。 */
    f=setup(true,false); cpu(f.fd,f.bo,false);
    uint32_t reader[]={0x00052283,0x0002a303,0x00652423,0x00100073};
    memcpy(f.bo.map,reader,sizeof(reader)); *(uint32_t *)(f.bo.map+264)=0xdeadbeef;
    cpu(f.fd,f.bo,true); REQUIRE(!mprotect(f.p,4096,PROT_READ));
    h=submit(f); REQUIRE(!wait_sync(f.fd,h)); cpu(f.fd,f.bo,false);
    REQUIRE(*(uint32_t *)(f.bo.map+264)==9); cpu(f.fd,f.bo,true);
    REQUIRE(!mprotect(f.p,4096,PROT_READ|PROT_WRITE)); teardown(f);
    pass(17,"RW registration on read-only VMA allows actual reader, tracks per-page write ownership");
    puts("4A6_LIFE_TOTAL=17 PASS"); return 0;
}
