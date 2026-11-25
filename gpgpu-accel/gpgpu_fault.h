/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_FAULT_H
#define GPGPU_FAULT_H

#include "gpgpu_userptr.h"
#include "../include/hw/gpgpu_abi_v3.h"

/*
 * 一个任务的短租期：
 *   - 同步 DEMAND 借用 ioctl 栈；异步 managed 由 job 持有 heap 对象；
 *   - fault_slot 限制全设备一个名额；异步范围额外持 kref；
 *   - IRQ 只排工作；detach 先在 ring_lock 下摘指针，再 cancel_work_sync，
 *     最后才释放数组和 up，因此 IRQ 路径不做分配；
 *   - pages[i] != NULL 表示租期持有该页：SYSTEM 为 pin/map，PRIVATE 为
 *     get_page 引用；PRIVATE 没有 DMA 映射；
 *   - DMA 地址 0 也可能有效，不能用 dma[i] == 0 判空；
 *   - 所有页只保留到本任务终态，不留在 planned 或后续 job 中。
 */
struct gpgpu_fault_lease {
    struct gpgpu_userptr *up;   /* 所属 userptr 注册范围 */
    struct gpgpu_file *ctx;   /* 提交者 context */
    struct gpgpu_vm_image *image;   /* 本次任务使用的 VM 快照 */
    struct page **pages;   /* 已固定/引用的页数组 */
    dma_addr_t *dma;   /* 每页的 DMA 地址；PRIVATE 页无映射 */
    bool *writable;   /* managed 逐页记录真实写租期；只读页不能盲目标脏 */
    /* 范围、token、预取终点；prefetch_end 仅 worker 读写。 */
    u64 first, bytes, last_token, prefetch_end;
    unsigned n;   /* 页数 */
    bool prepare_on_start;   /* 只在未安装的任务私有根上准备，范围不超 64 页 */
    u64 prepare_deadline_ns;   /* 仅准备阶段使用，失败不延期 COMPUTE/repair watchdog */
    bool started;   /* run_job 开始后才需要撤根；未发布回滚不能等待 remove 的 SRCU */
    bool compute;   /* COMPUTE 用 fault 的 R/W 位验证授权；COPY 保持方向契约 */
    bool private;   /* 显式请求按需迁入；已驻留 PRIVATE 仍按真实 backing 映射 */
    unsigned prefetch;   /* 1/4/16 页：必需页先修，可选邻页失败不影响必需页 */
    bool write, cancelled;   /* lease_lock 保护；cancel 后不能再安装/恢复 */
    u64 generation, start_generation;   /* 物理快照/调度时观察的范围代次 */
    u64 trace_seq, trace_token, trace_epoch;   /* 最后已发布页表的诊断身份 */
    /* notifier 暂停的完整身份；不含用户可伪造的 DMA 地址。 */
    u8 resume_record[GPGPU_V3_FAULT_BYTES];
    bool resume_pending;   /* lease_lock 保护；空根撤销已 ACK，待后台复查 VMA 并恢复 */
};

/* 异步 job 持有 heap lease 和范围 kref；finish 必须先排空 worker 再 unpin，最后 signal。 */
struct gpgpu_fault_lease *gpgpu_userptr_prepare(struct gpgpu_file *, struct drm_file *, u32, u32);
bool gpgpu_userptr_stop_async(struct gpgpu_accel *);
void gpgpu_userptr_finish(struct gpgpu_fault_lease *);

#define GPGPU_FAULT_RING_BYTES (GPGPU_V3_FAULT_MAX_ENTRIES * GPGPU_V3_FAULT_BYTES)

/* fault queue 生命周期 */
int gpgpu_fault_init(struct gpgpu_accel *);
void gpgpu_fault_fini(struct gpgpu_accel *);
void gpgpu_fault_reset(struct gpgpu_accel *);   /* ring_lock 内，engine reset 之后重新配置 */
void gpgpu_fault_kick(struct gpgpu_accel *);   /* IRQ/poll 共用，仅排工作 */

/* 归还全设备唯一的 fault slot；允许 job 回收线程跨线程 up。 */
static inline void gpgpu_fault_slot_put(struct gpgpu_accel *gpu)
{
    up(&gpu->fault_slot);
}

/* 取消/匹配/恢复内部接口 */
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

extern bool gpgpu_fault_poll_only;   /* true 时只屏蔽 fault IRQ，仍由 2 ms 轮询发现 */

/* 以下为驱动内部维护/诊断接口，不扩展稳定 UAPI。 */
int gpgpu_fault_quiesce(struct gpgpu_fault_lease *);
int gpgpu_fault_resume(struct gpgpu_fault_lease *);
int gpgpu_fault_job_start(struct gpgpu_accel *, struct gpgpu_vm_image *);
bool gpgpu_fault_snapshot(struct gpgpu_accel *, struct gpgpu_fault_lease *, u8 *);
void gpgpu_fault_gate(struct gpgpu_accel *, unsigned stage);
bool gpgpu_fault_take_injection(struct gpgpu_accel *, int code);
bool gpgpu_userptr_probe_nonblock(struct gpgpu_fault_lease *);

#endif   /* GPGPU_FAULT_H */
