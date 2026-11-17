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

#define GPGPU_BO_MAX_BYTES (64ULL << 20)
#define GPGPU_FILE_MAX_BYTES (128ULL << 20)
#define GPGPU_SYSTEM_MAX_BYTES (256ULL << 20)
#define GPGPU_FILE_MAX_HANDLES 4096U
#define GPGPU_CPU_TIMEOUT_NS 5000000000ULL
#define GPGPU_PENDING_LIMIT 128U
#define GPGPU_REG_CAPS 0x0008U /* BAR0能力位；probe/query与诊断读同一寄存器。 */

struct gpgpu_hw_fence;
struct gpgpu_vm_image;
struct gpgpu_fault_lease;
struct gpgpu_private;
struct gpgpu_migration;

/* 活跃数用于泄漏门禁，累计数用于定位/性能；不能把两种数字混为一谈。 */
enum gpgpu_stat {
    GS_CONTEXTS, GS_JOBS, GS_IMAGES, GS_MAPPINGS, GS_SYSTEM_BOS, GS_VRAM_BOS,
    GS_VRAM_BYTES, GS_ATTACHMENTS, GS_DMA_MAPS, GS_SUBMITTED, GS_RUN, GS_FINISHED,
    GS_ERRORS, GS_IRQ, GS_POLL, GS_RESETS, GS_FULL_RESETS, GS_VM_REUSE,
    GS_VM_REPLACE, GS_VM_SWITCH, GS_DESCRIPTORS, GS_DOORBELLS, GS_COPY_BYTES,
    GS_RUN_NS, GS_TOTAL_NS, GS_PT_ALLOCS, GS_CPU_SYNCS, GS_UP_RANGES, GS_UP_PINS, GS_UP_DMA,
    GS_UP_HMM, GS_UP_INVALIDATIONS, GS_UP_RETRIES,
    GS_FAULT_RECEIVED, GS_FAULT_REPAIRED, GS_FAULT_STALE, GS_FAULT_FATAL,
    GS_UP_REVOKED, GS_UP_RESUMED, GS_UP_REBASED, GS_UP_NONBLOCK,
    GS_UP_WORKERS, GS_UP_ACK_FAILURES, GS_UP_MM_RELEASE, GS_PT_COPIED_BYTES, GS_PT_SHARED, GS_UP_PRIVATE, GS_PRIVATE_PTES,
    GS_PRIVATE_ATTEMPTS, /* 累计fault迁移准备次数；热页快路径应不增加，非H2D成功次数。 */
    /* 5B诊断累计量；准备不是设备fault，不能增加GS_FAULT_RECEIVED。 */
    GS_START_PREP_JOBS, GS_START_PREP_PAGES, GS_START_PREP_NS, GS_START_PREP_ERRORS,
    GS_SYNC_OBJECTS, GS_SYNC_NS, GS_PT_BUILD_NS, GS_QUEUE_NS,
    GS_COUNT
};

/* 一块PCI设备的共享状态。内嵌drm_device让框架引用能保住整个gpu；
 * 但BAR/ring是绑定期资源，unplug之后即使gpu仍活着也不能继续访问硬件。
 * 不同open共享此结构，却不共享下面gpgpu_file中的地址空间和handle权限。 */
struct gpgpu_accel {
    struct drm_device drm;
    struct gpgpu_private *private; /* 默认NULL；4B-0独立页元数据/单VRAM槽，不是普通GEM BO。 */
    struct gpgpu_migration *migration; /* 4B-1/2有界批量池；与spike互斥，MM回调可晚于file。 */
    atomic64_t migration_owner_notifications; /* 本设备迁移通知计数，不跳过其他范围的失效。 */
    struct pci_dev *pdev;
    void __iomem *bar0; /* ioremap后的CPU控制寄存器窗口，只用readl/writel访问。 */
    void __iomem *vram; /* CPU访问BAR2的映射，不是GPU指令使用的GPUVA。 */
    resource_size_t vram_base; /* BAR2的CPU物理基址，仅用于受控PFN映射。 */
    u64 vram_bytes;
    u64 max_vram_bo, file_limit; /* 容量相关配额；SYSTEM预算仍独立限额。 */
    bool sparse_vram; /* 新清零协议通过协商后才开放大BO。 */
    struct mutex zero_lock; /* 仅串行化同步清零邮箱，不与MM回迁共用gate。 */
    u32 zero_seq;
    atomic64_t next_context_id;
    /* 同时保护 drm_mm 和设备级 SYSTEM 配额；不跨用户 CPU 访问持锁。 */
    struct mutex memory_lock;
    struct drm_mm vram_mm; /* 分配显存内部offset，不分配CPU物理内存。 */
    u64 system_bytes; /* 本设备SYSTEM对象计费总量；导入也受预算限制。 */
    void __iomem *doorbell; /* BAR4：描述符写入并做dma_wmb后通知设备。 */
    struct drm_gpu_scheduler sched; /* 单串行engine，credit=1限制硬件在途批次。 */
    /* submit_lock 串行化 syncobj 点发布；IRQ 不取这个可睡眠锁。 */
    struct mutex submit_lock;
    spinlock_t ring_lock; /* IRQ也会获取；保护pending、ring位置和硬件驻留状态。 */
    struct delayed_work poll_work; /* 中断丢失时仍用seqno/error判断完成。 */
    struct gpgpu_hw_fence *pending; /* 当前唯一硬件批次；队列中的job不在这里。 */
    void *ring; /* coherent分配的CPU指针，用于填descriptor。 */
    dma_addr_t ring_dma; /* 同一块ring的设备视角，不能由ring指针强转得到。 */
    u32 tail; /* 单调无符号生产者位置；仅访问数组时对容量取模。 */
    u64 next_seqno, reset_epoch; /* 传输序号跨reset递增；epoch隔离reset前的任务。 */
    bool stopping; /* 永久停止/解绑标记；不等于一次可恢复的epoch变化。 */
    unsigned irq_count; /* 已申请并注册的向量数，决定反向清理范围。 */
    bool gpuvm; /* 同时满足设备版本和能力位才开放正式GPUVA接口。 */
    bool replay; /* ABI1.2与REPLAY能力同时具备，才分配FQ/申请第四个MSI-X。 */
    void *fault_ring; /* coherent故障记录；设备写，worker按producer消费。 */
    dma_addr_t fault_dma;
    u32 fault_consumer; /* ring_lock保护的单调消费计数；IRQ不直接解析记录。 */
    struct work_struct fault_work;
    struct mutex fault_lifetime_lock; /* detach/free与remove检查lease指针串行；worker不取此锁。 */
    struct semaphore fault_slot; /* 单个有界租期名额：提交线程取得，job回收线程归还。
     * semaphore允许跨线程up；不能用要求同一owner解锁的mutex实现异步所有权。 */
    struct gpgpu_fault_lease *fault_lease; /* ring_lock保护；detach后排空work再释放。 */
    struct completion dma_stopped; /* unplug标记不等于DMA已停，停止ACK后才唤醒租期回收者。 */
    atomic_t fault_gate, fault_gate_reached, fault_inject; /* root诊断，一次性有界竞态窗口。 */
    struct ida context_ids; /* 分配有限硬件槽ID；与逻辑context ID分开。 */
    atomic64_t pt_bytes; /* 所有仍存活快照的页表字节，包括等待ACK的旧版本。 */
    /* 单引擎只需一个驻留 context；切换时停空队列，销毁旧槽后安装新根。 */
    u32 hw_context;
    u64 hw_generation;
    struct gpgpu_vm_image *active_image;
    atomic64_t stats[GS_COUNT];
    atomic64_t peaks[GS_DMA_MAPS + 1], peak_pt_bytes, peak_up_pins;
    u64 peak_system_bytes; /* memory_lock保护，统计自probe以来的成功分配峰值。 */
    struct list_head contexts; /* submit_lock 保护，只记录仍持有ctx引用的对象。 */
    atomic_t inject_next, fail_pt_after;
    u64 content_epoch; /* full reset推进，旧context不能把清零后的VRAM误当原数据。 */
    u64 last_fault_context, last_fault_gpuva, last_fault_seqno;
    u32 last_fault_reason;
    int last_error;
};

/* 每次独立open建立一个提交者。dup/fork共享同一file时也共享此ctx。
 * ctx的kref由file和job共同持有，因此postclose不是最终析构点。 */
struct gpgpu_file {
    u64 logical_context_id; /* 用于查询/日志，不直接作为设备有限槽号。 */
    u64 done_context, done_seqno; /* submit_lock下按发布顺序编号，与硬件transport seqno无关。 */
    /* 保护 handle 计费、同一 file 的 PREP/FINI 配对和关闭清理。 */
    struct mutex userptr_lock; /* 范围表锁；不从 notifier 回调获取。 */
    struct list_head userptrs;
    struct mm_struct *owner_mm; /* open所属mm，mmgrab防地址复用；跨mm拒绝userptr。 */
    u32 next_userptr; /* 单调ID，注销后不复用，避免旧ID误指新范围。 */
    struct mutex bo_lock;
    struct list_head bos; /* 本file的BO计费和CPU_PREP记录；不是GEM全局对象表。 */
    u64 bo_bytes; /* 按该file持有的对象关系计费，不等于全系统唯一物理字节数。 */
    unsigned int bo_handles; /* 受限handle数量，与BO最终引用数量不同。 */
    struct kref ref; /* 最后put只排回收工作，不在IRQ中释放页表。 */
    struct drm_sched_entity entity; /* 本file的有序软件队列；RR在entity间轮转。 */
    atomic_t pending_jobs; /* 已接受但未回收的job数，用于背压而非硬件忙闲。 */
    struct gpgpu_accel *gpu;
    u32 context_id; /* 设备槽号；0保留给旧ABI路径。 */
    u64 vm_epoch; /* 创建此VM时的设备代次；不匹配时要求用户重新open。 */
    struct drm_gem_object *vm_resv; /* 仅作VM操作排序的私有reservation载体，不是用户BO。 */
    struct gpgpu_vm_image *planned; /* 已接受的最新计划，不保证已安装到硬件。 */
    struct dma_fence *last_vm_fence; /* 串起前序bind/compute/copy，防止映射更新越序。 */
    u32 fault_reason; /* 第一份context故障；先记录，再对外signal。 */
    u64 fault_gpuva; /* 出错GPUVA，不是CPU页表地址或BAR物理地址。 */
    struct work_struct release_work;
    struct list_head link;
    u64 content_epoch;
};

static inline struct gpgpu_accel *to_gpgpu(struct drm_device *drm)
{
    return container_of(drm, struct gpgpu_accel, drm);
}

void gpgpu_file_put(struct gpgpu_file *ctx);
int gpgpu_sched_init(struct gpgpu_accel *gpu);
int gpgpu_sched_module_init(void);
void gpgpu_sched_module_exit(void);
void gpgpu_sched_unplug(struct gpgpu_accel *gpu);
int gpgpu_test_submit(struct drm_device *, void *, struct drm_file *);
int gpgpu_context_status(struct drm_device *, void *, struct drm_file *);
int gpgpu_vm_bind_ioctl(struct drm_device *, void *, struct drm_file *);
int gpgpu_submit_ioctl(struct drm_device *, void *, struct drm_file *);
int gpgpu_copy_ioctl(struct drm_device *, void *, struct drm_file *);
void gpgpu_release_queue(struct work_struct *work);
void gpgpu_debugfs_init(struct drm_minor *minor);
int gpgpu_device_reset(struct gpgpu_accel *, bool full);
extern bool gpgpu_reuse_vm;

static inline void gpgpu_peak(atomic64_t *peak, s64 value)
{
    s64 old = atomic64_read(peak);

    /* 并发更新只允许峰值增大；cmpxchg失败会把old刷新为竞争者的新值。 */
    while (value > old && !atomic64_try_cmpxchg(peak, &old, value))
        ;
}

static inline void gpgpu_count(struct gpgpu_accel *gpu, enum gpgpu_stat stat, s64 delta)
{
    s64 now = atomic64_add_return(delta, &gpu->stats[stat]);

    if (delta > 0 && stat == GS_UP_PINS)
        gpgpu_peak(&gpu->peak_up_pins, now);
    /* 只给当前存活量记峰值，submitted等累计计数不再重复记录。 */
    if (delta > 0 && stat <= GS_DMA_MAPS)
        gpgpu_peak(&gpu->peaks[stat], now);
}

#endif
