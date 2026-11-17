/* SPDX-License-Identifier: MIT */
/* 准备首张PTE后、COMPUTE发布前做真正MM/reset竞争。使用最小RV32 RMW，
 * 让失败位置可定位；真实Qwen的数学/PRIVATE回迁另由managed片段测试覆盖。 */
#include "../../gpgpu-accel/tests/gpgpu-test.h"
#include <time.h>
#include <sys/wait.h>
#include <signal.h>
#define ROOT "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/"
static long value(const char *name)
{
    FILE *f=fopen(ROOT "stats","r");REQUIRE(f);char line[256],key[96];long v,result=-1;
    while(fgets(line,sizeof(line),f))if(sscanf(line,"%95s %ld",key,&v)==2&&!strcmp(name,key))result=v;
    REQUIRE(!ferror(f));fclose(f);REQUIRE(result>=0||!strcmp(name,"fault_gate"));return result;
}
static void control(const char *s)
{
    int fd=open(ROOT "control",O_WRONLY|O_CLOEXEC);REQUIRE(fd>=0);
    REQUIRE(write(fd,s,strlen(s))==(ssize_t)strlen(s));REQUIRE(!close(fd));
}
static void gate(void)
{
    for(unsigned i=0;i<500;i++){
        if(value("fault_gate_reached")==6&&value("fault_gate")==-6&&
           value("start_prepare_pages")>0&&
           (value("userptr_pins")||value("userptr_private_refs")))return;
        struct timespec t={.tv_nsec=1000000};nanosleep(&t,NULL);
    }REQUIRE(!"准备路径未到达门闩6");
}
static void drained(void)
{
    /* 外部done完成包含清理；退出/SIGKILL没有用户Wait，由统计等待异步free_job。
     * 不能仅凭进程退出就断言DMA页和PRIVATE引用已归还。 */
    for(unsigned i=0;i<2000;i++){
        if(!value("userptr_pins")&&!value("userptr_dma_maps")&&!value("userptr_private_refs")&&!value("jobs"))return;
        struct timespec t={.tv_nsec=1000000};nanosleep(&t,NULL);
    }REQUIRE(!"任务终态后仍持有页或job");
}
struct test {int fd;struct bo code;uint32_t *p,sync;};
static struct test start(unsigned private,unsigned pages)
{
    struct test t={.fd=open("/dev/accel/accel0",O_RDWR|O_CLOEXEC)};REQUIRE(t.fd>=0);
    struct drm_gpgpu_query q={INIT(q)};REQUIRE(!ioctl(t.fd,DRM_IOCTL_GPGPU_QUERY,&q));REQUIRE(q.accel_caps&GPGPU_ACCEL_CAP_PREFETCH_ON_START);
    t.p=mmap(NULL,pages*4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);REQUIRE(t.p!=MAP_FAILED);t.p[0]=9;
    if(madvise(t.p,pages*4096,MADV_NOHUGEPAGE))REQUIRE(errno==EINVAL);
    struct drm_gpgpu_userptr_register r={INIT(r),.cpu_va=(uintptr_t)t.p,.bytes=pages*4096,.perms=RW};REQUIRE(!ioctl(t.fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&r));
    t.code=create(t.fd,4096);cpu(t.fd,t.code,false);
    /* lw指针 -> lw旧值 -> 加1 -> sw -> ebreak。没有CPU代写10。 */
    uint32_t code[]={0x00052283,0x0002a303,0x00130313,0x0062a023,0x00100073};
    memcpy(t.code.map,code,sizeof(code));*(uint64_t *)(t.code.map+256)=(uintptr_t)t.p;cpu(t.fd,t.code,true);
    struct drm_gpgpu_bind_op op=mapping(t.code,0x80000000ULL,RW|GPGPU_ACCEL_PERM_EXEC);bind_wait(t.fd,&op,1);t.sync=sync_new(t.fd);
    control("fault_gate 6");
    struct drm_gpgpu_submit a={INIT(a),.flags=GPGPU_SUBMIT_MANAGED|GPGPU_SUBMIT_PREFETCH_ON_START|(private?GPGPU_SUBMIT_PRIVATE:0),
        .kernel_gpuva=0x80000000,.args_gpuva=0x80000100,.args_bytes=64,.grid={1,1,1},.block={1,1,1},.userptr_handle=r.handle,.out_syncobj=t.sync};
    if(!private){
        /* 无效请求必须在准入前拒绝，不能消耗门闩、租期或输出syncobj。
         * reserved继续为零；新flag不借用它传页数或地址。 */
        uint32_t flags=a.flags;a.flags=GPGPU_SUBMIT_PREFETCH_ON_START;
        REQUIRE(ioctl(t.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==EINVAL);
        a.flags=flags;a.reserved=1;
        REQUIRE(ioctl(t.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==EINVAL);a.reserved=0;
        void *large=mmap(NULL,65*4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0);REQUIRE(large!=MAP_FAILED);
        struct drm_gpgpu_userptr_register big={INIT(big),.cpu_va=(uintptr_t)large,.bytes=65*4096,.perms=RW};
        REQUIRE(!ioctl(t.fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&big));a.userptr_handle=big.handle;
        REQUIRE(ioctl(t.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1&&errno==E2BIG);
        struct drm_gpgpu_userptr_unregister drop={INIT(drop),.handle=big.handle};
        REQUIRE(!ioctl(t.fd,DRM_IOCTL_GPGPU_USERPTR_UNREGISTER,&drop));REQUIRE(!munmap(large,65*4096));a.userptr_handle=r.handle;
    }
    REQUIRE(!ioctl(t.fd,DRM_IOCTL_GPGPU_SUBMIT,&a));gate();return t;
}
int main(int argc,char **argv)
{
    (void)argc;(void)argv;setvbuf(stdout,NULL,_IOLBF,0);
    for(unsigned private=0;private<2;private++)for(unsigned action=0;action<4;action++){
        /* 子进程只在其自己的mm中注册。父进程不继承新ctx，能独立进行真实
         * SIGKILL而不会因持有同一个file/mm使“退出清理”变成假测试。 */
        if(action==3){
            int pipefd[2];REQUIRE(!pipe(pipefd));pid_t p=fork();REQUIRE(p>=0);
            if(!p){close(pipefd[0]);(void)start(private,2);REQUIRE(write(pipefd[1],"R",1)==1);for(;;)pause();}
            close(pipefd[1]);char ready;REQUIRE(read(pipefd[0],&ready,1)==1&&ready=='R');close(pipefd[0]);REQUIRE(!kill(p,SIGKILL));control("fault_gate 0");
            int status;REQUIRE(waitpid(p,&status,0)==p&&WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL);drained();
        }else{
            struct test t=start(private,2);
            if(action==0)REQUIRE(!mprotect(t.p,8192,PROT_NONE));
            if(action==1)REQUIRE(!munmap(t.p,8192));
            if(action==2)control("engine_reset");
            control("fault_gate 0");REQUIRE(wait_sync(t.fd,t.sync)<0);drained();
            if(action!=1){if(action==0)REQUIRE(!mprotect(t.p,8192,PROT_READ|PROT_WRITE));REQUIRE(t.p[0]==9);REQUIRE(!munmap(t.p,8192));}
            REQUIRE(!munmap(t.code.map,t.code.bytes));REQUIRE(!close(t.fd));
        }
        printf("5B56_START_LIFE private=%u action=%u PASS\n",private,action);
    }
    for(unsigned private=0;private<2;private++){
        /* 一页范围没有下一次循环：不主动放门闩，必须在原2秒预算结束后
         * 报错，而非超时后自动把这唯一一页的COMPUTE发布出去。 */
        struct test t=start(private,1);REQUIRE(wait_sync(t.fd,t.sync)<0);drained();
        REQUIRE(t.p[0]==9);REQUIRE(!munmap(t.p,4096));REQUIRE(!munmap(t.code.map,t.code.bytes));REQUIRE(!close(t.fd));
        printf("5B56_START_TIMEOUT private=%u pages=1 PASS\n",private);
    }
    puts("5B56_START_LIFE_TOTAL=PASS cases=10");return 0;
}
