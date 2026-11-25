/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_USERPTR_H
#define GPGPU_USERPTR_H

#include "gpgpu_vm.h"
#include <linux/mmu_notifier.h>
#include <drm/drm_file.h>

struct gpgpu_fault_lease;

/*
 * file 的范围表只持 mmgrab，不保活 mm_users；worker 补页才 mmget_not_zero。
 * 锁：
 *   - userptr_lock 串行化表操作和同步 COPY；
 *   - lease_lock 保护物理租期与 notifier 撤销。
 * 每次 COPY 重新 HMM/短 pin；queued/planned 不保留已释放的 userptr backing。
 * 主动 COPY 持 lease 直到撤销；DEMAND 等待不持 lease，允许 worker/notifier 推进。
 */
struct gpgpu_userptr {
    struct kref ref;   /* 注册表持有一份；注销预取消临时 get，放 submit 锁后仍安全借用 */
    struct list_head link;   /* ctx->userptrs 节点；范围保留/普通 VM_BIND 共用 submit 锁 */
    struct mmu_interval_notifier notifier;   /* CPU 撤销映射前停止旧访问；DEMAND 不等待 fence */
    struct mutex lease_lock;   /* 序号复查/补 PTE/停止回收的共同互斥 */
    struct gpgpu_accel *gpu;   /* ctx 保证设备对象存活；硬件可达性另由 drm_dev_enter 保证 */
    struct mm_struct *mm;   /* 登记时的地址空间；仅 mmgrab，不阻止进程退出/exec */
    u64 start, bytes;   /* 用户 CPU VA 范围，同时保留为 GPUVA；不是 DMA/BAR 物理地址 */
    u32 id, perms;   /* file 私有、不复用的 ID；perms 是授权上限，不替代当前 VMA 权限 */
    struct gpgpu_fault_lease *active;   /* lease_lock 保护；回调暂停/撤销，注销与 mm 退出取消 */
    atomic64_t generation;   /* CPU backing 每次失效递增，与 file 私有 ID 分开 */
    bool dying;   /* 撤销/最后回收置位；run/worker 用 READ_ONCE 门禁 */
};

/*
 * 下列 ioctl 回调由 DRM 核心提供已经复制好的参数，不能把 data 再当用户指针。
 * REGISTER 只建元数据/notifier；QUERY 只返回能力和限额；二者都不提前 pin。
 * COPY 同步拥有本次 pin/DMA/临时根，成功与错误返回前都撤销硬件可达性。
 * UNREGISTER 先取引用/取消，再等范围互斥移除；fini 无并发 ioctl，排空 notifier 再放引用。
 */
bool gpgpu_userptr_supported(struct gpgpu_accel *);
int gpgpu_userptr_query(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_register(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_unregister(struct drm_device *, void *, struct drm_file *);
int gpgpu_userptr_copy(struct drm_device *, void *, struct drm_file *);
void gpgpu_userptr_fini(struct gpgpu_file *);
bool gpgpu_userptr_overlap(struct gpgpu_file *, u64, u64);

/*
 * 接管 submit 锁。active_up 非 NULL 时，准备完成后取得 lease 并保持到返回，
 * caller 撤根/unpin 后解锁；DEMAND 传 NULL，enter_idx 传入发布阶段 SRCU 的
 * 所有权。返回负数表示未发布，调用者负责已取得的临时资源。
 */
int gpgpu_userptr_copy_job(struct gpgpu_file *, struct drm_file *,
                           struct gpgpu_vm_image *, u64, u64, u64, unsigned, int,
                           struct gpgpu_userptr *, unsigned long);

#endif   /* GPGPU_USERPTR_H */
