/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_FAULT_H
#define GPGPU_FAULT_H
#include "gpgpu_userptr.h"
#include "../include/hw/gpgpu_abi_v3.h"

/* 一个同步DEMAND COPY的短租期。ioctl持userptr_lock保活up，fault_mutex保活
 * 全设备唯一lease；IRQ只排工作，不取得会睡眠的锁。detach先在ring_lock下
 * 摘指针，再cancel_work_sync，最后才释放数组和up，故无需在IRQ分配对象。
 * pages[i]!=NULL表示本任务真的pin/map过该页；DMA地址0也可能有效，不能用
 * dma[i]==0判空。所有页只保留到本次COPY终态，不留在planned或后续job中。
 */
struct gpgpu_fault_lease {
    struct gpgpu_userptr *up;
    struct gpgpu_file *ctx;
    struct gpgpu_vm_image *image;
    struct page **pages;
    dma_addr_t *dma;
    u64 first, bytes, last_token;
    unsigned n;
    bool write, cancelled; /* lease_lock保护；cancel后绝不能再安装/恢复。 */
    u64 generation, start_generation; /* 物理快照/调度时观察的范围代次，不能替代设备epoch。 */
    u8 resume_record[GPGPU_V3_FAULT_BYTES]; /* notifier暂停的完整身份；不含可由用户伪造的DMA地址。 */
    bool resume_pending; /* lease_lock保护，空根撤销已ACK、待后台复查VMA并恢复原游标。 */
};

#define GPGPU_FAULT_RING_BYTES (GPGPU_V3_FAULT_MAX_ENTRIES * GPGPU_V3_FAULT_BYTES)
int gpgpu_fault_init(struct gpgpu_accel *);
void gpgpu_fault_fini(struct gpgpu_accel *);
void gpgpu_fault_reset(struct gpgpu_accel *); /* ring_lock内，engine reset之后重新配置。 */
void gpgpu_fault_kick(struct gpgpu_accel *); /* IRQ/poll共用，仅排工作。 */
void gpgpu_fault_detach(struct gpgpu_fault_lease *);
bool gpgpu_fault_matches(struct gpgpu_accel *, struct gpgpu_fault_lease *, const u8 *);
bool gpgpu_fault_live(struct gpgpu_accel *, const u8 *);
void gpgpu_fault_abort(struct gpgpu_accel *, struct gpgpu_vm_image *, int);
void gpgpu_fault_abort_record(struct gpgpu_accel *, const u8 *, int);
struct dma_fence *gpgpu_fault_capture(struct gpgpu_accel *);
void gpgpu_fault_cancel(struct gpgpu_accel *, struct dma_fence *, int);
int gpgpu_userptr_repair(struct gpgpu_fault_lease *, const u8 *);
int gpgpu_userptr_demand(struct gpgpu_file *, struct drm_file *,
                         struct gpgpu_userptr *, struct drm_gpgpu_userptr_copy *);
extern bool gpgpu_fault_poll_only;
/* 以下均为驱动内部维护/诊断，不扩展稳定UAPI。 */
int gpgpu_fault_quiesce(struct gpgpu_fault_lease *);
int gpgpu_fault_resume(struct gpgpu_fault_lease *);
int gpgpu_fault_job_start(struct gpgpu_accel *, struct gpgpu_vm_image *);
bool gpgpu_fault_snapshot(struct gpgpu_accel *, struct gpgpu_fault_lease *, u8 *);
void gpgpu_fault_gate(struct gpgpu_accel *, unsigned stage);
bool gpgpu_fault_take_injection(struct gpgpu_accel *, int code);
bool gpgpu_userptr_probe_nonblock(struct gpgpu_fault_lease *);
#endif
