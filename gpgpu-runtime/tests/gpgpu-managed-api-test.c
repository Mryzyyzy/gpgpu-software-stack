// SPDX-License-Identifier: MIT
/* 无设备契约测试：检验runtime公开API的范围/部分成功/方向编码。这里模拟ioctl，
 * 不声称真实MM迁移；内核TO_RAM/TO_VRAM由完整guest门禁另行验证。 */
#define ioctl managed_mock_ioctl
#include "../gpgpu_runtime.c"
#undef ioctl
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
static unsigned calls, fail_at, expected_op;
static int ioctl_error; /* 模拟真实权限/版本拒绝，不混为设备I/O故障。 */
int managed_mock_ioctl(int fd, unsigned long op, ...)
{
    (void)fd; assert(op==DRM_IOCTL_GPGPU_MIGRATE);
    va_list ap; va_start(ap,op); struct drm_gpgpu_migrate *a=va_arg(ap,void *); va_end(ap);
    calls++; if(ioctl_error) { errno=ioctl_error; return -1; }
    assert(a->size==112 && a->version==GPGPU_ACCEL_UAPI_VERSION && !a->reserved);
    assert(a->op==expected_op && !a->migrated && !a->resident && !a->h2d_bytes && !a->d2h_bytes);
    if(a->op!=GPGPU_MIGRATE_QUERY) {
        assert(a->flags==(expected_op==GPGPU_MIGRATE_TO_VRAM?GPGPU_MIGRATE_ALLOW_SYSTEM:0));
        struct drm_gpgpu_migrate_page *result=(void *)(uintptr_t)a->results_ptr;
        for(unsigned i=0;i<a->count;i++) {
            result[i].status=calls==fail_at?-ENOMEM:0;
            result[i].state=expected_op==GPGPU_MIGRATE_TO_VRAM?GPGPU_PAGE_GPU:GPGPU_PAGE_CPU;
        }
    }
    a->quota_bytes=64*4096; a->resident=3; a->h2d_bytes=5*4096; a->d2h_bytes=2*4096;
    return 0;
}
int main(void)
{
    struct managed_block block={.offset=0,.bytes=4*4096};
    gpgpu_device d={.managed=(void *)0x100000,.managed_bytes=8*4096,.managed_owned=true,
        .managed_blocks=&block,.accel_caps=GPGPU_ACCEL_CAP_PRIVATE_MIGRATE|GPGPU_ACCEL_CAP_PRIVATE_POLICY};
    assert(!pthread_mutex_init(&d.lock,NULL)); gpgpu_managed_stats out;
    /* 归CPU必须编码TO_RAM且不带ALLOW_SYSTEM；按1页拆三窗口，完整返回CPU页数。 */
    expected_op=GPGPU_MIGRATE_TO_RAM;
    assert(gpgpuManagedPrefetch(&d,d.managed,3*4096,GPGPU_MANAGED_SYSTEM,1,&out)==GPGPU_STATUS_OK);
    assert(calls==3&&out.processed_pages==3&&out.system_pages==3&&!out.failed_pages);
    /* arena虽然有8页，但应用只Alloc了4页；不能用剩余空洞获取迁移授权。 */
    calls=0;
    assert(gpgpuManagedPrefetch(&d,(char *)d.managed+4*4096,4096,GPGPU_MANAGED_PRIVATE,4,&out)==GPGPU_STATUS_INVALID);
    assert(!calls);
    assert(gpgpuManagedPrefetch(&d,d.managed,4095,GPGPU_MANAGED_PRIVATE,4,&out)==GPGPU_STATUS_INVALID);
    assert(gpgpuManagedPrefetch(&d,d.managed,4096,GPGPU_MANAGED_PRIVATE,2,&out)==GPGPU_STATUS_INVALID);
    /* 后一窗口失败不能抹去前一窗口的成功，也不能继续偷偷迁第三页。 */
    expected_op=GPGPU_MIGRATE_TO_VRAM;fail_at=2;
    assert(gpgpuManagedPrefetch(&d,d.managed,3*4096,GPGPU_MANAGED_PRIVATE,1,&out)==GPGPU_STATUS_NO_MEMORY);
    assert(calls==2&&out.processed_pages==2&&out.private_pages==1&&out.failed_pages==1);
    expected_op=GPGPU_MIGRATE_QUERY;fail_at=0;calls=0;
    assert(gpgpuManagedQuery(&d,&out)==GPGPU_STATUS_OK);
    assert(calls==1&&out.quota_bytes==64*4096&&out.resident_pages==3&&out.h2d_bytes==5*4096&&out.d2h_bytes==2*4096);
    /* 已接受的任务若导出完成fd失败，jobs可能为空但device已LOST。
     * 不能因为链表为空就再次允许分配/迁移/计算；这些操作均不能发新ioctl。 */
    d.lost=true; calls=0;
    void *new_block=(void *)1;
    assert(gpgpuManagedAlloc(&d,4096,&new_block)==GPGPU_STATUS_DEVICE_LOST);
    assert(new_block==NULL && !calls && d.managed_blocks==&block && block.next==NULL);
    assert(gpgpuManagedQuery(&d,&out)==GPGPU_STATUS_DEVICE_LOST && !calls);
    assert(gpgpuManagedPrefetch(&d,d.managed,4096,GPGPU_MANAGED_SYSTEM,1,&out)==GPGPU_STATUS_DEVICE_LOST && !calls);
    assert(gpgpuDeviceSynchronize(&d)==GPGPU_STATUS_DEVICE_LOST && !calls);
    gpgpu_buffer kernel={.dev=&d,.size=4};
    gpgpu_launch_info info={.kernel=&kernel,.grid={1,1,1},.block={1,1,1}};
    uint64_t args[8]={0}; gpgpu_job job;
    assert(gpgpuLaunchManaged(&d,&info,args,1,&job)==GPGPU_STATUS_DEVICE_LOST && !calls);
    assert(gpgpuManagedRegister(&d,d.managed,4096)==GPGPU_STATUS_DEVICE_LOST && !calls);
    d.lost=false;
    /* 新准备能力必须协商，且64页上限针对整登记范围；runtime不能悄悄
     * 改为只准备其中一段，更不能缺能力时改走普通demand而假称成功。 */
    d.accel_caps=0;calls=0;
    assert(gpgpuLaunchManagedStart(&d,&info,args,GPGPU_MANAGED_SYSTEM,&job)==GPGPU_STATUS_INVALID&&!calls);
    d.accel_caps=GPGPU_ACCEL_CAP_PREFETCH_ON_START;d.managed_bytes=65*4096;
    assert(gpgpuLaunchManagedStart(&d,&info,args,GPGPU_MANAGED_SYSTEM,&job)==GPGPU_STATUS_INVALID&&!calls);
    d.managed_bytes=8*4096;
    assert(gpgpuLaunchManagedStart(&d,&info,args,(gpgpu_managed_target)2,&job)==GPGPU_STATUS_INVALID&&!calls);
    d.accel_caps=GPGPU_ACCEL_CAP_PRIVATE_MIGRATE|GPGPU_ACCEL_CAP_PRIVATE_POLICY;
    /* 权限、跨mm、地址宽度和缺能力是调用条件错误，不应被压成不明IO错误。 */
    const int denied[]={EPERM,EXDEV,ERANGE,EOPNOTSUPP};
    for(unsigned i=0;i<sizeof(denied)/sizeof(denied[0]);i++) {
        ioctl_error=denied[i];
        assert(gpgpuManagedQuery(&d,&out)==GPGPU_STATUS_INVALID && !d.lost);
    }
    ioctl_error=0;
    d.accel_caps=0; calls=0;
    assert(gpgpuManagedQuery(&d,&out)==GPGPU_STATUS_INVALID&&!calls);
    pthread_mutex_destroy(&d.lock);
    puts("runtime managed契约通过：SYSTEM方向/范围空洞/部分成功/预算查询/缺能力拒绝");
    return 0;
}
