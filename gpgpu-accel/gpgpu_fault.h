/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_FAULT_H
#define GPGPU_FAULT_H
#include "gpgpu_userptr.h"
#include "../include/hw/gpgpu_abi_v3.h"

/* 一个任务的短租期：同步DEMAND借用ioctl栈，异步managed由job持有heap对象。
 * fault_slot限制全设备一个名额，异步范围额外持kref；IRQ只排工作。detach先在ring_lock下
 * 摘指针，再cancel_work_sync，最后才释放数组和up，故无需在IRQ分配对象。
 * pages[i]!=NULL表示租期持有该页：SYSTEM为pin/map，PRIVATE为get_page引用；
 * PRIVATE无DMA映射。DMA地址0也可能有效，不能用
 * dma[i]==0判空。所有页只保留到本任务终态，不留在planned或后续job中。
 */
struct gpgpu_fault_lease {
    struct gpgpu_userptr *up;
    struct gpgpu_file *ctx;
    struct gpgpu_vm_image *image;
    struct page **pages;
    dma_addr_t *dma;
    bool *writable; /* managed逐页记录真实写租期；只读页不能按范围WRITE上限盲目标脏。 */
    u64 first, bytes, last_token, prefetch_end; /* prefetch_end只由唯一fault worker读写。 */
    unsigned n;
    bool prepare_on_start; /* 新能力：只在未安装的任务私有根上准备，范围不超64页。 */
    u64 prepare_deadline_ns; /* 仅准备阶段使用，失败不延期COMPUTE或repair watchdog。 */
    bool started; /* run_job开始后才需要撤根；未发布回滚不能等待remove的SRCU。 */
    bool compute; /* COMPUTE由真实fault的R/W位验证授权，COPY保持原方向契约。 */
    bool private; /* 显式请求按需迁入；已驻留PRIVATE即使未设置此位也按真实backing映射。 */
    unsigned prefetch; /* 1/4/16页：必需页先修，可选邻页失败不改变必需页结果。 */
    bool write, cancelled; /* lease_lock保护；cancel后绝不能再安装/恢复。 */
    u64 generation, start_generation; /* 物理快照/调度时观察的范围代次，不能替代设备epoch。 */
    u64 trace_seq, trace_token, trace_epoch; /* 最后已发布页表的诊断身份；不参与授权决定。 */
    u8 resume_record[GPGPU_V3_FAULT_BYTES]; /* notifier暂停的完整身份；不含可由用户伪造的DMA地址。 */
    bool resume_pending; /* lease_lock保护，空根撤销已ACK、待后台复查VMA并恢复原游标。 */
};

/* 异步job持有heap lease和范围kref；finish必须先排空worker再unpin，最后signal。 */
struct gpgpu_fault_lease *gpgpu_userptr_prepare(struct gpgpu_file *, struct drm_file *, u32, u32);
bool gpgpu_userptr_stop_async(struct gpgpu_accel *);
void gpgpu_userptr_finish(struct gpgpu_fault_lease *);

#define GPGPU_FAULT_RING_BYTES (GPGPU_V3_FAULT_MAX_ENTRIES * GPGPU_V3_FAULT_BYTES)
int gpgpu_fault_init(struct gpgpu_accel *);
void gpgpu_fault_fini(struct gpgpu_accel *);
void gpgpu_fault_reset(struct gpgpu_accel *); /* ring_lock内，engine reset之后重新配置。 */
void gpgpu_fault_kick(struct gpgpu_accel *); /* IRQ/poll共用，仅排工作。 */
static inline void gpgpu_fault_slot_put(struct gpgpu_accel *gpu)
{
    up(&gpu->fault_slot);
}
void gpgpu_fault_detach(struct gpgpu_fault_lease *);
bool gpgpu_fault_matches(struct gpgpu_accel *, struct gpgpu_fault_lease *, const u8 *);
bool gpgpu_fault_live(struct gpgpu_accel *, const u8 *);
void gpgpu_fault_abort(struct gpgpu_accel *, struct gpgpu_vm_image *, int);
void gpgpu_fault_abort_record(struct gpgpu_accel *, const u8 *, int);
struct dma_fence *gpgpu_fault_capture(struct gpgpu_accel *);
void gpgpu_fault_cancel(struct gpgpu_accel *, struct dma_fence *, int);
void gpgpu_userptr_trace(struct gpgpu_fault_lease *, const u8 *, unsigned, u64, int);
int gpgpu_userptr_prefetch_start(struct gpgpu_fault_lease *);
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
