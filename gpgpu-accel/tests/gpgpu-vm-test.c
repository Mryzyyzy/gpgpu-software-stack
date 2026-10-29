// SPDX-License-Identifier: MIT
/* 正式 UAPI 验收：不使用 TEST_JOB、不提交 DMA 地址，不用 CPU memcpy 冒充设备 COPY。 */
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/gpgpu_accel.h>

#define INIT(a) .size = sizeof(a), .version = GPGPU_ACCEL_UAPI_VERSION
#define RW (GPGPU_ACCEL_PERM_READ | GPGPU_ACCEL_PERM_WRITE)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "第 %d 行失败: %s (errno=%d)\n", __LINE__, #x, errno); exit(1); } } while (0)
struct bo { uint32_t h; unsigned char *map; size_t bytes; };

static struct bo create(int fd, size_t n)
{
    struct drm_gpgpu_bo_create a = { INIT(a), .bytes = n, .domain = GPGPU_ACCEL_DOMAIN_SYSTEM };
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &a));
    struct drm_gpgpu_bo_mmap_offset m = { INIT(m), .handle = a.handle };
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_BO_MMAP_OFFSET, &m));
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
    REQUIRE(p != MAP_FAILED);
    return (struct bo) {a.handle, p, n};
}
static void cpu(int fd, struct bo b, bool fini)
{
    struct drm_gpgpu_cpu_access a = { INIT(a), .handle = b.h,
        .access = GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE,
        .timeout_ns = fini ? 0 : 5000000000ULL };
    REQUIRE(!ioctl(fd, fini ? DRM_IOCTL_GPGPU_CPU_FINI : DRM_IOCTL_GPGPU_CPU_PREP, &a));
}
static uint32_t sync_new(int fd)
{
    struct drm_syncobj_create a = {0};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &a)); return a.handle;
}
static int wait_sync(int fd, uint32_t h)
{
    struct drm_syncobj_handle a = {.handle=h, .flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &a));
    struct pollfd p = {.fd=a.fd, .events=POLLIN};
    REQUIRE(poll(&p, 1, 10000) == 1);
    struct sync_fence_info leaf[8];
    struct sync_file_info info = {.num_fences=8, .sync_fence_info=(uintptr_t)leaf};
    REQUIRE(!ioctl(a.fd, SYNC_IOC_FILE_INFO, &info));
    int result = 0;
    for (unsigned i=0; i<info.num_fences; i++) if (leaf[i].status < 0) result = leaf[i].status;
    close(a.fd);
    struct drm_syncobj_destroy d = {.handle=h};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d)); return result;
}
static uint32_t bind_async(int fd, struct drm_gpgpu_bind_op *ops, unsigned n)
{
    uint32_t h = sync_new(fd);
    struct drm_gpgpu_vm_bind a = {INIT(a), .ops_ptr=(uintptr_t)ops, .op_count=n, .out_syncobj=h};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_VM_BIND, &a)); return h;
}
static void bind_wait(int fd, struct drm_gpgpu_bind_op *op, unsigned n)
{ REQUIRE(!wait_sync(fd, bind_async(fd, op, n))); }
static uint32_t copy_async(int fd, uint64_t src, uint64_t dst, size_t bytes)
{
    uint32_t h=sync_new(fd);
    struct drm_gpgpu_copy a = {INIT(a), .src_gpuva=src, .dst_gpuva=dst, .bytes=bytes, .out_syncobj=h};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_COPY, &a)); return h;
}
static struct drm_gpgpu_bind_op mapping(struct bo b, uint64_t va, unsigned perms)
{ return (struct drm_gpgpu_bind_op) {.gpuva=va, .bytes=b.bytes, .handle=b.h, .op=GPGPU_ACCEL_BIND_MAP, .perms=perms}; }
static void destroy(int fd, struct bo b)
{
    struct drm_gem_close a = {.handle=b.h};
    munmap(b.map, b.bytes); REQUIRE(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &a));
}
static void basic(const char *node)
{
    int fd=open(node, O_RDWR | O_CLOEXEC), second=open(node, O_RDWR | O_CLOEXEC);
    REQUIRE(fd>=0 && second>=0);
    struct bo a=create(fd, 12288), b=create(fd, 12288), dst=create(fd, 12288), other=create(second, 12288);
    cpu(fd,a,0); memset(a.map,0x19,a.bytes); cpu(fd,a,1);
    cpu(fd,b,0); memset(b.map,0x73,b.bytes); cpu(fd,b,1);
    cpu(second,other,0); memset(other.map,0x44,other.bytes); cpu(second,other,1);
    struct drm_gpgpu_bind_op ops[]={mapping(a,0x10000,RW),mapping(dst,0x20000,RW)};
    bind_wait(fd,ops,2);
    struct drm_gpgpu_bind_op om=mapping(other,0x10000,RW);
    bind_wait(second,&om,1); /* 两个 context 相同 GPUVA 不得串页表/TLB。 */
    REQUIRE(!wait_sync(fd,copy_async(fd,0x10000,0x20000,a.bytes)));
    cpu(fd,dst,0); REQUIRE(dst.map[0]==0x19 && dst.map[12287]==0x19); cpu(fd,dst,1);
    cpu(second,other,0); REQUIRE(other.map[0]==0x44); cpu(second,other,1);

    /* 错 batch 的第一项本来能成功；第二项非法必须使整个 batch 不发布。 */
    struct drm_gpgpu_bind_op bad[]={mapping(b,0x10000,RW),mapping(b,0x90001,RW)};
    bad[0].op=GPGPU_ACCEL_BIND_REMAP;
    struct drm_gpgpu_vm_bind req={INIT(req),.ops_ptr=(uintptr_t)bad,.op_count=2};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==EINVAL);
    /* 协议坏输入不能修改计划或发布 fence：逐项改变，避免误把另一项校验当通过。 */
    req.ops_ptr=1;
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==EFAULT);
    req.ops_ptr=(uintptr_t)bad;req.op_count=65;
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==EINVAL);
    req.op_count=1;bad[0]=mapping(b,0x10000,RW);
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==EEXIST);
    bad[0]=mapping(b,0xfffffffffffff000ULL,RW);
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==EINVAL);
    bad[0]=mapping(b,0x90000,GPGPU_ACCEL_PERM_WRITE);
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==EINVAL);
    bad[0]=mapping(b,0x90000,RW);req.reserved2=1;
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==EINVAL);
    bad[0]=mapping(b,0x10000,RW);bad[0].op=GPGPU_ACCEL_BIND_REMAP;
    req.reserved2=0;req.out_syncobj=UINT32_MAX;
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_VM_BIND,&req)==-1 && errno==ENOENT);
    REQUIRE(!wait_sync(fd,copy_async(fd,0x10000,0x20000,4096)));
    cpu(fd,dst,0); REQUIRE(dst.map[0]==0x19); cpu(fd,dst,1);

    /* 前次 COPY -> REMAP -> COPY 连续排队，不在 CPU 上插 wait，验证快照/失效顺序。 */
    uint32_t first=copy_async(fd,0x10000,0x20000,4096);
    struct drm_gpgpu_bind_op replace=mapping(b,0x10000,RW); replace.op=GPGPU_ACCEL_BIND_REMAP;
    uint32_t change=bind_async(fd,&replace,1), last=copy_async(fd,0x10000,0x21000,4096);
    REQUIRE(!wait_sync(fd,last)); REQUIRE(!wait_sync(fd,first)); REQUIRE(!wait_sync(fd,change));
    cpu(fd,dst,0); REQUIRE(dst.map[0]==0x19 && dst.map[4096]==0x73); cpu(fd,dst,1);

    /* 中间页 UNMAP 让框架拆成左右两片；两侧仍有效，中间被预检拒绝。 */
    struct drm_gpgpu_bind_op hole={.gpuva=0x11000,.bytes=4096,.op=GPGPU_ACCEL_BIND_UNMAP};
    bind_wait(fd,&hole,1);
    struct drm_gpgpu_copy c={INIT(c),.src_gpuva=0x11000,.dst_gpuva=0x20000,.bytes=4};
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_COPY,&c)==-1 && errno==EACCES);
    REQUIRE(!wait_sync(fd,copy_async(fd,0x12000,0x22000,4096)));

    /* 权限降级必须清旧 TLB W；不同 VA 别名到同 backing 的重叠也必须拒绝。 */
    replace.perms=GPGPU_ACCEL_PERM_READ;
    bind_wait(fd,&replace,1);
    c.src_gpuva=0x20000; c.dst_gpuva=0x10000;
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_COPY,&c)==-1 && errno==EACCES);
    struct drm_gpgpu_bind_op alias=mapping(dst,0x30000,RW); bind_wait(fd,&alias,1);
    c.src_gpuva=0x20000;c.dst_gpuva=0x30000;
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_COPY,&c)==-1 && errno==EINVAL);
    /* GEM handle 关闭后，映射引用仍保护 BO。 */
    destroy(fd,b);
    REQUIRE(!wait_sync(fd,copy_async(fd,0x10000,0x20000,4)));
    cpu(fd,dst,0); REQUIRE(dst.map[0]==0x73); cpu(fd,dst,1);
    destroy(fd,a);destroy(fd,dst);destroy(second,other);close(second);close(fd);
    puts("VM_BIND batch/拆分/重映射/权限/别名/关闭 handle/双 context 通过");
}
static void malicious(const char *node, bool write_readonly)
{
    int fd=open(node,O_RDWR|O_CLOEXEC), victim=open(node,O_RDWR|O_CLOEXEC);
    REQUIRE(fd>=0 && victim>=0);
    struct bo code=create(fd,4096), secret=create(victim,4096);
    /* lui t0,0x40; lw t1,0(t0); ebreak：攻击者在自己的 GPUVA 0x40000 读受害者映射。 */
    uint32_t words[]={0x000402b7,0x0002a303,0x00100073};
    cpu(fd,code,0);memcpy(code.map,words,sizeof(words));cpu(fd,code,1);
    cpu(victim,secret,0);memset(secret.map,0x5a,secret.bytes);cpu(victim,secret,1);
    struct drm_gpgpu_bind_op x=mapping(code,0x10000,GPGPU_ACCEL_PERM_READ|GPGPU_ACCEL_PERM_EXEC);
    struct drm_gpgpu_bind_op s=mapping(secret,0x40000,RW);
    bind_wait(victim,&s,1);bind_wait(fd,&x,1);
    if (write_readonly) {
        /* 先以 RW 读暖缓存，再降到 R；kernel 的 store 必须被设备拒绝，不能只靠 COPY 预检。 */
        struct bo ro=create(fd,4096);
        struct drm_gpgpu_bind_op r=mapping(ro,0x40000,RW);
        bind_wait(fd,&r,1);
        REQUIRE(!wait_sync(fd,copy_async(fd,0x40000,0x40004,4)));
        r.op=GPGPU_ACCEL_BIND_REMAP;r.perms=GPGPU_ACCEL_PERM_READ;
        bind_wait(fd,&r,1);
        cpu(fd,code,0);((uint32_t *)code.map)[1]=0x0002a023;cpu(fd,code,1); /* sw zero,0(t0) */
        destroy(fd,ro); /* GPUVM 必须继续持有映射引用。 */
    }
    uint32_t h=sync_new(fd);
    struct drm_gpgpu_submit a={INIT(a),.kernel_gpuva=0x10000,.grid={1,1,1},.block={1,1,1},.max_cycles=64,.out_syncobj=h};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_SUBMIT,&a));
    REQUIRE(wait_sync(fd,h)<0);
    struct drm_gpgpu_context_status st={INIT(st)};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_CONTEXT_STATUS,&st));
    REQUIRE(st.state==GPGPU_ACCEL_CONTEXT_FAULT && st.fault_gpuva==0x40000 && st.fault_reason);
    /* reset 取消旧 epoch，但不能破坏受害者 SYSTEM backing；老 context 必须重新打开。 */
    cpu(victim,secret,0); REQUIRE(secret.map[0]==0x5a);cpu(victim,secret,1);
    struct drm_gpgpu_context_status lost={INIT(lost)};
    REQUIRE(!ioctl(victim,DRM_IOCTL_GPGPU_CONTEXT_STATUS,&lost));
    REQUIRE(lost.state==GPGPU_ACCEL_CONTEXT_LOST);
    REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_SUBMIT,&a)==-1 && errno==EIO);
    destroy(fd,code);destroy(victim,secret);close(victim);close(fd);
    puts("恶意 kernel GPUVA 隔离/fault 地址/epoch 取消通过");
}

static void compute_bind_order(const char *node)
{
    int fd=open(node,O_RDWR|O_CLOEXEC);
    REQUIRE(fd>=0);
    struct bo a=create(fd,4096),b=create(fd,4096),out=create(fd,4096),snapshot=create(fd,4096);
    /* lui t0,0x20; addi t1,zero,17/29; sw t1,0(t0); ebreak。代码只通过GPUVA取指。 */
    uint32_t words[]={0x000202b7,0x01100313,0x0062a023,0x00100073};
    cpu(fd,a,0);memcpy(a.map,words,sizeof(words));cpu(fd,a,1);
    words[1]=0x01d00313;
    cpu(fd,b,0);memcpy(b.map,words,sizeof(words));cpu(fd,b,1);
    struct drm_gpgpu_bind_op maps[]={mapping(a,0x10000,GPGPU_ACCEL_PERM_READ|GPGPU_ACCEL_PERM_EXEC),
        mapping(out,0x20000,RW),mapping(snapshot,0x30000,RW)};
    bind_wait(fd,maps,3);
    uint32_t handles[6];
    handles[0]=sync_new(fd);
    struct drm_gpgpu_submit s={INIT(s),.kernel_gpuva=0x10000,.grid={1,1,1},.block={1,1,1},
        .max_cycles=64,.out_syncobj=handles[0]};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_SUBMIT,&s));
    handles[1]=copy_async(fd,0x20000,0x30000,4);
    struct drm_gpgpu_bind_op replace=mapping(b,0x10000,GPGPU_ACCEL_PERM_READ|GPGPU_ACCEL_PERM_EXEC);
    replace.op=GPGPU_ACCEL_BIND_REMAP;handles[2]=bind_async(fd,&replace,1);
    s.out_syncobj=handles[3]=sync_new(fd);
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_SUBMIT,&s));
    struct drm_gpgpu_bind_op unmap={.gpuva=0x10000,.bytes=4096,.op=GPGPU_ACCEL_BIND_UNMAP};
    handles[4]=bind_async(fd,&unmap,1);
    handles[5]=copy_async(fd,0x20000,0x30004,4);
    /* 不插CPU wait就关闭代码handle：旧代码/旧页表必须由各job持有至ACK。 */
    destroy(fd,a);destroy(fd,b);
    for (int i=5;i>=0;i--) REQUIRE(!wait_sync(fd,handles[i]));
    cpu(fd,snapshot,0);
    REQUIRE(((uint32_t *)snapshot.map)[0]==17 && ((uint32_t *)snapshot.map)[1]==29);
    cpu(fd,snapshot,1);
    destroy(fd,out);destroy(fd,snapshot);close(fd);
    puts("COMPUTE/COPY/REMAP/COMPUTE/UNMAP交错及旧代码引用通过");
}
static void imported_gpuva(const char *exporter, const char *importer)
{
    int src=open(exporter,O_RDWR|O_CLOEXEC),dst=open(importer,O_RDWR|O_CLOEXEC);
    REQUIRE(src>=0 && dst>=0);
    struct bo original=create(src,12288),output=create(dst,12288);
    cpu(src,original,0);memset(original.map,0x6b,original.bytes);cpu(src,original,1);
    struct drm_prime_handle prime={.handle=original.h,.flags=DRM_CLOEXEC|DRM_RDWR};
    REQUIRE(!ioctl(src,DRM_IOCTL_PRIME_HANDLE_TO_FD,&prime));
    struct drm_prime_handle imported={.fd=prime.fd};
    REQUIRE(!ioctl(dst,DRM_IOCTL_PRIME_FD_TO_HANDLE,&imported));
    struct bo view={.h=imported.handle,.bytes=original.bytes};
    struct drm_gpgpu_bind_op ops[]={mapping(view,0x10000,GPGPU_ACCEL_PERM_READ),mapping(output,0x20000,RW)};
    bind_wait(dst,ops,2);
    /* 关闭原handle和共享fd，attachment/导入对象/VM仍须保护DMA-mapped SG。 */
    destroy(src,original);close(prime.fd);close(src);
    REQUIRE(!wait_sync(dst,copy_async(dst,0x10000,0x20000,output.bytes)));
    cpu(dst,output,0);
    for (size_t i=0;i<output.bytes;i++) REQUIRE(output.map[i]==0x6b);
    cpu(dst,output,1);
    struct drm_gem_close close_import={.handle=view.h};
    REQUIRE(!ioctl(dst,DRM_IOCTL_GEM_CLOSE,&close_import));
    destroy(dst,output);close(dst);
    puts("跨设备PRIME导入GPUVA/SG页表/原handle与共享fd先关闭通过");
}

int main(int argc,char **argv)
{
    const char *node=argc>1?argv[1]:"/dev/accel/accel0";
    basic(node);compute_bind_order(node);malicious(node,false);basic(node);malicious(node,true);basic(node);
    if (argc>2) imported_gpuva(node,argv[2]);
    puts("阶段 3E 正式 GPUVA 验收通过");return 0;
}
