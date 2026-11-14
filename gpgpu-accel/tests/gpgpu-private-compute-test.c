// SPDX-License-Identifier: MIT
/* 4B-5 PRIVATE GPU PTE的撤销门禁。门闩停在INSTALL_ROOT ACK之后、RESUME之前，
 * 此时真实显存PTE和页引用已发布。CPU动作必须先撤根归还引用再迁移，不能等
 * 被自己挡住的COMPUTE fence。所有RMW仍由RV32指令执行，测试不代写GPU结果。 */
#include "gpgpu-test.h"
#include <time.h>
#include <sys/wait.h>
#define ROOT "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/"
static bool deny_private; /* 仅在独立子进程中降权，不能改变主测试身份。 */
struct fixture { int fd; struct bo code; uint32_t *p, handle, sync; };
static long counter(const char *name)
{
    FILE *f=fopen(ROOT "stats","r"); char line[256],key[80]; long v,out=-1; REQUIRE(f);
    while(fgets(line,sizeof(line),f)) if(sscanf(line,"%79s %ld",key,&v)==2&&!strcmp(key,name))out=v;
    REQUIRE(!ferror(f)); fclose(f); REQUIRE(out>=0); return out;
}
static void text(const char *path,const char *value)
{
    int fd=open(path,O_WRONLY|O_CLOEXEC); REQUIRE(fd>=0);
    REQUIRE(write(fd,value,strlen(value))==(ssize_t)strlen(value)); close(fd);
}
static void control(const char *s) { text(ROOT "control",s); }
static void paused(void)
{
    for(unsigned i=0;i<1000;i++) {
        if(counter("fault_gate_reached")==3 && counter("userptr_private_refs")==1) return;
        struct timespec t={.tv_nsec=1000000}; nanosleep(&t,NULL);
    }
    REQUIRE(!"PRIVATE PTE gate not reached");
}
static struct fixture setup(void)
{
    struct fixture f={.fd=open("/dev/accel/accel0",O_RDWR|O_CLOEXEC)}; REQUIRE(f.fd>=0);
    struct drm_gpgpu_query q={INIT(q)}; REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_QUERY,&q));
    REQUIRE(q.accel_caps&GPGPU_ACCEL_CAP_PRIVATE_COMPUTE);
    f.p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANONYMOUS|MAP_32BIT,-1,0); REQUIRE(f.p!=MAP_FAILED);
    if(madvise(f.p,4096,MADV_NOHUGEPAGE)) REQUIRE(errno==EINVAL);
    f.p[0]=9;
    struct drm_gpgpu_userptr_register r={INIT(r),.cpu_va=(uintptr_t)f.p,.bytes=4096,.perms=RW};
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_USERPTR_REGISTER,&r)); f.handle=r.handle;
    struct drm_gpgpu_migrate_page result={0};
    struct drm_gpgpu_migrate m={INIT(m),.op=GPGPU_MIGRATE_TO_VRAM,.cpu_va=(uintptr_t)f.p,
        .count=1,.results_ptr=(uintptr_t)&result};
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_MIGRATE,&m)); REQUIRE(!result.status&&result.state==GPGPU_PAGE_GPU);
    f.code=create(f.fd,4096); cpu(f.fd,f.code,false);
    uint32_t code[]={0x00052283,0x0002a303,0x00130313,0x0062a023,0x00100073};
    memcpy(f.code.map,code,sizeof(code)); *(uint64_t *)(f.code.map+256)=(uintptr_t)f.p;
    cpu(f.fd,f.code,true);
    struct drm_gpgpu_bind_op op=mapping(f.code,0x80000000ULL,RW|GPGPU_ACCEL_PERM_EXEC); bind_wait(f.fd,&op,1);
    f.sync=sync_new(f.fd); control("fault_gate 3");
    struct drm_gpgpu_submit a={INIT(a),.flags=GPGPU_SUBMIT_MANAGED,.kernel_gpuva=0x80000000,
        .args_gpuva=0x80000100,.args_bytes=64,.grid={1,1,1},.block={1,1,1},
        .userptr_handle=f.handle,.out_syncobj=f.sync};
    if (deny_private) {
        a.flags |= GPGPU_SUBMIT_PRIVATE;
        REQUIRE(!setuid(65534)); errno=0;
        REQUIRE(ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1 && errno==EPERM);
        _exit(0); /* MM退出会释放先前迁入页，绝不绕过module引用强制卸载。 */
    }
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_GPGPU_SUBMIT,&a)); paused(); return f;
}
static void cleanup(struct fixture f)
{
    REQUIRE(!counter("userptr_private_refs")&&!counter("userptr_pins")&&!counter("userptr_dma_maps"));
    REQUIRE(!munmap(f.p,4096)); REQUIRE(!munmap(f.code.map,f.code.bytes)); close(f.fd);
}
int main(void)
{
    /* 真实CPU fault要进入migrate_to_ram；此时GPU页引用必须由notifier解除。
     * 先CPU读9，再放GPU门闩，精确重放RMW得到10，而不是丢写/重复加。 */
    struct fixture f=setup(); REQUIRE(f.p[0]==9); REQUIRE(!counter("userptr_private_refs"));
    control("fault_gate 0"); REQUIRE(!wait_sync(f.fd,f.sync)); REQUIRE(f.p[0]==10); cleanup(f);
    puts("4B56_LIFE 01 PASS CPU fault revokes PRIVATE PTE before D2H and exact replay");
    f=setup(); REQUIRE(!mprotect(f.p,4096,PROT_NONE)); control("fault_gate 0");
    REQUIRE(wait_sync(f.fd,f.sync)<0); REQUIRE(!mprotect(f.p,4096,PROT_READ|PROT_WRITE));
    REQUIRE(f.p[0]==9); cleanup(f);
    puts("4B56_LIFE 02 PASS mprotect revokes PRIVATE access and preserves data");
    f=setup(); REQUIRE(!madvise(f.p,4096,MADV_DONTNEED)); control("fault_gate 0");
    REQUIRE(!wait_sync(f.fd,f.sync)); REQUIRE(f.p[0]==1); cleanup(f);
    puts("4B56_LIFE 03 PASS madvise releases old PRIVATE and replays on zero backing");
    f=setup(); control("engine_reset"); control("fault_gate 0"); REQUIRE(wait_sync(f.fd,f.sync)<0);
    REQUIRE(f.p[0]==9); cleanup(f);
    puts("4B56_LIFE 04 PASS engine reset returns lease refs without erasing PRIVATE data");
    /* fork复制CPU页表而非GPU context。父notifier须撤旧租期；子CPU COW只修改
     * 子页，不可污染仍属于父地址空间的显存数据。 */
    f=setup(); pid_t child=fork(); REQUIRE(child>=0);
    if(!child) { f.p[0]=100; _exit(f.p[0]==100?0:1); }
    int status; REQUIRE(waitpid(child,&status,0)==child&&WIFEXITED(status)&&!WEXITSTATUS(status));
    control("fault_gate 0"); REQUIRE(!wait_sync(f.fd,f.sync)); REQUIRE(f.p[0]==10); cleanup(f);
    puts("4B56_LIFE 05 PASS fork CPU COW and parent PRIVATE replay remain isolated");
    child=fork(); REQUIRE(child>=0);
    if(!child) { deny_private=true; (void)setup(); _exit(1); }
    REQUIRE(waitpid(child,&status,0)==child&&WIFEXITED(status)&&!WEXITSTATUS(status));
    control("fault_gate 0");
    puts("4B56_LIFE 07 PASS unprivileged demand migration rejected before lease publication");
    /* unbind先排PRIVATE PFN，再unplug。不能只依赖file close回收；此处file和
     * CPU VMA仍存活。旧引用释放后再bind，避免把旧minor存活误判成minor0固定。 */
    f=setup();
    /* 完成fd必须在unplug前导出；解绑后DRM拒绝新ioctl是正确行为，不能再
     * 调wait_sync临时导出。独立sync_file才是跨设备拆除有效的完成凭据。 */
    struct drm_syncobj_handle exported={.handle=f.sync,.flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    REQUIRE(!ioctl(f.fd,DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD,&exported));
    text("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0");
    struct pollfd pollfd={.fd=exported.fd,.events=POLLIN}; REQUIRE(poll(&pollfd,1,10000)==1);
    struct sync_file_info info={0}; REQUIRE(!ioctl(exported.fd,SYNC_IOC_FILE_INFO,&info));
    REQUIRE(info.status<0); close(exported.fd); REQUIRE(f.p[0]==9);
    REQUIRE(!munmap(f.p,4096)); REQUIRE(!munmap(f.code.map,f.code.bytes)); close(f.fd);
    text("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");
    REQUIRE(!counter("userptr_private_refs"));
    puts("4B56_LIFE 06 PASS unbind drains live PRIVATE GPU lease and retained CPU VMA");
    puts("4B56_LIFE_TOTAL=7 PASS"); return 0;
}
