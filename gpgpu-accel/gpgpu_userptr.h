/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_USERPTR_H
#define GPGPU_USERPTR_H
#include "gpgpu_vm.h"
#include <linux/mmu_notifier.h>
#include <drm/drm_file.h>
struct gpgpu_fault_lease;
/* file的范围表只持mmgrab，不保活mm_users；worker补页才mmget_not_zero。
 * userptr_lock串行化表操作/同步COPY，lease_lock保护物理租期与notifier撤销。
 * 每次COPY重新HMM/短pin，queued/planned不保留已释放的userptr backing。
 * 主动COPY持lease直到撤销；DEMAND等待不持lease，允许worker/notifier推进。
 */
struct gpgpu_userptr {
    struct kref ref; /* 注册表拥有一份；注销预取消临时get，放submit锁后仍安全借用。 */
    struct list_head link; /* ctx->userptrs的节点；范围保留/普通VM_BIND共用submit锁。 */
    struct mmu_interval_notifier notifier; /* CPU撤销映射前停止旧访问；DEMAND不等待fence。 */
    struct mutex lease_lock; /* 序号复查/补PTE/停止回收的共同互斥，不跨HMM申请mmap锁。 */
    struct gpgpu_accel *gpu; /* ctx保证设备对象存活；硬件可访问性另由drm_dev_enter保证。 */
    struct mm_struct *mm; /* 登记时的地址空间；仅mmgrab，不阻止进程退出/exec。 */
    u64 start, bytes; /* 用户CPU VA范围，同时保留为GPUVA；不是DMA或BAR物理地址。 */
    u32 id, perms; /* file私有、不复用的ID；perms是授权上限，不替代当前VMA权限。 */
    struct gpgpu_fault_lease *active; /* lease_lock保护；回调暂停/撤销，注销与mm退出取消。 */
    atomic64_t generation; /* CPU backing每次失效递增，与file私有、不复用ID分开。 */
    bool dying; /* 撤销/最后回收置位；run/worker用READ_ONCE门禁，注销或mm退出后不再安装。 */
};
/* 下列ioctl回调由DRM核心提供已经复制好的参数，不能把data再当用户指针。
 * REGISTER只建元数据/notifier；QUERY只返回能力和限额，二者都不提前pin。
 * COPY同步拥有本次pin/DMA/临时根，成功与错误返回前都撤销硬件可达性。
 * UNREGISTER先取引用/取消，再等范围互斥移除；fini无并发ioctl，均排空notifier再放引用。 */
bool gpgpu_userptr_supported(struct gpgpu_accel *);
int gpgpu_userptr_query(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_register(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_unregister(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_copy(struct drm_device *, void *, struct drm_file *);
void gpgpu_userptr_fini(struct gpgpu_file *);
bool gpgpu_userptr_overlap(struct gpgpu_file *, u64, u64);
/* 接管submit锁。active_up非NULL时，准备完成后取得lease并保持到返回，
 * caller撤根/unpin后解锁；DEMAND传NULL，enter_idx传入发布阶段SRCU的所有权。 */
int gpgpu_userptr_copy_job(struct gpgpu_file *, struct drm_file *,
                           struct gpgpu_vm_image *, u64, u64, u64, unsigned, int,
                           struct gpgpu_userptr *, unsigned long);
#endif
