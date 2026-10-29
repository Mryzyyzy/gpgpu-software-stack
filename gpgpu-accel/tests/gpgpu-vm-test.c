#include "gpgpu-test.h"
/* 普通用户正式GPUVA接口验收，不启用root TEST_JOB。每项同时检查数据、
 * 权限/错误以及旧引用，不能用ioctl被接受替代真实设备计算结果。 */

/* 两次独立open对应不同页表；同VA数据不同证明不是靠VA数值全局区分进程。
 * 随后逐项改输入验证batch回滚、部分UNMAP、权限降级和backing别名。 */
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
/* 让GPU机器码自己生成非法地址/写只读页，绕开主机COPY范围预检，
 * 验证真正执行阶段的隔离；受害者数据不变，攻击者FAULT，其他旧ctx LOST。 */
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

/* 不在操作间插CPU wait：旧代码写17，REMAP后新代码写29，各自结果都COPY保存。
 * 提前关闭代码handle，再逆序等待，能发现页表快照/BO提前释放或换根越序。 */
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
/* 真正跨设备import，SG里的DMA地址必须是importer视角；映射完成后关闭
 * exporter的handle/fd，再做GPUVA COPY，证明VM/attachment正确保活共享页。 */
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
    /* 每次故障后重新跑basic，验证新open可用，而不是只证明错误能被检测。 */
    const char *node=argc>1?argv[1]:"/dev/accel/accel0";
    basic(node);compute_bind_order(node);malicious(node,false);basic(node);malicious(node,true);basic(node);
    if (argc>2) imported_gpuva(node,argv[2]);
    puts("阶段 3E 正式 GPUVA 验收通过");return 0;
}
