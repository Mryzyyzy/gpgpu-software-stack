// SPDX-License-Identifier: MIT
/* 只在独立guest运行：会注入故障、SIGKILL子进程、解绑和重新probe设备。
 * 阅读路线：reset_semantics看数据契约，failures看错误回滚，budgets/pt_budget
 * 看真实额度，killed/unplug/fence_unload看引用寿命。不是只统计ioctl成功次数。
 * node是设备节点，root是同一BDF的debugfs目录；测试不能操作宿主真实GPU。
 */
#include "gpgpu-test.h"
#include <linux/dma-buf.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/wait.h>

static const char *node, *root;
/* sysfs/debugfs写操作会真正触发reset/bind等行为；核对完整写入长度，
 * 不能仅因open成功就认为命令已被驱动接受。 */
static void write_path(const char *path,const char *value)
{
    int fd=open(path,O_WRONLY|O_CLOEXEC);
    REQUIRE(fd>=0);
    REQUIRE(write(fd,value,strlen(value))==(ssize_t)strlen(value));close(fd);
}
/* root选择的是目标设备的debugfs目录；control内容由驱动解析，不是shell命令。 */
static void control(const char *s)
{
    char path[512];snprintf(path,sizeof(path),"%s/control",root);write_path(path,s);
}
/* 每次重新打开stats取得新采样；缺字段直接失败，不能默认0掩盖统计遗漏。
 * 单字段读取不是全文件原子快照，稳定断言需在停任务或有界等待后做。 */
static long long stat_value(const char *name)
{
    char path[512],key[80];long long value;
    snprintf(path,sizeof(path),"%s/stats",root);
    FILE *f=fopen(path,"r");REQUIRE(f);
    while (fscanf(f,"%79s %lld",key,&value)==2)
        if (!strcmp(key,name)) { fclose(f);return value; }
    fclose(f);REQUIRE(0);return -1;
}
/* 最后引用释放在worker中，wait返回和资源归零不是同一时刻。
 * 给回收最多约5秒，但不重置任何统计“制造归零”；超时打印具体泄漏项。
 * submitted==finished还要求已接受但没run就取消的job也完成了回收记账。 */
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
/* 真正再次open产生新file/context；dup旧fd不能实现故障后的独立context重建。 */
static int open_device(void)
{ int fd=open(node,O_RDWR|O_CLOEXEC);REQUIRE(fd>=0);return fd; }
/* 与公共create(SYSTEM)不同，这里建一页显存并CPU mmap，供reset内容和
 * unbind后SIGBUS验证。fake offset只是mmap索引，不是BAR物理地址。 */
static struct bo vram(int fd)
{
    struct drm_gpgpu_bo_create a={INIT(a),.bytes=4096,.domain=GPGPU_ACCEL_DOMAIN_VRAM};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_BO_CREATE,&a));
    struct drm_gpgpu_bo_mmap_offset m={INIT(m),.handle=a.handle};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_BO_MMAP_OFFSET,&m));
    void *p=mmap(NULL,4096,PROT_READ|PROT_WRITE,MAP_SHARED,fd,m.offset);REQUIRE(p!=MAP_FAILED);
    return (struct bo){a.handle,p,4096};
}
/* 同一个file把两个对象绑定到固定GPUVA，便于后续COPY。地址值是测试的
 * 虚拟布局，不是把物理内存固定到0x10000/0x20000。bind_wait确保初始化完成。 */
static void bind_pair(int fd,struct bo a,struct bo b)
{
    struct drm_gpgpu_bind_op ops[]={mapping(a,0x10000,RW),mapping(b,0x20000,RW)};
    bind_wait(fd,ops,2);
}
/* 通过正式CONTEXT_STATUS读取旧file的状态，而不是只看dmesg里打印过reset。 */
static void state(int fd,unsigned expected)
{
    struct drm_gpgpu_context_status a={INIT(a)};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_CONTEXT_STATUS,&a));REQUIRE(a.state==expected);
}
/* 导出时取得独立fence引用；接下来故意关闭设备/BO，检验完成凭据不借用它们。 */
static int export_fence(int fd,uint32_t h)
{
    struct drm_syncobj_handle a={.handle=h,.flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    REQUIRE(!ioctl(fd,DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD,&a));return a.fd;
}
/* poll只保证终态，再枚举叶fence找负errno。此helper返回0表示成功，
 * 与内核dma_fence_get_status成功返回1不同；别混用这两套返回约定。 */
static int fd_status(int fd)
{
    struct pollfd p={.fd=fd,.events=POLLIN};REQUIRE(poll(&p,1,10000)==1);
    struct sync_fence_info leaf[8];
    struct sync_file_info a={.num_fences=8,.sync_fence_info=(uintptr_t)leaf};
    REQUIRE(!ioctl(fd,SYNC_IOC_FILE_INFO,&a));
    int result=0;for(unsigned i=0;i<a.num_fences;i++)if(leaf[i].status<0)result=leaf[i].status;
    return result;
}
/* 建立已知0x5a内容：engine reset后VRAM必须保留且旧ctx LOST；full reset
 * 后VRAM清零并报告CONTENT_LOST，而SYSTEM RAM仍保留。每一步都检查数据，
 * 不能只看reset写命令成功。最后关旧引用、归零，再交下一项创建新ctx。 */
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
/* kind=0/1分别在根表/后续表分配处失败，检查pt_bytes回滚且旧映射还能COPY；
 * kind=2丢IRQ应由poll成功恢复；kind=3坏descriptor应得EIO而非假成功。
 * 每项独立open，故障ctx不可继续使用时不会污染下一项的前置条件。 */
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
    /* RV32 jal zero,0原地循环；让解释器真正用尽64步预算，不靠测试端sleep伪造超时。 */
    cpu(fd,code,0);((uint32_t*)code.map)[0]=0x0000006f;cpu(fd,code,1);
    struct drm_gpgpu_bind_op x=mapping(code,0x10000,GPGPU_ACCEL_PERM_EXEC|GPGPU_ACCEL_PERM_READ);
    bind_wait(fd,&x,1);uint32_t h=sync_new(fd);
    struct drm_gpgpu_submit s={INIT(s),.kernel_gpuva=0x10000,.grid={1,1,1},.block={1,1,1},.max_cycles=64,.out_syncobj=h};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_SUBMIT,&s));REQUIRE(wait_sync(fd,h)==-ETIMEDOUT);
    state(fd,GPGPU_ACCEL_CONTEXT_FAULT);destroy(fd,code);close(fd);clean();
    puts("3F 页表部分分配失败回滚/丢IRQ/坏描述符/真实kernel预算超时通过");
}

/* 顺序测试而非x86“数据碰巧可见”测试：设备COPY挂起期间子进程发CPU接管，
 * cache阶段计数必须不变；停止DMA并错误终态后才能增长。pipe只确认子进程
 * 已开始尝试，pending和cpu_syncs共同判断阻塞位置，不把pipe当作fence。 */
static void prime_cpu_order(void)
{
    int fd = open_device(), gate[2], status;
    struct bo src = create(fd, 4096), dst = create(fd, 4096);
    struct drm_prime_handle p = {.handle=dst.h, .flags=DRM_CLOEXEC|DRM_RDWR};
    struct dma_buf_sync sync = {.flags=DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ};
    long long before;
    uint32_t h;
    pid_t child;

    bind_pair(fd, src, dst);
    REQUIRE(!ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &p));
    before = stat_value("cpu_syncs");
    control("inject 4");
    h = copy_async(fd, 0x10000, 0x20000, 4);
    /* 先确认任务确实已经进入硬件挂起状态，再观察CPU访问；不是碰巧
     * ioctl还没发布就调用CPU_PREP。最终超时会停止DMA并使fence错误完成。 */
    for (unsigned i=0; !stat_value("pending") && i<500; i++) usleep(1000);
    REQUIRE(stat_value("pending"));
    REQUIRE(!pipe(gate));
    child = fork();
    REQUIRE(child >= 0);
    if (!child) {
        close(gate[0]);
        REQUIRE(write(gate[1], "x", 1) == 1);
        REQUIRE(!ioctl(p.fd, DMA_BUF_IOCTL_SYNC, &sync));
        sync.flags = DMA_BUF_SYNC_END|DMA_BUF_SYNC_READ;
        REQUIRE(!ioctl(p.fd, DMA_BUF_IOCTL_SYNC, &sync));
        _exit(0);
    }
    close(gate[1]);
    char ready;
    REQUIRE(read(gate[0], &ready, 1) == 1);
    usleep(20000);
    REQUIRE(stat_value("pending"));
    /* 本驱动exporter的cache接管计数在fence终态前绝不能增长。x86数据
     * 恰好可见不能替代这个顺序断言，否则非一致性平台仍会读到旧cache。 */
    REQUIRE(stat_value("cpu_syncs") == before);
    REQUIRE(wait_sync(fd, h) == -ETIMEDOUT);
    REQUIRE(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    REQUIRE(stat_value("cpu_syncs") == before+1);
    close(gate[0]);close(p.fd);
    destroy(fd, src);destroy(fd, dst);close(fd);clean();
    puts("复审 PRIME CPU接管严格晚于设备fence终态通过");
}
/* 分别撞到硬件context数、VM映射节点数、file排队job数上限。
 * 限额各自独立：复制同一BO的不同VA仍消耗映射数；硬件pending为0也可以
 * 有128个已接受job。成功边界与下一项拒绝都断言，防止“总是拒绝”也算通过。 */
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
    uint32_t handles[128];unsigned n=0;
    /* 配额与timeout拆开测试：KASAN/lockdep下128次提交可能超过1秒。
     * 空闲时暂停调度，稳定保留128个已接受job，第129次必须EAGAIN；
     * 再reset推进epoch并恢复，验证全部旧job错误完成，不放宽生产超时。 */
    control("sched_pause");
    for(;n<128;n++)handles[n]=copy_async(fd,0x10000,0x20000,4);
    struct drm_gpgpu_copy c={INIT(c),.src_gpuva=0x10000,.dst_gpuva=0x20000,.bytes=4};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_COPY,&c)==-1 && errno==EAGAIN);
    REQUIRE(!stat_value("pending") && stat_value("jobs")==128);
    control("engine_reset");control("sched_resume");
    for(unsigned i=0;i<n;i++)REQUIRE(wait_sync(fd,handles[i])==-ECANCELED);
    destroy(fd,a);destroy(fd,b);close(fd);clean();
    puts("3F 64context/256mapping/128job背压及暂停调度后旧epoch全部终态通过");
}
/* 子进程持设备/BO并提交挂起任务，先通过SCM_RIGHTS把sync_file传给父进程，
 * 再由父进程SIGKILL。父进程等待错误终态并关最后fd，检查全部资源回收。
 * 若只杀进程不传fd，无法证明完成对象能独立于应用file存活。 */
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
        /* 附件传的是内核文件引用，接收端得到自己的fd编号；不是复制整数句柄。 */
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
/* 每个4KiB BO以4MiB间隔映射到很多目录，强制实际分配不同8KiB L2表。
 * 多个ctx积累到全设备64MiB页表预算，要求ENOSPC、无超额、关闭后全部退账。
 * 单纯建256个连续VA只用少量L2，无法证明页表字节预算真的生效。 */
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
/* 保留SYSTEM/VRAM VMA、dma-buf、sync_file再unbind，检验四类不同生命期：
 * 新ioctl与dma-buf接管拒绝、旧VRAM触碰SIGBUS、RAM仍可安全释放、独立fence
 * 在其余引用全关后仍可查询。paused变体还验证未run的队列任务能错误回收。 */
static void unplug(bool paused)
{
    int fd=open_device();struct bo a=create(fd,4096),b=vram(fd);bind_pair(fd,a,b);
    struct drm_prime_handle p={.handle=a.h,.flags=DRM_CLOEXEC|DRM_RDWR};
    REQUIRE(!ioctl(fd,DRM_IOCTL_PRIME_HANDLE_TO_FD,&p));
    /* 既覆盖硬件pending，也覆盖root诊断暂停后只排队未run的任务。
     * 后者要求remove恢复错误回收，不能因pause_submit留下永不signal的fd。 */
    control(paused?"sched_pause":"inject 4");
    uint32_t h=copy_async(fd,0x10000,0x20000,4);int fence=export_fence(fd,h);
    write_path("/sys/bus/pci/drivers/gpgpu_accel/unbind","0000:00:04.0");
    REQUIRE(fd_status(fence)==-ENODEV);
    struct drm_gpgpu_query q={INIT(q)};REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_QUERY,&q)==-1 && errno==ENODEV);
    struct dma_buf_sync sync={.flags=DMA_BUF_SYNC_START|DMA_BUF_SYNC_READ};
    REQUIRE(ioctl(p.fd,DMA_BUF_IOCTL_SYNC,&sync)==-1 && errno==ENODEV);
    /* SIGBUS是预期结果，放在子进程触碰，父进程才能继续验证回收与rebind。 */
    pid_t child=fork();REQUIRE(child>=0);
    if(!child) { volatile unsigned char value=b.map[0];(void)value;_exit(0); }
    int status;REQUIRE(waitpid(child,&status,0)==child && WIFSIGNALED(status) && WTERMSIG(status)==SIGBUS);
    /* SYSTEM VMA的RAM可继续安全释放；不把这种引用延长误记成泄漏。 */
    /* unplug后DRM核心拒绝包括GEM_CLOSE在内的ioctl；最终close统一销毁handle表。 */
    REQUIRE(!munmap(a.map,a.bytes));REQUIRE(!munmap(b.map,b.bytes));
    close(p.fd);close(fd);usleep(200000);
    /* sync_file可以独立于设备fd、GEM、dma-buf和已解绑的DRM device存活。
     * 再查叶fence/名称，不能只在job或BO还替scheduler保活时查询一次就算通过。 */
    REQUIRE(fd_status(fence)==-ENODEV);close(fence);
    /* 普通变体逐一使probe在BAR/GEM/注册后失败；最终正常bind成功才说明
     * 前次失败没有留下已占IRQ、minor或损坏的设备状态。暂停变体不重复此组。 */
    for(unsigned step=1;!paused && step<=3;step++) {
        char value[8];snprintf(value,sizeof(value),"%u",step);
        write_path("/sys/module/gpgpu_accel/parameters/fail_probe_step",value);
        int f=open("/sys/bus/pci/drivers/gpgpu_accel/bind",O_WRONLY);REQUIRE(f>=0);
        REQUIRE(write(f,"0000:00:04.0",12)==-1);close(f);
    }
    write_path("/sys/bus/pci/drivers/gpgpu_accel/bind","0000:00:04.0");clean();
    puts(paused?"复审 暂停调度时解绑/排队job错误终态/最后引用回收通过":
        "3F pending拔除/保留VMA及dma-buf/错误fence/三个probe unwind/重新绑定通过");
}

/* 这个用例比unbind更强：成功fence fd独活时卸载整个驱动模块，再查状态。
 * 能抓到名称ops或lockdep class key仍借用模块内存的问题；clean先排除
 * BO/job/module引用未放导致的合法busy，不能用强制rmmod绕过保活机制。 */
static void fence_unload(void)
{
    int fd = open_device();
    struct bo a = create(fd, 4096), b = create(fd, 4096);
    bind_pair(fd, a, b);
    uint32_t h = copy_async(fd, 0x10000, 0x20000, 4);
    int fence = export_fence(fd, h);

    REQUIRE(!wait_sync(fd, h));
    destroy(fd, a);destroy(fd, b);close(fd);clean();
    /* 设备/BO/job已经结束，只有用户的完成快照还在。该fd不能阻止卸载，
     * 卸载后SYNC_IOC_FILE_INFO也不能再调用驱动模块中的ops或scheduler指针。 */
    int result = -1;
    for (unsigned retry=0; retry<100; retry++) {
        result = system("rmmod gpgpu_accel 2>/dev/null");
        if (!result) break;
        usleep(10000);
    }
    REQUIRE(!result);
    REQUIRE(!fd_status(fence));
    close(fence);
    REQUIRE(!system("modprobe gpgpu_accel"));clean();
    puts("复审 保留sync_file跨模块卸载/查询/重新加载通过");
}
/* 完整套件在每项间归零，避免上个失败残留造成下个误判；单项模式供host
 * 脚本安排trace启停与模块卸载。未知参数拒绝，不能静默跳过测试却报成功。 */
int main(int argc,char **argv)
{
    REQUIRE(argc==3 || argc==4);node=argv[1];root=argv[2];clean();
    if(argc==4) {
        if (!strcmp(argv[3],"--unplug-only")) unplug(false);
        else if (!strcmp(argv[3],"--fence-unload-only")) fence_unload();
        else REQUIRE(!strcmp(argv[3],"--clean"));
        return 0;
    }
    reset_semantics();failures();prime_cpu_order();budgets();pt_budget();killed();unplug(false);unplug(true);clean();
    puts("阶段 3F 生命周期/恢复/配额验收通过");return 0;
}
