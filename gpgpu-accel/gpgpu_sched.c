// SPDX-License-Identifier: GPL-2.0-only
/*
 * 一个真实串行引擎对应一个 scheduler，每个 file 对应一个 entity。
 * submit_lock 串行化发布事务，ring_lock 保护 pending/ring/tail 与设备完成状态的交接。
 * push 前 job 归 ioctl，push 后归 scheduler；终态由独立 done fence 对外发布。
 * 正式 GPUVA 任务与特权验收任务共用同一发布、完成和错误回收路径。
 */
#include <linux/capability.h>
#include <linux/dma-fence-chain.h>
#include <linux/dma-fence-unwrap.h>
#include <linux/dma-resv.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/unaligned.h>
#include <linux/uaccess.h>
#include <drm/drm_drv.h>
#include <drm/drm_exec.h>
#include <drm/drm_file.h>
#include <drm/drm_managed.h>
#include <drm/drm_syncobj.h>
#include "../include/uapi/drm/gpgpu_accel.h"
#include "../include/hw/gpgpu_abi_v2.h"
#include "gpgpu_gem.h"
#include "gpgpu_vm.h"
#include "gpgpu_userptr.h"
#include "gpgpu_fault.h"
#include "gpgpu_private.h"
#include "gpgpu_migrate.h"
/* 复用已经冻结的 v1 线协议定义，不另造一套魔数；没有链接旧 cdev 驱动。 */
#include "../gpgpu-kmd/gpgpu_hw.h"
#define CREATE_TRACE_POINTS
#include "gpgpu_trace.h"

bool gpgpu_reuse_vm = true;
module_param_named(reuse_vm, gpgpu_reuse_vm, bool, 0600);
MODULE_PARM_DESC(reuse_vm, "A/B基准：复用相同页表/TLB；关闭则每job全根REPLACE，语义不变");

#define GPGPU_JOB_TIMEOUT msecs_to_jiffies(1000)
#define GPGPU_POLL_DELAY msecs_to_jiffies(2)
#define GPGPU_COPY_CHUNK (64U << 10)
#define GPGPU_RING_BYTES (GPGPU_QUEUE_ENTRIES * GPGPU_DESC_BYTES)
#define GPGPU_FORMAL_DESCS 3U   /* VM安装 + COMPUTE/COPY + 终态FENCE；纯bind仅用2条。 */
#define GPGPU_JOB_OBJECTS (GPGPU_VM_MAX_MAPPINGS + 3)
#define GPGPU_REG_ERROR_STATUS 0x0108U
#define GPGPU_COMPUTE_MAX_BLOCK_THREADS 1024U
#define GPGPU_COMPUTE_MAX_BLOCKS 65536U
#define GPGPU_COMPUTE_MAX_THREADS 1048576U
#define GPGPU_COMPUTE_DEFAULT_CYCLES 100000U
#define GPGPU_COMPUTE_LIMIT_CYCLES 1000000U
#define GPGPU_COMPUTE_WARP_BUDGET 8000000ULL
#define GPGPU_COMPUTE_LANES 32U
#define GPGPU_GLOBAL_CTRL_RESET BIT(1)

static bool enable_test_submit;
module_param(enable_test_submit, bool, 0600);
MODULE_PARM_DESC(enable_test_submit, "启用仅 CAP_SYS_ADMIN 可调用的 3C NOP/COPY 验收接口");

/* 独立的最终引用释放队列：既不等待 scheduler 自己，也能在模块退出时排空。 */
static struct workqueue_struct *gpgpu_release_wq;

/* 模块初始化时创建释放队列；失败返回 -ENOMEM，成功返回 0。 */
int gpgpu_sched_module_init(void)
{
    gpgpu_release_wq = alloc_workqueue("gpgpu-release", WQ_UNBOUND | WQ_MEM_RECLAIM, 0);
    return gpgpu_release_wq ? 0 : -ENOMEM;
}

/* 模块退出时销毁释放队列；caller 保证不再有 job 入队。 */
void gpgpu_sched_module_exit(void)
{
    destroy_workqueue(gpgpu_release_wq);
}

/* 把 job 的最终释放工作排入独立队列，可在任意进程上下文调用。 */
void gpgpu_release_queue(struct work_struct *work)
{
    queue_work(gpgpu_release_wq, work);
}

struct gpgpu_hw_fence {
    struct dma_fence base;
    /* 只在驱动/scheduler内部流转；锁与fence同寿命，不借用job内的锁。 */
    spinlock_t lock;
    u64 transport_seqno, epoch;   /* 本批最后descriptor序号与发布代次。 */
    unsigned long deadline;   /* 从run开始计时，不把排队时间算作硬件超时。 */
    unsigned long publish_at;   /* 仅延迟注入使用；0表示不再等待延迟doorbell。 */
    u32 delayed_tail;   /* 延迟发布仍保持整批tail，不逐条敲门铃。 */
    struct gpgpu_file *ctx;   /* job持引用保活，本结构只借用指针。 */
    bool formal;   /* 正式 GPUVA 任务；只有正式任务回写 context 故障信息。 */
    struct gpgpu_vm_image *reset_image;   /* IRQ 移出的旧 active 引用，留给 free_job 睡眠回收。 */
    u64 started_ns, submitted_ns;   /* run 开始与发布时刻，用于排队/运行耗时统计。 */
    u64 fault_seqno, context_epoch, device_epoch;   /* 任务开始身份，补页换根不修改。 */
};

/* 对外完成事实不借用 scheduler/device 内存。Linux 的 scheduler fence 名称回调
 * 会读取 sched->name，用户独立保留 sync_file 时不能让它指向已解绑的 scheduler。
 * 在 free_job 镜像 finished 状态后 signal；使用核心初始化的内嵌锁，避免 lockdep
 * class key 随驱动模块卸载失效。没有 release/wait 回调，Linux 7.2 会在 signal
 * 时断开 ops，之后查询/释放不再依赖驱动模块。 */
struct gpgpu_done_fence {
    struct dma_fence base;
};

/* 主动镜像的两阶段发布门闩：先在 lease 锁外完成所有可回收分配/resv 准备，
 * 发布 job 后，ioctl 在 lease 锁下复查 HMM 序号，再允许 run_job 访问硬件。
 * 门闩由 caller/job 各持一份引用，依赖失败可先 free_job，不能借用栈上 completion。 */
struct gpgpu_start_gate {
    struct kref ref;   /* caller 与 job 各持一份，最后一份负责释放本结构。 */
    struct completion ready;   /* job 在此等待发布侧复查 HMM 快照并放行硬件。 */
    int error;   /* 复查失败原因；非 0 时 run_job 直接返回该错误。 */
};
/* kref 析构：caller 与 job 的引用都归还后释放门闩。 */
static void start_gate_free(struct kref *ref)
{
    kfree(container_of(ref, struct gpgpu_start_gate, ref));
}

/* 一个被内核接受的完整批次，不等于ring里的单条descriptor。
 * 发布前由ioctl所有，push成功后由scheduler所有；两条析构路径不得混用。 */
struct gpgpu_job {
    struct drm_sched_job base;
    struct gpgpu_accel *gpu;
    struct gpgpu_file *ctx;
    struct gpgpu_hw_fence *hw;
    struct gpgpu_done_fence *done;   /* 对外独立终态，不能把scheduler内部指针交给用户fd。 */
    struct gpgpu_fault_lease *lease;   /* 异步managed job独占；在done signal前停止并归还短pin。 */
    struct gpgpu_start_gate *start_gate;   /* 仅旧主动COPY使用；DEMAND由notifier维护独占租期。 */
    struct gpgpu_command_desc *descs;   /* CPU预构建的线协议；真正运行时再写入ring。 */
    struct drm_gem_object *objects[GPGPU_JOB_OBJECTS];   /* 每项都持GEM引用直到free。 */
    u32 access[GPGPU_JOB_OBJECTS];   /* 对应对象的读写并集，用于resv依赖。 */
    unsigned nobjects, ndescs, desc_capacity;   /* 已引用对象数、已构建描述符数、数组容量。 */
    u32 test_flags;   /* 故障注入标志；验收与正式路径共用同一组位。 */
    u64 epoch;   /* 发布时的 reset_epoch；run_job 复查不一致即取消。 */
    struct work_struct release_work;   /* 最终 drm_dev_put 延后到独立队列执行。 */
    bool formal, bind, short_lease;   /* 正式任务、bind 计划更新、短租期 userptr 任务。 */
    /* 当前任务/旧计划/旧驻留三份所有权。 */
    struct gpgpu_vm_image *image, *old_plan, *retired_active;
    bool counted;   /* 成功发布后才计入设备job统计，准备失败不能扣未加过的账。 */
};

/* hw fence 与 done fence 共用静态名称回调，不引用 scheduler/device 生命周期。 */
static const char *gpgpu_fence_driver(struct dma_fence *f)
{
    return "gpgpu_accel";
}

static const char *gpgpu_fence_timeline(struct dma_fence *f)
{
    return "queue0";
}

static const struct dma_fence_ops gpgpu_fence_ops = {
    .get_driver_name = gpgpu_fence_driver,
    .get_timeline_name = gpgpu_fence_timeline,
};

/* 预分配对外完成 fence；context/seqno 必须在 submit_lock 内按发布顺序赋值。 */
static struct gpgpu_done_fence *gpgpu_done_alloc(void)
{
    struct gpgpu_done_fence *done = kzalloc(sizeof(*done), GFP_KERNEL);

    if (!done)
        return NULL;
    return done;
}

/* 读取 BAR0 寄存器；caller 需已通过 drm_dev_enter 或处于绑定初始化期。 */
static u32 hw_read(struct gpgpu_accel *gpu, unsigned reg)
{
    return readl(gpu->bar0 + reg);
}

/* 写 BAR0 寄存器；保护条件与 hw_read 相同。 */
static void hw_write(struct gpgpu_accel *gpu, unsigned reg, u32 val)
{
    writel(val, gpu->bar0 + reg);
}

/* ring_lock 内调用；queue reset 的 MMIO 返回后，QEMU 已取消旧消费者 BH。 */
static void gpgpu_ring_reset(struct gpgpu_accel *gpu)
{
    hw_write(gpu, GPGPU_REG_IRQ_ENABLE, 0);
    hw_write(gpu, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_RESET);
    if (hw_read(gpu, GPGPU_REG_DEVICE_CAPS) & GPGPU_V2_CAP_ENGINE_RESET) {
        hw_write(gpu, GPGPU_V2_REG_ENGINE_RESET, GPGPU_V2_ENGINE_RESET_REQ);
        /* 当前协议的 ACK 是同步的，不能在尚未停止 DMA 时提前 signal fence。 */
        if (hw_read(gpu, GPGPU_V2_REG_ENGINE_STATUS) != GPGPU_V2_ENGINE_RESET_DONE)
            gpu->stopping = true;
    }
    hw_write(gpu, GPGPU_REG_ERROR_STATUS, U32_MAX);
    hw_write(gpu, GPGPU_REG_IRQ_ACK, GPGPU_IRQ_ALL | GPGPU_V3_IRQ_FAULT);
    gpgpu_fault_reset(gpu);
    hw_write(gpu, GPGPU_REG_QUEUE_CONTEXT, 0);
    hw_write(gpu, GPGPU_REG_QUEUE_BASE_LO, lower_32_bits(gpu->ring_dma));
    hw_write(gpu, GPGPU_REG_QUEUE_BASE_HI, upper_32_bits(gpu->ring_dma));
    hw_write(gpu, GPGPU_REG_QUEUE_SIZE, GPGPU_QUEUE_ENTRIES);
    hw_write(gpu, GPGPU_REG_GLOBAL_CTRL, GPGPU_GLOBAL_CTRL_ENABLE);
    hw_write(gpu, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_ENABLE);
    gpu->tail = 0;
}

/* 校验故障记录是否仍属于当前在途批次。故障记录不是授权凭证：caller 持 ring_lock，
 * 必须同时匹配在途批次、其临时根、context、开始代次、真正 COPY descriptor 序号
 * 和设备 reset 代次。INSTALL_ROOT 只推进 hw_generation，不能把开始身份一起改掉。 */
bool gpgpu_fault_live(struct gpgpu_accel *gpu, const u8 *record)
{
    struct gpgpu_hw_fence *hw = gpu->pending;

    return hw && !gpu->stopping && hw->epoch == gpu->reset_epoch &&
        get_unaligned_le32(record + GPGPU_V3_F_CONTEXT) == hw->ctx->context_id &&
        get_unaligned_le64(record + GPGPU_V3_F_CONTEXT_EPOCH) == hw->context_epoch &&
        get_unaligned_le64(record + GPGPU_V3_F_RESET_EPOCH) == hw->device_epoch &&
        get_unaligned_le64(record + GPGPU_V3_F_SEQNO) == hw->fault_seqno &&
        get_unaligned_le64(record + GPGPU_V3_F_TOKEN) != 0 &&
        get_unaligned_le64(record + GPGPU_V3_F_TOKEN) ==
            ((u64)hw_read(gpu, GPGPU_V3_REG_TOKEN_HI) << 32 |
                  hw_read(gpu, GPGPU_V3_REG_TOKEN_LO));
}

/* live 记录之外再核对租期绑定的根/ctx，且该根未被 notifier 撤销。 */
bool gpgpu_fault_matches(struct gpgpu_accel *gpu, struct gpgpu_fault_lease *lease,
                         const u8 *record)
{
    return gpgpu_fault_live(gpu, record) && gpu->active_image == lease->image &&
        !lease->image->userptr_revoked && gpu->pending->ctx == lease->ctx;
}

/* ring_lock内取得维护身份。它来自真正运行的hw fence，不从用户地址推导。
 * token为0表示设备仍在运行；QUIESCE后再读设备新token填回这份记录。
 * 即使页表generation更新，也沿用开始epoch，避免合法暂停被自己作废。 */
bool gpgpu_fault_snapshot(struct gpgpu_accel *gpu, struct gpgpu_fault_lease *lease, u8 *r)
{
    struct gpgpu_hw_fence *hw = gpu->pending;

    if (!hw || gpu->stopping || hw->epoch != gpu->reset_epoch ||
        gpu->active_image != lease->image || hw->ctx != lease->ctx)
        return false;
    memset(r, 0, GPGPU_V3_FAULT_BYTES);
    put_unaligned_le16(GPGPU_V3_FAULT_VERSION, r + GPGPU_V3_F_VERSION);
    put_unaligned_le16(GPGPU_V3_FAULT_BYTES, r + GPGPU_V3_F_SIZE);
    put_unaligned_le32(hw->ctx->context_id, r + GPGPU_V3_F_CONTEXT);
    put_unaligned_le64(hw->context_epoch, r + GPGPU_V3_F_CONTEXT_EPOCH);
    put_unaligned_le64(hw->device_epoch, r + GPGPU_V3_F_RESET_EPOCH);
    put_unaligned_le64(hw->fault_seqno, r + GPGPU_V3_F_SEQNO);
    put_unaligned_le64((u64)hw_read(gpu, GPGPU_V3_REG_TOKEN_HI) << 32 |
                            hw_read(gpu, GPGPU_V3_REG_TOKEN_LO), r + GPGPU_V3_F_TOKEN);
    return true;
}

/* 运行前只接纳仍由同步ioctl或异步job保活的同一租期。普通queued根没有PFN，
 * 准备根已有PFN时，notifier在发布前失效则取消，不能仅靠重基代次放行。
 * 已超时detach、注销或mm退出的job不能借旧image重新安装任何物理backing。 */
int gpgpu_fault_job_start(struct gpgpu_accel *gpu, struct gpgpu_vm_image *image)
{
    struct gpgpu_fault_lease *lease = gpu->fault_lease;
    u64 generation;

    if (!image->userptr_demand)
        return 0;
    if (!lease || lease->image != image || READ_ONCE(lease->cancelled) ||
        READ_ONCE(lease->up->dying))
        return -ECANCELED;
    lease->started = true;
    generation = atomic64_read(&lease->up->generation);
    if (lease->start_generation != generation) {
        lease->start_generation = generation;
        gpgpu_count(gpu, GS_UP_REBASED, 1);
    }
    return 0;
}

/*
 * IRQ 和 poll 只走这一条完成路径。先停止错误 DMA，再 signal，绝不能先让
 * 用户回收 BO 而设备还在访问；这里只放 fence 引用，不在硬中断释放 GEM。
 */
static void gpgpu_complete(struct gpgpu_accel *gpu, int forced_error,
                           struct gpgpu_hw_fence *expected)
{
    struct gpgpu_hw_fence *hw = NULL;
    unsigned long flags;
    u32 hi, lo, again, error;
    int result = forced_error;

    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (!gpu->pending || (expected && gpu->pending != expected))
        goto out;
    if (!result && gpu->pending->epoch != gpu->reset_epoch)
        result = -ECANCELED;
    /* 错误/拔除路径只能停止，不能顺带发布已经到期但尚未敲门铃的测试任务。 */
    if (!result && !gpu->stopping && gpu->pending->publish_at &&
        time_after_eq(jiffies, gpu->pending->publish_at)) {
        dma_wmb();
        gpgpu_count(gpu, GS_DOORBELLS, 1);
        writel(gpu->pending->delayed_tail, gpu->doorbell);
        gpu->pending->publish_at = 0;
    }
    /* 高-低-高读取避免64位完成数在两次32位MMIO之间进位，拼出不存在的值。 */
    do {
        hi = hw_read(gpu, GPGPU_REG_QUEUE_COMPLETED_HI);
        lo = hw_read(gpu, GPGPU_REG_QUEUE_COMPLETED_LO);
        again = hw_read(gpu, GPGPU_REG_QUEUE_COMPLETED_HI);
    } while (hi != again);
    error = hw_read(gpu, GPGPU_REG_QUEUE_ERROR);
    if (!result && error)
        result = error & GPGPU_QUEUE_ERR_TIMEOUT ? -ETIMEDOUT : -EIO;
    if (!result && ((u64)hi << 32 | lo) < gpu->pending->transport_seqno) {
        if (time_before(jiffies, gpu->pending->deadline))
            goto out;
        result = -ETIMEDOUT;
    }
    /* ring_lock内先摘pending，保证IRQ/poll/timeout竞争时只有一个路径完成它。 */
    hw = gpu->pending;
    gpu->pending = NULL;
    if (result) {
        /* reset会抹设备context故障寄存器，必须先保存原始GPUVA/reason。 */
        if (hw->formal) {
            writel(hw->ctx->context_id, gpu->bar0 + GPGPU_V2_REG_CTX_SELECT);
            hw->ctx->fault_gpuva = (u64)hw_read(gpu, GPGPU_V2_REG_CTX_FAULT_HI) << 32 |
                                        hw_read(gpu, GPGPU_V2_REG_CTX_FAULT_LO);
            hw->ctx->fault_reason = hw_read(gpu, GPGPU_V2_REG_CTX_FAULT_INFO) ?:
                                    (GPGPU_ACCEL_FAULT_ERRNO | -result);
        }
        gpu->last_fault_context = hw->ctx->logical_context_id;
        gpu->last_fault_gpuva = READ_ONCE(hw->ctx->fault_gpuva);
        gpu->last_fault_reason = READ_ONCE(hw->ctx->fault_reason);
        gpu->last_fault_seqno = hw->transport_seqno;
        gpu->last_error = result;
        /* IRQ 只转移引用，不能在硬中断内 free coherent 页或 GEM。 */
        hw->reset_image = gpgpu_vm_hw_clear(gpu);
        gpgpu_ring_reset(gpu);
        gpu->reset_epoch++;
        gpgpu_count(gpu, GS_RESETS, 1);
        trace_gpgpu_accel_event(gpu->pdev->devfn, 5, gpu->last_fault_context,
            gpu->reset_epoch, hw->transport_seqno, gpu->last_fault_gpuva, result, 0);
    }
out:
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    /* 脱离ring_lock后signal：fence回调可能唤醒scheduler，不能让其嵌套硬件锁。 */
    if (hw) {
        u64 now = ktime_get_ns();

        gpgpu_count(gpu, GS_RUN_NS, now - hw->started_ns);
        gpgpu_count(gpu, GS_TOTAL_NS, now - hw->submitted_ns);
        trace_gpgpu_accel_event(gpu->pdev->devfn, 3, hw->ctx->logical_context_id,
            hw->epoch, hw->transport_seqno, 0, result, now - hw->submitted_ns);
        if (result)
            dma_fence_set_error(&hw->base, result);
        dma_fence_signal(&hw->base);
        dma_fence_put(&hw->base);   /* pending 持有的独立引用 */
    }
}

/* notifier/worker复用唯一完成仲裁；只取消仍引用该根的任务。先撤销排队安装
 * 权限，再在完整停止ACK之后signal。绝不持lease锁等待job fence或mmap锁。 */
static void fault_abort_entered(struct gpgpu_accel *gpu, struct gpgpu_vm_image *image, int error)
{
    struct gpgpu_hw_fence *hw = NULL;
    unsigned long flags;

    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (image)
        image->userptr_revoked = true;
    if (gpu->pending && (!image || gpu->active_image == image)) {
        hw = gpu->pending;
        dma_fence_get(&hw->base);
    }
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    if (hw) {
        gpgpu_complete(gpu, error, hw);
        dma_fence_put(&hw->base);
    }
}

/* 带 drm_dev_enter 保护的取消入口；设备已移除时只标脏并等待 DMA 停止。 */
void gpgpu_fault_abort(struct gpgpu_accel *gpu, struct gpgpu_vm_image *image, int error)
{
    unsigned long flags;
    int idx;

    if (!drm_dev_enter(&gpu->drm, &idx)) {
        spin_lock_irqsave(&gpu->ring_lock, flags);
        if (image)
            image->userptr_revoked = true;
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        wait_for_completion(&gpu->dma_stopped);
        return;
    }
    fault_abort_entered(gpu, image, error);
    drm_dev_exit(idx);
}

/* 只按仍活跃的完整record身份捕获hw引用；之后即使换了context，expected
 * 参数也保证统一complete不会取消新任务。普通BO没有可借用的userptr根。 */
void gpgpu_fault_abort_record(struct gpgpu_accel *gpu, const u8 *record, int error)
{
    struct gpgpu_hw_fence *hw = NULL;
    unsigned long flags;
    int idx;

    if (!drm_dev_enter(&gpu->drm, &idx))
        return;   /* remove会停止旧任务，过期worker不能再读BAR。 */

    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (gpgpu_fault_live(gpu, record)) {
        hw = gpu->pending;
        dma_fence_get(&hw->base);
    }
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    if (hw) {
        gpgpu_complete(gpu, error, hw);
        dma_fence_put(&hw->base);
    }
    drm_dev_exit(idx);
}

/* FQ损坏时没有可信record，观察错误与选中取消对象必须在同一ring_lock内。
 * 捕获的硬件fence引用稳定旧pending身份，绝不在解锁后重新选择“当前任务”。 */
struct dma_fence *gpgpu_fault_capture(struct gpgpu_accel *gpu)
{
    return gpu->pending ? dma_fence_get(&gpu->pending->base) : NULL;
}

/* 取消调用方显式捕获的 fence；container_of 还原后走统一完成路径。 */
void gpgpu_fault_cancel(struct gpgpu_accel *gpu, struct dma_fence *expected, int error)
{
    if (!expected)
        return;
    gpgpu_complete(gpu, error, container_of(expected, struct gpgpu_hw_fence, base));
    dma_fence_put(expected);
}

/* root诊断入口；不扩展稳定ioctl。停止/ACK在signal前，旧epoch一律取消，不自动重放。 */
int gpgpu_device_reset(struct gpgpu_accel *gpu, bool full)
{
    struct gpgpu_hw_fence *hw;
    struct gpgpu_vm_image *old;
    unsigned long flags;
    int idx;

    if (!drm_dev_enter(&gpu->drm, &idx))
        return -ENODEV;
    if (full && gpgpu_private_reset_lock(gpu)) {
        drm_dev_exit(idx);
        return -EBUSY;
    }
    if (full && gpgpu_migrate_reset_lock(gpu)) {
        gpgpu_private_reset_unlock(gpu);
        drm_dev_exit(idx);
        return -EBUSY;
    }
    mutex_lock(&gpu->submit_lock);
    spin_lock_irqsave(&gpu->ring_lock, flags);
    hw = gpu->pending;
    gpu->pending = NULL;
    old = gpgpu_vm_hw_clear(gpu);
    hw_write(gpu, GPGPU_REG_IRQ_ENABLE, 0);
    hw_write(gpu, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_RESET);
    if (full) {
        hw_write(gpu, GPGPU_REG_GLOBAL_CTRL, GPGPU_GLOBAL_CTRL_RESET);
        gpu->content_epoch++;
        gpgpu_count(gpu, GS_FULL_RESETS, 1);
    }
    gpgpu_ring_reset(gpu);
    gpu->reset_epoch++;
    gpgpu_count(gpu, GS_RESETS, 1);
    trace_gpgpu_accel_event(gpu->pdev->devfn, 5, 0, gpu->reset_epoch, 0, 0, -ECANCELED, 0);
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    if (hw) {
        dma_fence_set_error(&hw->base, -ECANCELED);
        dma_fence_signal(&hw->base);
        dma_fence_put(&hw->base);
    }
    gpgpu_vm_put(old);
    mutex_unlock(&gpu->submit_lock);
    if (full) {
        gpgpu_migrate_reset_unlock(gpu);
        gpgpu_private_reset_unlock(gpu);
    }
    drm_dev_exit(idx);
    return 0;
}

/* 中断只是提醒重新读完成事实，status/seqno才决定是否完成。
 * 先ACK观察到的位，再走幂等完成路径；没有本设备状态就返回IRQ_NONE。 */
static irqreturn_t gpgpu_irq(int irq, void *data)
{
    struct gpgpu_accel *gpu = data;
    int idx;
    u32 status;

    if (!drm_dev_enter(&gpu->drm, &idx))
        return IRQ_NONE;
    status = hw_read(gpu, GPGPU_REG_IRQ_STATUS);
    if (status) {
        gpgpu_count(gpu, GS_IRQ, 1);
        hw_write(gpu, GPGPU_REG_IRQ_ACK, status);
        if (status & GPGPU_V3_IRQ_FAULT)
            gpgpu_fault_kick(gpu);
        gpgpu_complete(gpu, 0, NULL);
    }
    drm_dev_exit(idx);
    return status ? IRQ_HANDLED : IRQ_NONE;
}

/* delayed_work既补偿DROP_IRQ，也检查设备deadline；只在仍有pending时重排，
 * 避免空闲时持续轮询。unplug先禁止新任务，再同步取消此work。 */
static void gpgpu_poll(struct work_struct *work)
{
    struct gpgpu_accel *gpu = container_of(to_delayed_work(work),
                                           struct gpgpu_accel, poll_work);
    int idx;

    if (!drm_dev_enter(&gpu->drm, &idx))
        return;
    gpgpu_count(gpu, GS_POLL, 1);
    /* 不能依赖IRQ_STATUS：ACK只清提醒，FQ producer才是缺页事实。 */
    gpgpu_fault_kick(gpu);
    gpgpu_complete(gpu, 0, NULL);
    if (!READ_ONCE(gpu->stopping) && READ_ONCE(gpu->pending))
        mod_delayed_work(system_dfl_wq, &gpu->poll_work, GPGPU_POLL_DELAY);
    drm_dev_exit(idx);
}

/* scheduler确认依赖已终态后调用，不表示依赖成功，故还要逐叶传播errno。
 * 返回独立hardware fence给框架；ERR_PTR必须是负errno，不能误用成功状态1。
 * 普通任务只校验/安装/发布已准备批次，不再读取用户数组；managed准备
 * 可在下方无锁窗口借助HMM短暂持页，但不会在ring锁内进入MM。 */
static struct dma_fence *gpgpu_run_job(struct drm_sched_job *base)
{
    struct gpgpu_job *job = container_of(base, struct gpgpu_job, base);
    struct gpgpu_accel *gpu = job->gpu;
    struct dma_fence *dep, *leaf;
    struct dma_fence_unwrap iter;
    unsigned long index, flags;
    unsigned i;
    u32 caps;
    int ret = 0, idx;

    if (job->start_gate) {
        /* 不能持SRCU/ring锁等待准备者，否则remove或notifier可能需要它们。
         * 门闩有界；未就绪/快照已失效的任务从不安装旧PFN。 */
        if (!wait_for_completion_timeout(&job->start_gate->ready, GPGPU_JOB_TIMEOUT * 2))
            return ERR_PTR(-ETIMEDOUT);
        if (job->start_gate->error)
            return ERR_PTR(job->start_gate->error);
    }

    /* 标准 scheduler 等待依赖，但不替驱动传播依赖的设备错误。 */
    xa_for_each(&base->dependencies, index, dep) {
        dma_fence_unwrap_for_each(leaf, &iter, dep) {
            int status = dma_fence_get_status(leaf);

            /* 1 表示成功，0 表示未完成，只有负数才是 errno。 */
            if (status < 0)
                return ERR_PTR(status);
        }
    }
    /* 只在依赖终态后准备：此处未持submit/ring/SRCU/lease锁，HMM可睡眠。
     * 目标是本job私有根，硬件尚不可达；失败沿原scheduler fence回收租期。
     * run_job随后在ring_lock内复查cancel/epoch，防止MM失效与首次安装交错。 */
    if (job->lease && (ret = gpgpu_userptr_prefetch_start(job->lease)))
        return ERR_PTR(ret);
    if (!drm_dev_enter(&gpu->drm, &idx))
        return ERR_PTR(-ENODEV);
    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (gpu->stopping || job->epoch != gpu->reset_epoch) {
        ret = gpu->stopping ? -ENODEV : -ECANCELED;
        goto out;
    }
    if (job->formal && (job->ctx->vm_epoch != gpu->reset_epoch ||
                        READ_ONCE(job->ctx->fault_reason))) {
        ret = -EIO;
        goto out;
    }
    /* credit_limit=1 之外仍检查整个 descriptor 批次的容量。 */
    if (gpu->pending ||
        (u32)(gpu->tail - hw_read(gpu, GPGPU_REG_QUEUE_HEAD)) +
            job->ndescs > GPGPU_QUEUE_ENTRIES) {
        ret = -ENOSPC;
        goto out;
    }
    if (job->formal && job->image->userptr_revoked) {
        ret = -ECANCELED;
        goto out;
    }
    if (job->formal && (ret = gpgpu_fault_job_start(gpu, job->image)))
        goto out;
    if (job->formal) {
        ret = gpgpu_vm_install(job->ctx, job->image, job->descs[0].payload,
                               &job->descs[0].opcode, &job->retired_active);
        if (ret)
            goto out;
    }
    /* 数据指令能QUIET时只让终态FENCE通知；减少IRQ不改变每条seqno更新语义。 */
    caps = hw_read(gpu, GPGPU_REG_DEVICE_CAPS);
    for (i = 0; i < job->ndescs; i++) {
        struct gpgpu_command_desc *desc = &job->descs[i];
        unsigned slot = (gpu->tail + i) & (GPGPU_QUEUE_ENTRIES - 1);

        desc->seqno = cpu_to_le64(++gpu->next_seqno);
        if (desc->opcode == GPGPU_V2_CMD_COPY || desc->opcode == GPGPU_CMD_COMPUTE)
            job->hw->fault_seqno = gpu->next_seqno;
        if (desc->opcode == GPGPU_CMD_DMA)
            gpgpu_count(gpu, GS_COPY_BYTES,
                        get_unaligned_le32(desc->payload + GPGPU_DMA_PAYLOAD_LENGTH));
        else if (desc->opcode == GPGPU_V2_CMD_COPY)
            gpgpu_count(gpu, GS_COPY_BYTES,
                        get_unaligned_le32(desc->payload + GPGPU_V2_COPY_LENGTH_OFF));
        if ((desc->opcode == GPGPU_CMD_DMA || desc->opcode == GPGPU_CMD_COMPUTE ||
             desc->opcode == GPGPU_V2_CMD_COPY) &&
            (caps & GPGPU_V2_CAP_BATCH_IRQ))
            desc->flags = GPGPU_V2_DESC_QUIET;
        memcpy(gpu->ring + slot * GPGPU_DESC_BYTES, desc, sizeof(*desc));
    }
    job->hw->transport_seqno = gpu->next_seqno;
    job->hw->epoch = gpu->reset_epoch;
    job->hw->ctx = job->ctx;
    job->hw->formal = job->formal;
    /* replay设备允许有界HMM修复，不能沿用1秒旧watchdog提前取消合法任务。
     * 总deadline只设置一次，RESUME不续期；QEMU仍有每次1秒修复和总5秒限制。 */
    job->hw->deadline = jiffies + (gpu->replay ?
                                   msecs_to_jiffies(GPGPU_USERPTR_DEMAND_TIMEOUT_MS) :
                                   GPGPU_JOB_TIMEOUT);
    job->hw->context_epoch = gpu->hw_generation;
    job->hw->device_epoch = (u64)hw_read(gpu, GPGPU_V2_REG_RESET_EPOCH_HI) << 32 |
                                 hw_read(gpu, GPGPU_V2_REG_RESET_EPOCH_LO);
    job->hw->started_ns = ktime_get_ns();
    gpgpu_count(gpu, GS_QUEUE_NS, job->hw->started_ns - job->hw->submitted_ns);
    gpgpu_count(gpu, GS_RUN, 1);
    gpgpu_count(gpu, GS_DESCRIPTORS, job->ndescs);
    trace_gpgpu_accel_event(gpu->pdev->devfn, 2, job->ctx->logical_context_id,
        job->epoch, gpu->next_seqno, 0, 0, 0);
    gpu->pending = job->hw;
    dma_fence_get(&job->hw->base);
    gpu->tail += job->ndescs;
    hw_write(gpu, GPGPU_REG_IRQ_ACK, GPGPU_IRQ_ALL | GPGPU_V3_IRQ_FAULT);
    hw_write(gpu, GPGPU_REG_IRQ_ENABLE,
             job->test_flags & GPGPU_TEST_DROP_IRQ ? 0 : GPGPU_IRQ_ALL |
             ((gpu->replay && !READ_ONCE(gpgpu_fault_poll_only)) ? GPGPU_V3_IRQ_FAULT : 0));
    /* coherent 不是发布屏障：先让整个批次可见，最后只敲一次 32 位 doorbell。 */
    dma_wmb();
    if (job->test_flags & GPGPU_TEST_DELAY) {
        job->hw->publish_at = jiffies + msecs_to_jiffies(100);
        job->hw->delayed_tail = gpu->tail;
    } else if (!(job->test_flags & GPGPU_TEST_HANG)) {
        gpgpu_count(gpu, GS_DOORBELLS, 1);
        writel(gpu->tail, gpu->doorbell + GPGPU_DOORBELL_QUEUE0);
    }
    mod_delayed_work(system_dfl_wq, &gpu->poll_work, GPGPU_POLL_DELAY);
out:
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    drm_dev_exit(idx);
    return ret ? ERR_PTR(ret) : dma_fence_get(&job->hw->base);
}

/* scheduler 超时回调：只取消仍匹配该批次的 hw fence，不碰已换上的新任务。 */
static enum drm_gpu_sched_stat gpgpu_timeout(struct drm_sched_job *base)
{
    struct gpgpu_job *job = container_of(base, struct gpgpu_job, base);
    int idx;

    /* 旧模式1秒poll deadline/5秒scheduler；replay为6秒/8秒。
     * 后者不抢先取消设备允许的5秒总任务预算，也不随每次RESUME续期。 */
    if (drm_dev_enter(&job->gpu->drm, &idx)) {
        /* 超时回调可能晚到，绝不能取消已经换上的下一条任务。 */
        gpgpu_complete(job->gpu, -ETIMEDOUT, job->hw);
        drm_dev_exit(idx);
    }
    return DRM_GPU_SCHED_STAT_NO_HANG;
}

/* 独立工作队列上的最终释放：放下 DRM/module 引用后释放 job 本体。 */
static void gpgpu_job_release(struct work_struct *work)
{
    struct gpgpu_job *job = container_of(work, struct gpgpu_job, release_work);

    /* 最后一个 DRM put 可触发 sched_fini，不能在 scheduler 自己的 worker 内等待自己。 */
    drm_dev_put(&job->gpu->drm);
    kfree(job);
    module_put(THIS_MODULE);
}

/* scheduler的统一终态回调，既包含真正运行过的job，也包含依赖失败/旧epoch取消。
 * 对外先固定错误并signal独立done，然后放BO/页表；资源全回收可以晚于用户wait。
 * 最后设备put另排release_work，防止在scheduler线程内等待自己的fini。 */
static void gpgpu_job_free(struct drm_sched_job *base)
{
    struct gpgpu_job *job = container_of(base, struct gpgpu_job, base);
    int error = base->s_fence->finished.error;
    unsigned i;

    if (job->formal && base->s_fence->finished.error &&
        job->ctx->vm_epoch == READ_ONCE(job->gpu->reset_epoch))
        cmpxchg(&job->ctx->fault_reason, 0,
                GPGPU_ACCEL_FAULT_ERRNO | -base->s_fence->finished.error);
    gpgpu_count(job->gpu, GS_FINISHED, 1);
    gpgpu_count(job->gpu, GS_ERRORS, !!base->s_fence->finished.error);
    gpgpu_userptr_finish(job->lease);
    /* 覆盖未run即取消的job：先固定context错误，再发布独立完成事实。
     * 必须先signal再put BO，外部exporter的最终unmap可能等待resv中的本fence；
     * 此时scheduler已确认硬件停止，提前通知不会让用户复用仍被DMA访问的内存。 */
    if (error)
        dma_fence_set_error(&job->done->base, error);
    dma_fence_signal(&job->done->base);
    drm_sched_job_cleanup(base);
    for (i = 0; i < job->nobjects; i++)
        drm_gem_object_put(job->objects[i]);
    gpgpu_vm_put(job->image);
    gpgpu_vm_put(job->old_plan);
    gpgpu_vm_put(job->retired_active);
    gpgpu_vm_put(job->hw->reset_image);
    if (job->counted)
        gpgpu_count(job->gpu, GS_JOBS, -1);
    trace_gpgpu_accel_event(job->gpu->pdev->devfn, 4, job->ctx->logical_context_id,
        job->epoch, job->hw->transport_seqno, 0, 0, 0);
    dma_fence_put(&job->hw->base);
    kfree(job->descs);
    atomic_dec(&job->ctx->pending_jobs);
    dma_fence_put(&job->done->base);
    if (job->start_gate)
        kref_put(&job->start_gate->ref, start_gate_free);
    gpgpu_file_put(job->ctx);
    INIT_WORK(&job->release_work, gpgpu_job_release);
    queue_work(gpgpu_release_wq, &job->release_work);
}

/* scheduler 后端回调：run/free 都回到本文件的统一发布/回收路径。 */
static const struct drm_sched_backend_ops gpgpu_sched_ops = {
    .run_job = gpgpu_run_job,
    .timedout_job = gpgpu_timeout,
    .free_job = gpgpu_job_free,
};

/* drmm 回调：最后一个 DRM 引用消失后销毁 scheduler 本体。 */
static void gpgpu_sched_fini(struct drm_device *drm, void *data)
{
    struct gpgpu_accel *gpu = to_gpgpu(drm);

    drm_sched_fini(&gpu->sched);
}

/* 结束绑定期硬件资源，不立即销毁scheduler对象：已有entity仍需错误回收。
 * 顺序是禁止运行 -> 停poll/完成错误 -> 停设备 -> 回收根 -> IRQ -> coherent ring。 */
void gpgpu_sched_unplug(struct gpgpu_accel *gpu)
{
    struct gpgpu_vm_image *image;
    unsigned long flags;
    unsigned i;

    spin_lock_irqsave(&gpu->ring_lock, flags);
    gpu->stopping = true;
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    /* root诊断可能暂停了取job；解绑仍须允许旧entity走ENODEV终态与回收。 */
    drm_sched_wqueue_start(&gpu->sched);
    cancel_delayed_work_sync(&gpu->poll_work);
    gpgpu_complete(gpu, -ENODEV, NULL);
    hw_write(gpu, GPGPU_REG_IRQ_ENABLE, 0);
    hw_write(gpu, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_RESET);
    spin_lock_irqsave(&gpu->ring_lock, flags);
    image = gpgpu_vm_hw_clear(gpu);
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    /* 先停止并确认旧访问不可达，再通知notifier/ioctl可以归还pin。
     * 必须早于cancel_work_sync：worker可能正等lease锁，而notifier持lease
     * 等这个停止事实。完成通知解开该等待链，之后再排空worker和租期。 */
    complete_all(&gpu->dma_stopped);
    gpgpu_vm_put(image);
    for (i = 0; i < gpu->irq_count; i++)
        free_irq(pci_irq_vector(gpu->pdev, i), gpu);
    gpu->irq_count = 0;
    pci_free_irq_vectors(gpu->pdev);
    gpgpu_fault_fini(gpu);
    dma_free_coherent(&gpu->pdev->dev, GPGPU_RING_BYTES,
                      gpu->ring, gpu->ring_dma);
    gpu->ring = NULL;
    /* scheduler 仍服务于已有 entity 的错误回收，最后一个 DRM 引用消失才 fini。 */
}

/* 建立设备传输层：coherent ring、旧三路/replay四路MSI-X和单engine scheduler。
 * 设备timer/IRQ/ring按绑定期回收；scheduler本体通过drmm跟随最后DRM引用。 */
int gpgpu_sched_init(struct gpgpu_accel *gpu)
{
    struct drm_sched_init_args args = {
        .ops = &gpgpu_sched_ops,
        .num_rqs = DRM_SCHED_PRIORITY_COUNT,
        .credit_limit = 1,
        .timeout = msecs_to_jiffies(gpu->replay ? 8000 : 5000),
        .name = "gpgpu-queue0",
        .dev = &gpu->pdev->dev,
    };
    const char *names[] = { "gpgpu-accel-compute", "gpgpu-accel-dma",
                            "gpgpu-accel-error", "gpgpu-accel-fault" };
    int ret;

    mutex_init(&gpu->submit_lock);
    spin_lock_init(&gpu->ring_lock);
    INIT_DELAYED_WORK(&gpu->poll_work, gpgpu_poll);
    gpu->ring = dma_alloc_coherent(&gpu->pdev->dev, GPGPU_RING_BYTES,
                                   &gpu->ring_dma, GFP_KERNEL);
    if (!gpu->ring)
        return -ENOMEM;
    ret = gpgpu_fault_init(gpu);
    if (ret)
        goto free_ring;
    ret = pci_alloc_irq_vectors(gpu->pdev, gpu->replay ? 4 : 3,
                                gpu->replay ? 4 : 3, PCI_IRQ_MSIX);
    if (ret < 0)
        goto free_fault;
    for (; gpu->irq_count < (gpu->replay ? 4 : 3); gpu->irq_count++) {
        ret = request_irq(pci_irq_vector(gpu->pdev, gpu->irq_count), gpgpu_irq,
                          0, names[gpu->irq_count], gpu);
        if (ret)
            goto free_irq;
    }
    gpgpu_ring_reset(gpu);
    ret = drm_sched_init(&gpu->sched, &args);
    if (ret)
        goto free_irq;
    ret = drmm_add_action_or_reset(&gpu->drm, gpgpu_sched_fini, NULL);
    if (!ret)
        return 0;
free_irq:
    gpgpu_sched_unplug(gpu);
    return ret;
free_fault:
    gpgpu_fault_fini(gpu);
free_ring:
    dma_free_coherent(&gpu->pdev->dev, GPGPU_RING_BYTES, gpu->ring, gpu->ring_dma);
    return ret;
}

/* 相同GEM对象只get一次并合并访问模式；不同对象共享resv的情况在publish再归并。 */
static int gpgpu_job_object(struct gpgpu_job *job, struct drm_file *file,
                            u32 handle, u32 access)
{
    struct drm_gem_object *obj = drm_gem_object_lookup(file, handle);
    unsigned i;

    if (!obj)
        return -ENOENT;
    for (i = 0; i < job->nobjects; i++) {
        if (obj == job->objects[i]) {
            job->access[i] |= access;
            drm_gem_object_put(obj);
            return i;
        }
    }
    if (job->nobjects == GPGPU_JOB_OBJECTS) {
        drm_gem_object_put(obj);
        return -E2BIG;
    }
    i = job->nobjects++;
    job->objects[i] = obj;
    job->access[i] = access;
    return i;
}

/* 从预分配数组取一条，容量包括最后的FENCE；超过就整体拒绝，不发布半个job。
 * 版本/长度显式小端；正式路径会统一改成v2并附加context_id。 */
static struct gpgpu_command_desc *gpgpu_job_desc(struct gpgpu_job *job, u8 opcode)
{
    struct gpgpu_command_desc *desc;

    if (job->ndescs == job->desc_capacity)
        return NULL;
    desc = &job->descs[job->ndescs++];
    desc->version = cpu_to_le16(1);
    desc->size = cpu_to_le16(sizeof(*desc));
    desc->opcode = opcode;
    return desc;
}

/* 仅旧特权验收路径：把授权BO/offset转换为v1 DMA段，不接受用户裸物理地址。
 * 每段同时受源SG连续长度、目标连续长度及64KiB上限约束；保留终态FENCE位置。 */
static int gpgpu_prepare_copy(struct gpgpu_job *job, struct drm_file *file,
                              const struct drm_gpgpu_test_job *args)
{
    struct drm_gem_object *src, *dst;
    u64 soff = args->src_offset, doff = args->dst_offset, left = args->bytes;
    int s, d, ret;

    s = gpgpu_job_object(job, file, args->src_handle, GPGPU_ACCEL_BO_READ);
    if (s < 0)
        return s;
    d = gpgpu_job_object(job, file, args->dst_handle, GPGPU_ACCEL_BO_WRITE);
    if (d < 0)
        return d;
    src = job->objects[s];
    dst = job->objects[d];
    if (!left || soff > src->size || left > src->size - soff ||
        doff > dst->size || left > dst->size - doff ||
        (src->resv == dst->resv && soff < doff + left && doff < soff + left))
        return -EINVAL;
    /* v1 不支持 SYSTEM->SYSTEM；不偷用 CPU memcpy 冒充设备 DMA。 */
    if (gpgpu_is_system(src) && gpgpu_is_system(dst))
        return -EOPNOTSUPP;
    while (left) {
        struct gpgpu_command_desc *desc;
        u64 sa, da, sl, dl, chunk;
        u8 ss, ds;

        ret = gpgpu_bo_dma_span(src, soff, &sa, &sl, &ss);
        if (ret)
            return ret;
        ret = gpgpu_bo_dma_span(dst, doff, &da, &dl, &ds);
        if (ret)
            return ret;
        chunk = min_t(u64, min(left, min(sl, dl)), GPGPU_COPY_CHUNK);
        desc = gpgpu_job_desc(job, GPGPU_CMD_DMA);
        if (!desc)
            return -E2BIG;
        put_unaligned_le64(sa, desc->payload + GPGPU_DMA_PAYLOAD_SRC);
        put_unaligned_le64(da, desc->payload + GPGPU_DMA_PAYLOAD_DST);
        put_unaligned_le32(chunk, desc->payload + GPGPU_DMA_PAYLOAD_LENGTH);
        desc->payload[GPGPU_DMA_PAYLOAD_SRC_SPACE] = ss;
        desc->payload[GPGPU_DMA_PAYLOAD_DST_SPACE] = ds;
        soff += chunk;
        doff += chunk;
        left -= chunk;
    }
    return 0;
}

/* 调用者持submit_lock，把对象锁/依赖/输出点发布连成一次事务。
 * 锁顺序是submit_lock -> drm_exec/resv；IRQ不反向获取这些可睡眠锁。
 * 所有可失败准备都在arm之前；只有成功返回才将job所有权交给scheduler。 */
static int gpgpu_job_publish(struct gpgpu_job *job, struct drm_file *file,
                             u32 in_handle, u64 in_point, u32 out_handle, u64 out_point)
{
    struct gpgpu_accel *gpu = job->gpu;
    struct gpgpu_file *ctx = job->ctx;
    struct drm_syncobj *out = NULL;
    struct dma_fence_chain *chain = NULL;
    struct dma_fence *input = NULL, *previous = NULL;
    struct drm_exec exec;
    struct dma_resv **lease_resvs = NULL;
    unsigned lease_count = 0;
    u64 sync_started_ns = 0;
    unsigned i, j;
    bool initialized = false;
    int ret;

    if ((!in_handle && in_point) || (!out_handle && out_point) ||
        (in_handle && in_handle == out_handle && (!out_point || in_point >= out_point)))
        return -EINVAL;
    if (job->formal && job->ctx->vm_epoch != READ_ONCE(gpu->reset_epoch))
        return -ENODEV;
    job->epoch = READ_ONCE(gpu->reset_epoch);
    if (in_handle) {
        /* flags=0 拒绝尚未提交的未来点，防止用户构造不可回收的等待环。 */
        ret = drm_syncobj_find_fence(file, in_handle, in_point, 0, &input);
        if (ret)
            goto unlock_submit;
    }
    if (out_handle) {
        out = drm_syncobj_find(file, out_handle);
        if (!out) {
            ret = -ENOENT;
            goto unlock_submit;
        }
        previous = drm_syncobj_fence_get(out);
        if ((out_point && previous &&
             (!dma_fence_is_chain(previous) || out_point <= previous->seqno)) ||
            (!out_point && previous && dma_fence_is_chain(previous))) {
            ret = -EINVAL;
            goto unlock_submit;
        }
        if (out_point) {
            chain = dma_fence_chain_alloc();
            if (!chain) {
                ret = -ENOMEM;
                goto unlock_submit;
            }
        }
    }
    ret = drm_sched_job_init(&job->base, &ctx->entity, 1, NULL, file->client_id);
    if (ret)
        goto unlock_submit;
    initialized = true;
    sync_started_ns = ktime_get_ns();
    gpgpu_count(gpu, GS_SYNC_OBJECTS, job->nobjects);
    drm_exec_init(&exec, DRM_EXEC_INTERRUPTIBLE_WAIT | DRM_EXEC_IGNORE_DUPLICATES,
                  job->nobjects);
    /* 多BO不可按用户数组顺序硬套mutex；drm_exec处理锁冲突回退/重试，
     * prepare同时为稍后add_fence预留空间，避免发布到一半再分配失败。 */
    if (job->short_lease) {
        /* notifier 可能正持 mmap 写锁等待租期；短租期不能反向等待另一个
         * exporter 的 resv 持锁者。逐个 trylock，竞争立即回滚为 -EBUSY。
         * 普通异步 BO 任务继续采用 drm_exec 的完整 WW 重试，不改变既有行为。 */
        lease_resvs = kcalloc(job->nobjects, sizeof(*lease_resvs), GFP_KERNEL);
        if (!lease_resvs) {
            ret = -ENOMEM;
            goto fini_exec;
        }
        for (i = 0; i < job->nobjects; i++) {
            struct dma_resv *resv = job->objects[i]->resv;

            for (j = 0; j < lease_count; j++)
                if (lease_resvs[j] == resv)
                    break;
            if (j < lease_count)
                continue;
            if (!dma_resv_trylock(resv)) {
                ret = -EBUSY;
                goto fini_exec;
            }
            lease_resvs[lease_count++] = resv;
            ret = dma_resv_reserve_fences(resv, 1);
            if (ret)
                goto fini_exec;
        }
    } else {
        drm_exec_until_all_locked(&exec) {
            for (i = 0; i < job->nobjects; i++) {
                ret = drm_exec_prepare_obj(&exec, job->objects[i], 1);
                drm_exec_retry_on_contention(&exec);
                if (ret)
                    goto fini_exec;
            }
        }
    }
    /* 即使前序 bind 失败，也不能让后续计算跳过它使用尚未安装的新根。 */
    /* VM顺序、用户显式依赖和共享BO隐式依赖取并集，不以其中一个替代其他。 */
    if (job->formal && ctx->last_vm_fence) {
        ret = drm_sched_job_add_dependency(&job->base, dma_fence_get(ctx->last_vm_fence));
        if (ret)
            goto fini_exec;
    }
    if (input) {
        ret = drm_sched_job_add_dependency(&job->base, dma_fence_get(input));
        if (ret)
            goto fini_exec;
    }
    for (i = 0; i < job->nobjects; i++) {
        u32 access = job->access[i];

        /* 跨设备导入对象可能共用 resv；先求访问并集，再收集一次依赖。 */
        for (j = 0; j < job->nobjects; j++)
            if (job->objects[j]->resv == job->objects[i]->resv)
                access |= job->access[j];
        job->access[i] = access;
        ret = drm_sched_job_add_implicit_dependencies(&job->base, job->objects[i],
                                                      access & GPGPU_ACCEL_BO_WRITE);
        if (ret)
            goto fini_exec;
    }
    /* 短pin不得等用户可永久悬挂的外部fence；在resv锁内检查已收集依赖。
     * 失败仍在arm前，由formal_abort统一回滚，不发布输出对象。 */
    if (job->short_lease) {
        struct dma_fence *dep;
        unsigned long index;

        xa_for_each(&job->base.dependencies, index, dep) {
            if (!dma_fence_is_signaled(dep)) {
                ret = -EBUSY;
                goto fini_exec;
            }
        }
    }
    /* 从这里开始不再有可失败的分配：arm -> resv/syncobj -> push 是一个发布事务。 */
    if (job->formal) {
        job->test_flags = atomic_xchg(&gpu->inject_next, 0);
        if (job->test_flags & GPGPU_TEST_BAD_DESC)
            job->descs[0].version = 0;
    }
    job->counted = true;
    /* 同entity共享一个fence context，resv才能只保留其最新依赖。每job新建
     * context会让128个排队任务积累近似O(J^2)的依赖，破坏背压和短任务延迟。 */
    dma_fence_init64(&job->done->base, &gpgpu_fence_ops, NULL,
                     ctx->done_context, ++ctx->done_seqno);
    job->hw->submitted_ns = ktime_get_ns();
    gpgpu_count(gpu, GS_JOBS, 1);
    gpgpu_count(gpu, GS_SUBMITTED, 1);
    trace_gpgpu_accel_event(gpu->pdev->devfn, 1, ctx->logical_context_id,
        job->epoch, 0, job->formal && job->ndescs > 2 ?
        get_unaligned_le64(job->descs[1].payload) : 0, 0, 0);
    drm_sched_job_arm(&job->base);
    set_bit(DRM_SCHED_FENCE_DONT_PIPELINE, &job->base.s_fence->finished.flags);
    for (i = 0; i < job->nobjects; i++)
        dma_resv_add_fence(job->objects[i]->resv, &job->done->base,
                           job->access[i] & GPGPU_ACCEL_BO_WRITE ?
                               DMA_RESV_USAGE_WRITE : DMA_RESV_USAGE_READ);
    /* point=0替换binary fence；非零point追加timeline链，chain所有权交给syncobj。 */
    if (out) {
        if (chain) {
            drm_syncobj_add_point(out, chain, &job->done->base,
                                  out_point);
            chain = NULL;   /* syncobj 接管 chain */
        } else {
            drm_syncobj_replace_fence(out, &job->done->base);
        }
    }
    if (job->formal) {
        if (job->bind) {
            /* 这是计划提交点，不是硬件换根点；旧计划引用转交job延迟回收。 */
            job->old_plan = ctx->planned;
            ctx->planned = gpgpu_vm_get(job->image);
        }
        dma_fence_put(ctx->last_vm_fence);
        ctx->last_vm_fence = dma_fence_get(&job->done->base);
    }
    drm_sched_entity_push_job(&job->base);
    ret = 0;
fini_exec:
    gpgpu_count(gpu, GS_SYNC_NS, ktime_get_ns() - sync_started_ns);
    while (lease_count)
        dma_resv_unlock(lease_resvs[--lease_count]);
    kfree(lease_resvs);
    drm_exec_fini(&exec);
unlock_submit:
    dma_fence_put(input);
    dma_fence_put(previous);
    if (chain)
        dma_fence_chain_free(chain);
    if (out)
        drm_syncobj_put(out);
    if (ret && initialized)
        drm_sched_job_cleanup(&job->base);
    return ret;
}

/* 3C的root专用过渡验收面，默认关闭；不等同于普通用户正式GPUVA SUBMIT。
 * 故障标志只影响本次任务，复制用户access表一次后便不再引用用户内存。 */
int gpgpu_test_submit(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_test_job *args = data;
    struct gpgpu_accel *gpu = to_gpgpu(drm);
    struct gpgpu_file *ctx = file->driver_priv;
    struct drm_gpgpu_bo_access *accesses = NULL;
    struct gpgpu_job *job;
    unsigned i;
    int ret, idx;

    if (!enable_test_submit || !capable(CAP_SYS_ADMIN))
        return -EPERM;
    if (args->size != sizeof(*args) || args->version != GPGPU_ACCEL_UAPI_VERSION ||
        args->flags || args->reserved || args->reserved2 ||
        args->op > GPGPU_TEST_COPY ||
        args->access_count > GPGPU_ACCEL_MAX_ACCESS_BOS ||
        (!!args->access_count != !!args->accesses_ptr) ||
        (args->test_flags & ~(GPGPU_TEST_DROP_IRQ | GPGPU_TEST_BAD_DESC |
                              GPGPU_TEST_HANG | GPGPU_TEST_DELAY)) ||
        ((args->test_flags & (GPGPU_TEST_HANG | GPGPU_TEST_DELAY)) ==
         (GPGPU_TEST_HANG | GPGPU_TEST_DELAY)) ||
        (!args->in_syncobj && args->in_point) ||
        (!args->out_syncobj && args->out_point) ||
        (args->in_syncobj && args->in_syncobj == args->out_syncobj &&
         (!args->out_point || args->in_point >= args->out_point)) ||
        (args->op == GPGPU_TEST_NOP && (args->src_handle || args->dst_handle ||
                                        args->src_offset || args->dst_offset ||
                                        args->bytes)))
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    if (atomic_inc_return(&ctx->pending_jobs) > GPGPU_PENDING_LIMIT) {
        atomic_dec(&ctx->pending_jobs);
        ret = -EAGAIN;
        goto exit_dev;
    }
    job = kzalloc(sizeof(*job), GFP_KERNEL);
    if (!job) {
        atomic_dec(&ctx->pending_jobs);
        ret = -ENOMEM;
        goto exit_dev;
    }
    job->gpu = gpu;
    job->ctx = ctx;
    job->test_flags = args->test_flags;
    kref_get(&ctx->ref);
    drm_dev_get(drm);
    __module_get(THIS_MODULE);   /* 覆盖异步 job/device 引用的最后释放回调。 */
    job->hw = kzalloc(sizeof(*job->hw), GFP_KERNEL);
    job->done = gpgpu_done_alloc();
    job->desc_capacity = GPGPU_QUEUE_ENTRIES;
    job->descs = kcalloc(job->desc_capacity, sizeof(*job->descs), GFP_KERNEL);
    if (!job->hw || !job->done || !job->descs) {
        ret = -ENOMEM;
        goto free_job;
    }
    spin_lock_init(&job->hw->lock);
    /* fence 自身的序号不等于 transport seqno，也不等于用户的 timeline point。 */
    dma_fence_init(&job->hw->base, &gpgpu_fence_ops, &job->hw->lock,
                   dma_fence_context_alloc(1), 1);
    set_bit(DMA_FENCE_FLAG_SEQNO64_BIT, &job->hw->base.flags);
    if (args->access_count) {
        accesses = memdup_array_user(u64_to_user_ptr(args->accesses_ptr),
                                     args->access_count, sizeof(*accesses));
        if (IS_ERR(accesses)) {
            ret = PTR_ERR(accesses);
            accesses = NULL;
            goto free_job;
        }
        for (i = 0; i < args->access_count; i++) {
            if (!accesses[i].access || (accesses[i].access &
                ~(GPGPU_ACCEL_BO_READ | GPGPU_ACCEL_BO_WRITE))) {
                ret = -EINVAL;
                goto free_job;
            }
            ret = gpgpu_job_object(job, file, accesses[i].handle, accesses[i].access);
            if (ret < 0)
                goto free_job;
        }
    }
    if (args->op == GPGPU_TEST_COPY) {
        ret = gpgpu_prepare_copy(job, file, args);
        if (ret)
            goto free_job;
    } else {
        gpgpu_job_desc(job, GPGPU_CMD_NOP);
    }
    if (!gpgpu_job_desc(job, GPGPU_CMD_FENCE)) {
        ret = -E2BIG;
        goto free_job;
    }
    if (args->test_flags & GPGPU_TEST_BAD_DESC)
        job->descs[0].version = 0;   /* 真实设备校验错误，不在软件中伪造完成。 */

    mutex_lock(&gpu->submit_lock);
    ret = gpgpu_job_publish(job, file, args->in_syncobj, args->in_point,
                            args->out_syncobj, args->out_point);
    mutex_unlock(&gpu->submit_lock);
    if (!ret)
        job = NULL;
free_job:
    kfree(accesses);
    if (job) {
        for (i = 0; i < job->nobjects; i++)
            drm_gem_object_put(job->objects[i]);
        if (job->hw && job->hw->base.ops)
            dma_fence_put(&job->hw->base);
        else
            kfree(job->hw);
        kfree(job->done);   /* 未发布的完成fence尚未初始化，也未交给任何resv/syncobj。 */
        kfree(job->descs);
        atomic_dec(&ctx->pending_jobs);
        gpgpu_file_put(ctx);
        drm_dev_put(drm);
        kfree(job);
        module_put(THIS_MODULE);
    }
exit_dev:
    drm_dev_exit(idx);
    return ret;
}

/* 未发布任务的析构与 scheduler free_job 分开，绝不 cleanup 未初始化的 sched job。 */
static void formal_abort(struct gpgpu_job *job)
{
    unsigned i;

    gpgpu_userptr_finish(job->lease);

    for (i = 0; i < job->nobjects; i++)
        drm_gem_object_put(job->objects[i]);
    gpgpu_vm_put(job->image);
    if (job->hw && job->hw->base.ops)
        dma_fence_put(&job->hw->base);
    else
        kfree(job->hw);
    kfree(job->done);
    kfree(job->descs);
    if (job->start_gate)
        kref_put(&job->start_gate->ref, start_gate_free);
    atomic_dec(&job->ctx->pending_jobs);
    gpgpu_file_put(job->ctx);
    drm_dev_put(&job->gpu->drm);
    kfree(job);
    module_put(THIS_MODULE);
}

/* 正式路径先占pending额度并保活ctx/device/module；后续任何失败走formal_abort。
 * 只分配3条descriptor：VM安装、可选COMPUTE/COPY、终态FENCE；纯bind只用2条。 */
static struct gpgpu_job *formal_alloc(struct gpgpu_file *ctx)
{
    struct gpgpu_job *job;

    if (ctx->vm_epoch != READ_ONCE(ctx->gpu->reset_epoch) || READ_ONCE(ctx->fault_reason))
        return ERR_PTR(-EIO);
    if (atomic_inc_return(&ctx->pending_jobs) > GPGPU_PENDING_LIMIT) {
        atomic_dec(&ctx->pending_jobs);
        return ERR_PTR(-EAGAIN);
    }
    job = kzalloc(sizeof(*job), GFP_KERNEL);
    if (!job) {
        atomic_dec(&ctx->pending_jobs);
        return ERR_PTR(-ENOMEM);
    }
    job->gpu = ctx->gpu;
    job->ctx = ctx;
    job->formal = true;
    kref_get(&ctx->ref);
    drm_dev_get(&ctx->gpu->drm);
    __module_get(THIS_MODULE);
    job->hw = kzalloc(sizeof(*job->hw), GFP_KERNEL);
    job->done = gpgpu_done_alloc();
    job->desc_capacity = GPGPU_FORMAL_DESCS;
    job->descs = kcalloc(job->desc_capacity, sizeof(*job->descs), GFP_KERNEL);
    if (!job->hw || !job->done || !job->descs) {
        formal_abort(job);
        return ERR_PTR(-ENOMEM);
    }
    spin_lock_init(&job->hw->lock);
    dma_fence_init(&job->hw->base, &gpgpu_fence_ops, &job->hw->lock,
                   dma_fence_context_alloc(1), 1);
    set_bit(DMA_FENCE_FLAG_SEQNO64_BIT, &job->hw->base.flags);
    gpgpu_job_desc(job, GPGPU_V2_CMD_VM_BIND);
    return job;
}

/* 从可信页表快照收集BO引用，不能只信用户上报的handle列表来决定同步范围。 */
static int formal_object(struct gpgpu_job *job, struct drm_gem_object *obj, u32 access)
{
    unsigned i;

    for (i = 0; i < job->nobjects; i++)
        if (job->objects[i] == obj) {
            job->access[i] |= access;
            return 0;
        }
    if (job->nobjects == GPGPU_JOB_OBJECTS)
        return -E2BIG;
    drm_gem_object_get(obj);
    job->objects[job->nobjects] = obj;
    job->access[job->nobjects++] = access;
    return 0;
}

/* 计算无法静态证明 RV32 程序访问集合，默认同步全部映射；COPY 则按双端范围收集。 */
static int formal_accesses(struct gpgpu_job *job, bool compute, u64 src, u64 dst, u64 bytes)
{
    struct drm_gpuva *va;
    int ret;

    ret = formal_object(job, job->ctx->vm_resv, GPGPU_ACCEL_BO_WRITE);
    if (ret)
        return ret;
    drm_gpuvm_for_each_va(va, &job->image->vm) {
        u32 access = 0;
        u16 perms = container_of(va, struct gpgpu_mapping, va)->perms;

        if (compute)
            access = perms & GPGPU_ACCEL_PERM_WRITE ? GPGPU_ACCEL_BO_WRITE : GPGPU_ACCEL_BO_READ;
        else {
            if (src < va->va.addr + va->va.range && va->va.addr < src + bytes)
                access |= GPGPU_ACCEL_BO_READ;
            if (dst < va->va.addr + va->va.range && va->va.addr < dst + bytes)
                access |= GPGPU_ACCEL_BO_WRITE;
        }
        if (access) {
            ret = formal_object(job, va->gem.obj, access);
            if (ret)
                return ret;
        }
    }
    return 0;
}

/* 正式批次中包括末尾FENCE的每条descriptor都使用相同v2 context，
 * 防止数据指令处于新VM、终态却意外按旧ABI解释。 */
static int formal_publish(struct gpgpu_job *job, struct drm_file *file,
                          u32 in, u64 ip, u32 out, u64 op)
{
    unsigned i;

    gpgpu_job_desc(job, GPGPU_CMD_FENCE);
    for (i = 0; i < job->ndescs; i++) {
        job->descs[i].version = cpu_to_le16(GPGPU_V2_DESC_VERSION);
        job->descs[i].context_id = cpu_to_le32(job->ctx->context_id);
    }
    return gpgpu_job_publish(job, file, in, ip, out, op);
}

/* 接受映射事务，不直接修改设备活跃表。先复制用户batch，再在submit_lock内
 * 根据最新planned构建副本；输出syncobj/发布失败时同样丢弃副本，不改变旧计划。 */
int gpgpu_vm_bind_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_vm_bind *a = data;
    struct gpgpu_file *ctx = file->driver_priv;
    struct drm_gpgpu_bind_op *ops;
    struct gpgpu_job *job;
    int ret, idx;

    if (!ctx->gpu->gpuvm)
        return -EOPNOTSUPP;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || a->reserved2 || !a->ops_ptr || !a->op_count ||
        a->op_count > GPGPU_ACCEL_MAX_BIND_OPS)
        return -EINVAL;
    ops = memdup_array_user(u64_to_user_ptr(a->ops_ptr), a->op_count, sizeof(*ops));
    if (IS_ERR(ops))
        return PTR_ERR(ops);
    if (!drm_dev_enter(drm, &idx)) {
        kfree(ops);
        return -ENODEV;
    }
    mutex_lock(&ctx->gpu->submit_lock);
    job = formal_alloc(ctx);
    if (IS_ERR(job)) {
        ret = PTR_ERR(job);
        goto out;
    }
    job->bind = true;
    job->image = gpgpu_vm_batch(ctx, file, ops, a->op_count);
    if (IS_ERR(job->image)) {
        ret = PTR_ERR(job->image);
        job->image = NULL;
    } else {
        ret = formal_object(job, ctx->vm_resv, GPGPU_ACCEL_BO_WRITE);
        if (!ret)
            ret = formal_publish(job, file, a->in_syncobj, a->in_point,
                                 a->out_syncobj, a->out_point);
    }
    if (ret)
        formal_abort(job);
out:
    mutex_unlock(&ctx->gpu->submit_lock);
    drm_dev_exit(idx);
    kfree(ops);
    return ret;
}

/* 用户计算入口只接受GPUVA，不接受ring地址或页表根。当前planned快照被job固定，
 * 入口X/args R只是预检，执行中的任意load/store仍必须经过设备GPUVM权限检查。 */
int gpgpu_submit_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_submit *a = data;
    struct gpgpu_file *ctx = file->driver_priv;
    struct drm_gpgpu_bo_access *access = NULL;
    struct gpgpu_command_desc *desc;
    struct gpgpu_job *job;
    u64 grid = 1, block = 1;
    unsigned i;
    int ret, idx;

    if (!ctx->gpu->gpuvm)
        return -EOPNOTSUPP;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        (a->flags & ~(GPGPU_SUBMIT_MANAGED | GPGPU_SUBMIT_PREFETCH_4 |
                      GPGPU_SUBMIT_PREFETCH_16 | GPGPU_SUBMIT_PRIVATE |
                      GPGPU_SUBMIT_PREFETCH_ON_START)) ||
        ((a->flags & (GPGPU_SUBMIT_PREFETCH_4 | GPGPU_SUBMIT_PREFETCH_16)) ==
         (GPGPU_SUBMIT_PREFETCH_4 | GPGPU_SUBMIT_PREFETCH_16)) ||
        (!(a->flags & GPGPU_SUBMIT_MANAGED) && (a->flags || a->reserved2)) ||
        ((a->flags & GPGPU_SUBMIT_MANAGED) && !a->userptr_handle) ||
        a->reserved || a->kernel_gpuva & 3 ||
        (a->args_bytes != 0 && a->args_bytes != GPGPU_KERNEL_ARGS_BYTES) ||
        (!a->args_bytes && a->args_gpuva) || (a->args_gpuva & 7) ||
        a->max_cycles > GPGPU_COMPUTE_LIMIT_CYCLES ||
        a->access_count > GPGPU_ACCEL_MAX_ACCESS_BOS ||
        (!!a->access_count != !!a->accesses_ptr))
        return -EINVAL;
    /* 教学解释器在 QEMU 主线程运行，限制总线程和每 warp 指令预算以约束宿主开销。 */
    for (i = 0; i < 3; i++) {
        if (!a->grid[i] || !a->block[i])
            return -EINVAL;
        grid *= a->grid[i];
        block *= a->block[i];
    }
    if (block > GPGPU_COMPUTE_MAX_BLOCK_THREADS || grid > GPGPU_COMPUTE_MAX_BLOCKS ||
        grid * block > GPGPU_COMPUTE_MAX_THREADS ||
        grid * DIV_ROUND_UP_ULL(block, GPGPU_COMPUTE_LANES) *
        (a->max_cycles ?: GPGPU_COMPUTE_DEFAULT_CYCLES) > GPGPU_COMPUTE_WARP_BUDGET)
        return -E2BIG;
    if (a->access_count) {
        access = memdup_array_user(u64_to_user_ptr(a->accesses_ptr), a->access_count,
                                   sizeof(*access));
        if (IS_ERR(access))
            return PTR_ERR(access);
    }
    mutex_lock(&ctx->userptr_lock);
    if (!drm_dev_enter(drm, &idx)) {
        mutex_unlock(&ctx->userptr_lock);
        kfree(access);
        return -ENODEV;
    }
    mutex_lock(&ctx->gpu->submit_lock);
    job = formal_alloc(ctx);
    if (IS_ERR(job)) {
        ret = PTR_ERR(job);
        goto out;
    }
    if (a->flags & GPGPU_SUBMIT_MANAGED) {
        job->lease = gpgpu_userptr_prepare(ctx, file, a->userptr_handle, a->flags);
        if (IS_ERR(job->lease)) {
            ret = PTR_ERR(job->lease);
            job->lease = NULL;
            formal_abort(job);
            goto out;
        }
        job->image = gpgpu_vm_get(job->lease->image);
    } else {
        job->image = gpgpu_vm_get(ctx->planned);
    }
    ret = gpgpu_vm_range(job->image, a->kernel_gpuva, 4, GPGPU_ACCEL_PERM_EXEC);
    if (!ret && a->args_bytes)
        ret = gpgpu_vm_range(job->image, a->args_gpuva, a->args_bytes, GPGPU_ACCEL_PERM_READ);
    for (i = 0; !ret && i < a->access_count; i++) {
        if (!access[i].access || (access[i].access & ~(GPGPU_ACCEL_BO_READ | GPGPU_ACCEL_BO_WRITE)))
            ret = -EINVAL;
        else {
            ret = gpgpu_job_object(job, file, access[i].handle, access[i].access);
            if (ret >= 0)
                ret = 0;
        }
    }
    if (!ret)
        ret = formal_accesses(job, true, 0, 0, 0);
    if (!ret) {
        desc = gpgpu_job_desc(job, GPGPU_CMD_COMPUTE);
        put_unaligned_le64(a->kernel_gpuva, desc->payload + GPGPU_COMPUTE_KERNEL_ADDR);
        put_unaligned_le64(a->args_gpuva, desc->payload + GPGPU_COMPUTE_KERNEL_ARGS);
        for (i = 0; i < 3; i++) {
            put_unaligned_le16(a->grid[i], desc->payload + GPGPU_COMPUTE_GRID_X + i * 2);
            put_unaligned_le16(a->block[i], desc->payload + GPGPU_COMPUTE_BLOCK_X + i * 2);
        }
        put_unaligned_le32(a->args_bytes, desc->payload + GPGPU_COMPUTE_ARGS_SIZE);
        put_unaligned_le32(a->max_cycles ?: GPGPU_COMPUTE_DEFAULT_CYCLES,
                           desc->payload + GPGPU_COMPUTE_MAX_CYCLES);
        ret = formal_publish(job, file, a->in_syncobj, a->in_point, a->out_syncobj, a->out_point);
    }
    if (ret)
        formal_abort(job);
out:
    mutex_unlock(&ctx->gpu->submit_lock);
    drm_dev_exit(idx);
    mutex_unlock(&ctx->userptr_lock);
    kfree(access);
    return ret;
}

/* v2 COPY支持SYSTEM/VRAM组合，由设备逐页翻译双端GPUVA；不回退CPU memcpy。
 * CPU预检完整R/W覆盖及backing别名重叠，成功后交同一scheduler/完成路径。 */
int gpgpu_copy_ioctl(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_copy *a = data;
    struct gpgpu_file *ctx = file->driver_priv;
    struct gpgpu_command_desc *desc;
    struct gpgpu_job *job;
    int ret, idx;

    if (!ctx->gpu->gpuvm)
        return -EOPNOTSUPP;
    if (a->size != sizeof(*a) || a->version != GPGPU_ACCEL_UAPI_VERSION ||
        a->flags || a->reserved || !a->bytes || a->bytes > GPGPU_BO_MAX_BYTES)
        return -EINVAL;
    if (!drm_dev_enter(drm, &idx))
        return -ENODEV;
    mutex_lock(&ctx->gpu->submit_lock);
    job = formal_alloc(ctx);
    if (IS_ERR(job)) {
        ret = PTR_ERR(job);
        goto out;
    }
    job->image = gpgpu_vm_get(ctx->planned);
    ret = gpgpu_vm_range(job->image, a->src_gpuva, a->bytes, GPGPU_ACCEL_PERM_READ);
    if (!ret)
        ret = gpgpu_vm_range(job->image, a->dst_gpuva, a->bytes, GPGPU_ACCEL_PERM_WRITE);
    if (!ret && gpgpu_vm_copy_overlap(job->image, a->src_gpuva, a->dst_gpuva, a->bytes))
        ret = -EINVAL;
    if (!ret)
        ret = formal_accesses(job, false, a->src_gpuva, a->dst_gpuva, a->bytes);
    if (!ret) {
        desc = gpgpu_job_desc(job, GPGPU_V2_CMD_COPY);
        put_unaligned_le64(a->src_gpuva, desc->payload + GPGPU_V2_COPY_SRC_OFF);
        put_unaligned_le64(a->dst_gpuva, desc->payload + GPGPU_V2_COPY_DST_OFF);
        put_unaligned_le32(a->bytes, desc->payload + GPGPU_V2_COPY_LENGTH_OFF);
        ret = formal_publish(job, file, a->in_syncobj, a->in_point, a->out_syncobj, a->out_point);
    }
    if (ret)
        formal_abort(job);
out:
    mutex_unlock(&ctx->gpu->submit_lock);
    drm_dev_exit(idx);
    return ret;
}

/* 查询的是逻辑context健康状态，不读取已丢失BAR。CONTENT_LOST优先于FAULT/LOST，
 * 因为full reset后即使能重建映射，也不能承诺旧VRAM内容仍正确。 */
int gpgpu_context_status(struct drm_device *drm, void *data, struct drm_file *file)
{
    struct drm_gpgpu_context_status *args = data;
    struct gpgpu_accel *gpu = to_gpgpu(drm);
    struct gpgpu_file *ctx = file->driver_priv;
    unsigned long flags;

    if (args->size != sizeof(*args) || args->version != GPGPU_ACCEL_UAPI_VERSION ||
        args->flags || args->reserved || args->state || args->fault_reason ||
        args->reset_epoch || args->fault_gpuva)
        return -EINVAL;
    /* 和IRQ记录fault/推进epoch取同一把锁，避免读到两代拼接的地址与状态。 */
    spin_lock_irqsave(&gpu->ring_lock, flags);
    args->state = READ_ONCE(gpu->stopping) ? GPGPU_ACCEL_CONTEXT_LOST :
                                             GPGPU_ACCEL_CONTEXT_READY;
    args->reset_epoch = READ_ONCE(gpu->reset_epoch);
    if (ctx->context_id) {
        args->fault_reason = READ_ONCE(ctx->fault_reason);
        args->fault_gpuva = READ_ONCE(ctx->fault_gpuva);
        if (args->fault_reason)
            args->state = GPGPU_ACCEL_CONTEXT_FAULT;
        else if (ctx->vm_epoch != args->reset_epoch)
            args->state = GPGPU_ACCEL_CONTEXT_LOST;
        if (ctx->content_epoch != gpu->content_epoch)
            args->state = GPGPU_ACCEL_CONTEXT_CONTENT_LOST;
    }
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    return 0;
}

/* userptr调用方只持submit_lock，所有分配/发布均在lease锁外。
 * 只校验普通BO端，另一端由注册范围和direction校验，不能让用户自报访问集。
 * 在调度前取image引用，在publish后从ctx取得done引用，避免job已free的竞争。
 * 接收submit_lock；主动路径最终取得lease交还caller，DEMAND释放发布SRCU。
 * 等待按主动2秒/DEMAND6秒选择；超时先停止DMA，信号不能提前归还仍可达的pin。
 */
int gpgpu_userptr_copy_job(struct gpgpu_file *ctx, struct drm_file *file,
                           struct gpgpu_vm_image *image, u64 src, u64 dst, u64 bytes,
                           unsigned timeout_ms, int enter_idx,
                           struct gpgpu_userptr *active_up, unsigned long notifier_seq)
{
    struct gpgpu_job *job = formal_alloc(ctx);
    struct gpgpu_start_gate *gate = NULL;
    struct gpgpu_command_desc *desc;
    struct dma_fence *done;
    int ret;

    if (IS_ERR(job)) {
        ret = PTR_ERR(job);
        goto early;
    }
    if (active_up) {
        gate = kzalloc(sizeof(*gate), GFP_KERNEL);
        if (!gate) {
            ret = -ENOMEM;
            goto abort;
        }
        kref_init(&gate->ref);   /* caller引用 */
        kref_get(&gate->ref);   /* job引用，publish失败也由formal_abort归还 */
        init_completion(&gate->ready);
        job->start_gate = gate;
    }
    job->short_lease = true;
    job->image = gpgpu_vm_get(image);
    ret = gpgpu_vm_range(image, src, bytes, GPGPU_ACCEL_PERM_READ);
    if (ret)
        ret = gpgpu_vm_range(image, dst, bytes, GPGPU_ACCEL_PERM_WRITE);
    if (!ret)
        ret = formal_accesses(job, false, src, dst, bytes);
    if (!ret) {
        desc = gpgpu_job_desc(job, GPGPU_V2_CMD_COPY);
        put_unaligned_le64(src, desc->payload + GPGPU_V2_COPY_SRC_OFF);
        put_unaligned_le64(dst, desc->payload + GPGPU_V2_COPY_DST_OFF);
        put_unaligned_le32(bytes, desc->payload + GPGPU_V2_COPY_LENGTH_OFF);
        ret = formal_publish(job, file, 0, 0, 0, 0);
    }
    if (ret)
        goto abort;
    done = dma_fence_get(ctx->last_vm_fence);
    mutex_unlock(&ctx->gpu->submit_lock);
    if (active_up) {
        /* 所有GFP_KERNEL/resv扩容已经完成。现在才取得notifier共用锁，
         * 复查HMM快照并放行硬件，避免lease -> reclaim -> notifier -> lease。
         * caller负责在返回后撤根/unmap/unpin，最后放这把锁。 */
        unsigned long flags;

        mutex_lock(&active_up->lease_lock);
        gate->error = READ_ONCE(active_up->dying) ||
            mmu_interval_read_retry(&active_up->notifier, notifier_seq) ? -EAGAIN : 0;
        if (gate->error) {
            spin_lock_irqsave(&ctx->gpu->ring_lock, flags);
            image->userptr_revoked = true;
            spin_unlock_irqrestore(&ctx->gpu->ring_lock, flags);
        }
        complete_all(&gate->ready);
        kref_put(&gate->ref, start_gate_free);
    }
    if (enter_idx >= 0)
        drm_dev_exit(enter_idx);
    ret = dma_fence_wait_timeout(done, false, msecs_to_jiffies(timeout_ms));
    if (!ret) {
        /* 主动路径已持外层SRCU。remove封入口后，嵌套enter会失败；若再
         * 等dma_stopped，会与remove等待外层SRCU形成真实死锁。沿用原保护
         * 完成停止；DEMAND没有外层保护，必须另取enter或等待停止事实。 */
        if (active_up)
            fault_abort_entered(ctx->gpu, image, -ETIMEDOUT);
        else
            gpgpu_fault_abort(ctx->gpu, image, -ETIMEDOUT);
        ret = -ETIMEDOUT;
    } else {
        ret = dma_fence_get_status(done);
    }
    dma_fence_put(done);
    return ret < 0 ? ret : 0;
abort:
    formal_abort(job);
    if (gate)
        kref_put(&gate->ref, start_gate_free);
early:
    mutex_unlock(&ctx->gpu->submit_lock);
    if (enter_idx >= 0)
        drm_dev_exit(enter_idx);
    /* 主动caller的统一清理标签需要持lease锁，即使从未发布也遵守契约。 */
    if (active_up)
        mutex_lock(&active_up->lease_lock);
    return ret;
}
