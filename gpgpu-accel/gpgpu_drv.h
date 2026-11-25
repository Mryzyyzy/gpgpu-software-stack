/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_DRV_H
#define GPGPU_DRV_H

#include <linux/atomic.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <drm/drm_device.h>
#include <drm/drm_mm.h>
#include <drm/gpu_scheduler.h>
#include <linux/kref.h>
#include <linux/idr.h>
#include <linux/completion.h>
#include <linux/semaphore.h>

/* ------------------------------------------------------------------------- */
/* 设备级配额和 BAR0 常量                                                    */
/* ------------------------------------------------------------------------- */

#define GPGPU_BO_MAX_BYTES       (64ULL << 20)   /* 单个 BO 默认最大字节数 */
#define GPGPU_FILE_MAX_BYTES     (128ULL << 20)   /* 每个 file 默认 BO 预算 */
#define GPGPU_SYSTEM_MAX_BYTES   (256ULL << 20)   /* 全局 SYSTEM 对象预算 */
#define GPGPU_FILE_MAX_HANDLES   4096U   /* 每个 file 最大 handle 数 */
#define GPGPU_CPU_TIMEOUT_NS     5000000000ULL   /* CPU_PREP 默认超时：5 秒 */
#define GPGPU_PENDING_LIMIT      128U   /* 每个 file 最大在途 job 数 */
#define GPGPU_REG_CAPS           0x0008U   /* BAR0 能力位；probe/query/诊断共用 */

/* 前向声明：这些对象在别的头文件里定义，drv.h 只保存指针。 */
struct gpgpu_hw_fence;
struct gpgpu_vm_image;
struct gpgpu_fault_lease;
struct gpgpu_private;
struct gpgpu_migration;

/* ------------------------------------------------------------------------- */
/* 统计项                                                                    */
/* ------------------------------------------------------------------------- */

/*
 * 活跃数用于泄漏门禁，累计数用于定位/性能；不能把两种数字混为一谈。
 * 新增统计项放在 GS_COUNT 之前；GS_COUNT 本身不是计数器。
 */
enum gpgpu_stat {
    /* context、job、VM 和 BO 活跃量 */
    GS_CONTEXTS,
    GS_JOBS,
    GS_IMAGES,
    GS_MAPPINGS,
    GS_SYSTEM_BOS,
    GS_VRAM_BOS,
    GS_VRAM_BYTES,
    GS_ATTACHMENTS,
    GS_DMA_MAPS,

    /* 调度和硬件执行累计量 */
    GS_SUBMITTED,
    GS_RUN,
    GS_FINISHED,
    GS_ERRORS,
    GS_IRQ,
    GS_POLL,
    GS_RESETS,
    GS_FULL_RESETS,
    GS_VM_REUSE,
    GS_VM_REPLACE,
    GS_VM_SWITCH,
    GS_DESCRIPTORS,
    GS_DOORBELLS,
    GS_COPY_BYTES,
    GS_RUN_NS,
    GS_TOTAL_NS,

    /* 页表、CPU 同步和 userptr */
    GS_PT_ALLOCS,
    GS_CPU_SYNCS,
    GS_UP_RANGES,
    GS_UP_PINS,
    GS_UP_DMA,
    GS_UP_HMM,
    GS_UP_INVALIDATIONS,
    GS_UP_RETRIES,

    /* fault replay */
    GS_FAULT_RECEIVED,
    GS_FAULT_REPAIRED,
    GS_FAULT_STALE,
    GS_FAULT_FATAL,
    GS_UP_REVOKED,
    GS_UP_RESUMED,
    GS_UP_REBASED,
    GS_UP_NONBLOCK,
    GS_UP_WORKERS,
    GS_UP_ACK_FAILURES,
    GS_UP_MM_RELEASE,
    GS_PT_COPIED_BYTES,
    GS_PT_SHARED,
    GS_UP_PRIVATE,
    GS_PRIVATE_PTES,

    /* 累计 fault 迁移准备次数；热页快路径应不增加，非 H2D 成功次数。 */
    GS_PRIVATE_ATTEMPTS,

    /* 5B 诊断累计量；准备不是设备 fault，不能增加 GS_FAULT_RECEIVED。 */
    GS_START_PREP_JOBS,
    GS_START_PREP_PAGES,
    GS_START_PREP_NS,
    GS_START_PREP_ERRORS,

    /* 同步/耗时统计 */
    GS_SYNC_OBJECTS,
    GS_SYNC_NS,
    GS_PT_BUILD_NS,
    GS_QUEUE_NS,

    GS_COUNT
};

/* ------------------------------------------------------------------------- */
/* 设备级共享状态                                                            */
/* ------------------------------------------------------------------------- */

/*
 * 一块 PCI 设备的共享状态。内嵌 drm_device 让框架引用能保住整个 gpu；
 * 但 BAR/ring 是绑定期资源，unplug 之后即使 gpu 仍活着也不能继续访问硬件。
 * 不同 open 共享此结构，却不共享 gpgpu_file 中的地址空间和 handle 权限。
 */
struct gpgpu_accel {
    struct drm_device drm;   /* 内嵌 DRM 设备；drivers/DRM 引用可延长其寿命 */
    struct gpgpu_private *private;   /* 4B-0 单页 PRIVATE 元数据；不是普通 GEM BO */
    struct gpgpu_migration *migration;   /* 4B-1/2 有界迁移池；与 spike 互斥 */
    atomic64_t migration_owner_notifications;   /* 本设备迁移通知计数 */

    struct pci_dev *pdev;   /* PCI 设备对象 */
    void __iomem *bar0;   /* ioremap 后的 BAR0：控制/状态寄存器 */
    void __iomem *vram;   /* ioremap 后的 BAR2：CPU 访问 VRAM 的窗口 */
    resource_size_t vram_base;   /* BAR2 的 CPU 物理基址，仅用于受控 PFN 映射 */
    u64 vram_bytes;   /* 设备 VRAM 字节数 */
    u64 max_vram_bo, file_limit;   /* 单 BO 上限 / 每 file BO 预算 */
    bool sparse_vram;   /* 清零协议协商通过后才开放大 BO */
    struct mutex zero_lock;   /* 仅串行化同步清零 mailbox */
    u32 zero_seq;   /* 清零请求序号 */

    atomic64_t next_context_id;   /* 下一个逻辑 context ID */
    struct mutex memory_lock;   /* 保护 drm_mm 和 SYSTEM 配额 */
    struct drm_mm vram_mm;   /* 分配 VRAM 内部 offset，不分配 CPU 物理页 */
    u64 system_bytes;   /* 本设备 SYSTEM 对象计费总量；导入也受限 */
    void __iomem *doorbell;   /* BAR4：dma_wmb 后写 tail 通知设备 */

    struct drm_gpu_scheduler sched;   /* 单串行 engine；credit=1 限制硬件在途批次 */
    struct mutex submit_lock;   /* 串行化 syncobj 点发布和 context 链 */
    spinlock_t ring_lock;   /* IRQ 也会获取；保护 pending、ring 位置和硬件驻留状态 */
    struct delayed_work poll_work;   /* 中断丢失时用 seqno/error 轮询完成 */
    struct gpgpu_hw_fence *pending;   /* 当前唯一硬件批次；排队中的 job 不在这里 */
    void *ring;   /* coherent ring 的 CPU 指针，用于填 descriptor */
    dma_addr_t ring_dma;   /* ring 的设备视角 DMA 地址 */
    u32 tail;   /* 单调生产者位置；访问数组时才对容量取模 */
    u64 next_seqno, reset_epoch;   /* 传输序号 / 隔离旧任务的 reset 代次 */

    bool stopping;   /* 永久停止/解绑标记；不等于一次可恢复的 epoch 变化 */
    unsigned irq_count;   /* 已注册的 IRQ 向量数，决定反向清理范围 */
    bool gpuvm;   /* 设备版本和能力位同时满足才开放正式 GPUVA 接口 */
    bool replay;   /* ABI 1.2 且具备 REPLAY 能力才分配 FQ/第四个 MSI-X */
    void *fault_ring;   /* coherent 故障记录；设备写，worker 按 producer 消费 */
    dma_addr_t fault_dma;   /* fault ring 的设备 DMA 地址 */
    u32 fault_consumer;   /* ring_lock 保护的单调消费计数；IRQ 不解析记录 */
    struct work_struct fault_work;   /* fault 记录处理工作 */
    struct mutex fault_lifetime_lock;   /* detach/free 与 remove 检查 lease 指针 */
    struct semaphore fault_slot;   /* 单设备一个有界租期名额；可跨线程 up */
    struct gpgpu_fault_lease *fault_lease;   /* ring_lock 保护；detach 后释放 */
    struct completion dma_stopped;   /* unplug 标记不等于 DMA 已停 */
    atomic_t fault_gate, fault_gate_reached, fault_inject;   /* root 诊断窗口/命中/注入 */

    struct ida context_ids;   /* 有限硬件 context 槽号；与逻辑 ID 分开 */
    atomic64_t pt_bytes;   /* 仍存活快照的页表字节数，含等待 ACK 的旧版本 */
    u32 hw_context;   /* 单引擎当前驻留的硬件 context 槽 */
    u64 hw_generation;   /* 当前页表/映射代次 */
    struct gpgpu_vm_image *active_image;   /* 已安装到硬件的 VM 快照 */

    atomic64_t stats[GS_COUNT];   /* 全部统计项 */
    atomic64_t peaks[GS_DMA_MAPS + 1], peak_pt_bytes, peak_up_pins;   /* 活跃量/页表/pin 峰值 */
    u64 peak_system_bytes;   /* memory_lock 保护；probe 以来 SYSTEM 峰值 */

    struct list_head contexts;   /* submit_lock 保护；仍持有 ctx 引用的对象 */
    atomic_t inject_next, fail_pt_after;   /* 一次性 probe/PT 失败注入 */
    u64 content_epoch;   /* full reset 推进；旧 context 不能复用清零后的 VRAM */
    u64 last_fault_context, last_fault_gpuva, last_fault_seqno;   /* 最近 fault 身份 */
    u32 last_fault_reason;   /* 最近一次 fault 的 reason */
    int last_error;   /* 最近一次错误码 */
};

/* ------------------------------------------------------------------------- */
/* 每个 open 的提交者上下文                                                  */
/* ------------------------------------------------------------------------- */

/*
 * 每次独立 open 建立一个提交者；dup/fork 共享同一 file 时也共享此 ctx。
 * ctx 的 kref 由 file 和 job 共同持有，因此 postclose 不是最终析构点。
 */
struct gpgpu_file {
    u64 logical_context_id;   /* 查询/日志用逻辑 ID；不直接作为设备槽号 */
    u64 done_context, done_seqno;   /* submit_lock 下按发布顺序编号的完成身份 */

    struct mutex userptr_lock;   /* 范围表锁；不从 notifier 回调获取 */
    struct list_head userptrs;   /* 本 file 的 userptr 范围 */
    struct mm_struct *owner_mm;   /* open 所属 mm；mmgrab 防地址复用 */
    u32 next_userptr;   /* 单调 ID；注销后不复用 */

    struct mutex bo_lock;   /* 保护 handle 计费、PREP/FINI 配对和关闭清理 */
    struct list_head bos;   /* 本 file 的 BO 计费/PREP 记录，不是 GEM 全局表 */
    u64 bo_bytes;   /* 按 file 持有的对象关系计费 */
    unsigned int bo_handles;   /* 受限 handle 数量，与 BO 最终引用数不同 */

    struct kref ref;   /* 最后 put 只排回收工作，不在 IRQ 中释放页表 */
    struct drm_sched_entity entity;   /* 本 file 的有序软件队列 */
    atomic_t pending_jobs;   /* 已接受但未回收的 job 数，用于背压 */
    struct gpgpu_accel *gpu;   /* 所属设备 */

    u32 context_id;   /* 设备槽号；0 保留给旧 ABI 路径 */
    u64 vm_epoch;   /* 创建此 VM 时的设备代次；不匹配要求重新 open */
    struct drm_gem_object *vm_resv;   /* 仅作 VM 操作排序的私有 reservation 载体 */
    struct gpgpu_vm_image *planned;   /* 已接受的最新计划，不保证已安装 */
    struct dma_fence *last_vm_fence;   /* 串起前序 bind/compute/copy，防止越序 */

    u32 fault_reason;   /* 第一份 context 故障；先记录，再 signal */
    u64 fault_gpuva;   /* 出错 GPUVA，不是 CPU 页表地址或 BAR 物理地址 */
    struct work_struct release_work;   /* 延迟释放工作 */
    struct list_head link;   /* 设备 contexts 链表节点 */
    u64 content_epoch;   /* 本 ctx 创建时的 VRAM 内容代次 */
};

/* 由内嵌 drm_device 找回 gpgpu_accel；drv 层最常用的 container_of。 */
static inline struct gpgpu_accel *to_gpgpu(struct drm_device *drm)
{
    return container_of(drm, struct gpgpu_accel, drm);
}

/* 放掉一个 ctx 引用；最后一个引用触发异步 release。 */
void gpgpu_file_put(struct gpgpu_file *ctx);

/* scheduler/模块生命周期 */
int gpgpu_sched_init(struct gpgpu_accel *gpu);
int gpgpu_sched_module_init(void);
void gpgpu_sched_module_exit(void);
void gpgpu_sched_unplug(struct gpgpu_accel *gpu);

/* ioctl 入口 */
int gpgpu_test_submit(struct drm_device *, void *, struct drm_file *);
int gpgpu_context_status(struct drm_device *, void *, struct drm_file *);
int gpgpu_vm_bind_ioctl(struct drm_device *, void *, struct drm_file *);
int gpgpu_submit_ioctl(struct drm_device *, void *, struct drm_file *);
int gpgpu_copy_ioctl(struct drm_device *, void *, struct drm_file *);

/* 释放/诊断/复位 */
void gpgpu_release_queue(struct work_struct *work);
void gpgpu_debugfs_init(struct drm_minor *minor);
int gpgpu_device_reset(struct gpgpu_accel *, bool full);

extern bool gpgpu_reuse_vm;   /* A/B 诊断：复用 VM 根，不改变语义 */

/* 只在并发更新中增大峰值；cmpxchg 失败会把 old 刷新为竞争者的新值。 */
static inline void gpgpu_peak(atomic64_t *peak, s64 value)
{
    s64 old = atomic64_read(peak);

    while (value > old && !atomic64_try_cmpxchg(peak, &old, value))
        ;
}

/* 累加统计项；只给当前存活量记录峰值，累计计数不重复记峰值。 */
static inline void gpgpu_count(struct gpgpu_accel *gpu, enum gpgpu_stat stat, s64 delta)
{
    s64 now = atomic64_add_return(delta, &gpu->stats[stat]);

    if (delta > 0 && stat == GS_UP_PINS)
        gpgpu_peak(&gpu->peak_up_pins, now);
    if (delta > 0 && stat <= GS_DMA_MAPS)
        gpgpu_peak(&gpu->peaks[stat], now);
}

#endif   /* GPGPU_DRV_H */
