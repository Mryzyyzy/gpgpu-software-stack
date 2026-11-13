/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_USERPTR_H
#define GPGPU_USERPTR_H
#include "gpgpu_vm.h"
#include <linux/mmu_notifier.h>
#include <drm/drm_file.h>
/* file 的范围表只持 mmgrab，不保活 mm_users；exec/退出不会遗留一个活 mm。
 * userptr_lock 串行化表操作；每范围 lease_lock 只在不持 mmap_lock 时获取。
 * 最小实现不缓存 PFN：每次 COPY 都重新 HMM/短 pin，queued/planned 从不持 userptr。
 */
struct gpgpu_userptr {
    struct list_head link; /* ctx->userptrs的节点；范围保留/普通VM_BIND共用submit锁。 */
    struct mmu_interval_notifier notifier; /* MM撤销CPU映射之前，等待本范围的设备租期收尾。 */
    struct mutex lease_lock; /* 同时保护read_retry后的PFN有效性与整个设备访问窗口。 */
    struct gpgpu_accel *gpu; /* ctx保证设备对象存活；硬件可访问性另由drm_dev_enter保证。 */
    struct mm_struct *mm; /* 登记时的地址空间；仅mmgrab，不阻止进程退出/exec。 */
    u64 start, bytes; /* 用户CPU VA范围，同时保留为GPUVA；不是DMA或BAR物理地址。 */
    u32 id, perms; /* file私有、不复用的ID；perms是授权上限，不替代当前VMA权限。 */
};
/* 下列ioctl回调由DRM核心提供已经复制好的参数，不能把data再当用户指针。
 * REGISTER只建元数据/notifier；QUERY只返回能力和限额，二者都不提前pin。
 * COPY同步拥有本次pin/DMA/临时根，成功与错误返回前都撤销硬件可达性。
 * UNREGISTER/fini先等待ioctl范围表互斥，再移除notifier，避免回调访问已释放up。 */
bool gpgpu_userptr_supported(struct gpgpu_accel *);
int gpgpu_userptr_query(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_register(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_unregister(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_copy(struct drm_device *, void *, struct drm_file *);
void gpgpu_userptr_fini(struct gpgpu_file *);
bool gpgpu_userptr_overlap(struct gpgpu_file *, u64, u64);
int gpgpu_userptr_copy_job(struct gpgpu_file *, struct drm_file *,
                           struct gpgpu_vm_image *, u64, u64, u64);
#endif
