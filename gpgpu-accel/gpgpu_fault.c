// SPDX-License-Identifier: GPL-2.0-only
/* 4A-4故障传输层：FQ独立于command ring，修复命令走独立mailbox。
 * 不把补页控制排在已暂停COPY后面，否则唯一消费者永远到不了恢复命令。
 * ring_lock保护consumer/lease指针，fault_slot串行化租期；work是唯一消费者。
 * 一个串行engine每次只暂停一个执行点，固定64项FQ + 一个work足够；
 * 没有为每次IRQ分配内存，也没有第二套fence完成逻辑。 */
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/delay.h>
#include <linux/unaligned.h>
#include <drm/drm_drv.h>
#include "gpgpu_fault.h"
#include "gpgpu_trace.h"

bool gpgpu_fault_poll_only;
module_param_named(fault_poll_only, gpgpu_fault_poll_only, bool, 0600);
MODULE_PARM_DESC(fault_poll_only, "仅屏蔽缺页IRQ位，真实FQ仍由2ms轮询发现，用于恢复验收");

/* caller持ring_lock，且engine reset已确认旧DMA停止。不能只重置软件consumer：
 * QEMU reset同时清除了FQ配置，必须完整重装，否则正常BO任务也无法begin。 */
void gpgpu_fault_reset(struct gpgpu_accel *gpu)
{
    if (!gpu->replay || !gpu->fault_ring)
        return;
    gpu->fault_consumer = 0;
    writel(0, gpu->bar0 + GPGPU_V3_REG_FQ_CTRL);
    writel(lower_32_bits(gpu->fault_dma), gpu->bar0 + GPGPU_V3_REG_FQ_BASE_LO);
    writel(upper_32_bits(gpu->fault_dma), gpu->bar0 + GPGPU_V3_REG_FQ_BASE_HI);
    writel(GPGPU_V3_FAULT_MAX_ENTRIES, gpu->bar0 + GPGPU_V3_REG_FQ_SIZE);
    dma_wmb();
    writel(GPGPU_V3_FQ_ENABLE, gpu->bar0 + GPGPU_V3_REG_FQ_CTRL);
}

/* root诊断窗口只停后台work，不持lease/ring/SRCU。普通阶段上限500ms，
 * stage5故意等待1500ms触发设备修复超时；解绑每5ms观察一次unplug标记，
 * 不因测试窗口把remove变成等待自身SRCU的死锁。一次命中后stage取负，
 * 用户写fault_gate 0放行；超时也会自动放行，不能留下永久挂起的设备。
 */
void gpgpu_fault_gate(struct gpgpu_accel *gpu, unsigned stage)
{
    /* gate6若无人放行，必须耗尽既有准备预算，使下一页检查失败；不能像
     * 旧500ms门闩那样自动放行后悄悄发布COMPUTE，破坏未发布竞争窗口。
     * 这里只改变新诊断门闩，不延长prepare/repair/硬件/scheduler期限。 */
    unsigned elapsed = 0,
             limit = stage == 6 ? GPGPU_PREFETCH_START_TIMEOUT_MS :
                     stage == 5 ? 1500 : 500;

    if (atomic_cmpxchg(&gpu->fault_gate, stage, -(int)stage) != stage)
        return;
    atomic_set(&gpu->fault_gate_reached, stage);
    while (atomic_read(&gpu->fault_gate) == -(int)stage && elapsed < limit &&
           !READ_ONCE(gpu->stopping) && !drm_dev_is_unplugged(&gpu->drm)) {
        msleep(5);
        elapsed += 5;
    }
    atomic_cmpxchg(&gpu->fault_gate, -(int)stage, 0);
}

/* 消费一次性注入码：仅当当前值等于 code 时清零并返回 true。 */
bool gpgpu_fault_take_injection(struct gpgpu_accel *gpu, int code)
{
    return atomic_cmpxchg(&gpu->fault_inject, code, 0) == code;
}

/* FQ 唯一消费者：先恢复挂起租期，再在 ring_lock 下取记录并前移 consumer；
 * HMM 修复在锁外执行，非 ESTALE 失败走 fatal 路径。运行在可睡眠的 workqueue 上下文。 */
static void fault_work(struct work_struct *work)
{
    struct gpgpu_accel *gpu = container_of(work, struct gpgpu_accel, fault_work);
    unsigned budget = GPGPU_V3_FAULT_MAX_ENTRIES;
    unsigned long flags;

    gpgpu_count(gpu, GS_UP_WORKERS, 1);
    while (budget--) {
        struct gpgpu_fault_lease *lease;
        u8 record[GPGPU_V3_FAULT_BYTES];
        u32 producer;
        bool valid, fatal;
        int ret, idx;

        /* maintenance与FQ共用唯一work，不能另排一个等待自身的单线程修复队列。
         * lease指针由detach+cancel_work_sync保活，这里不跨HMM持ring/SRCU。
         */
        spin_lock_irqsave(&gpu->ring_lock, flags);
        lease = gpu->fault_lease;
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        if (lease) {
            ret = gpgpu_fault_resume(lease);
            if (ret && ret != -ESTALE && ret != -EAGAIN) {
                gpgpu_count(gpu, GS_FAULT_FATAL, 1);
                gpgpu_fault_abort(gpu, lease->image, ret);
            }
        }

        if (!drm_dev_enter(&gpu->drm, &idx))
            break;

        spin_lock_irqsave(&gpu->ring_lock, flags);
        producer = readl(gpu->bar0 + GPGPU_V3_REG_FQ_PRODUCER);
        if (gpu->stopping || producer == gpu->fault_consumer) {
            spin_unlock_irqrestore(&gpu->ring_lock, flags);
            drm_dev_exit(idx);
            break;
        }
        if ((u32)(producer - gpu->fault_consumer) > GPGPU_V3_FAULT_MAX_ENTRIES ||
            readl(gpu->bar0 + GPGPU_V3_REG_FQ_STATUS)) {
            struct dma_fence *expected = gpgpu_fault_capture(gpu);

            spin_unlock_irqrestore(&gpu->ring_lock, flags);
            gpgpu_count(gpu, GS_FAULT_FATAL, 1);
            gpgpu_fault_cancel(gpu, expected, -EIO);
            drm_dev_exit(idx);
            break;
        }
        dma_rmb();
        memcpy(record,
               gpu->fault_ring +
               (gpu->fault_consumer & (GPGPU_V3_FAULT_MAX_ENTRIES - 1)) *
               GPGPU_V3_FAULT_BYTES,
               sizeof(record));
        lease = gpu->fault_lease;
        valid = lease && gpgpu_fault_matches(gpu, lease, record);
        fatal = !valid && gpgpu_fault_live(gpu, record);
        gpu->fault_consumer++;
        writel(gpu->fault_consumer, gpu->bar0 + GPGPU_V3_REG_FQ_CONSUMER);
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        drm_dev_exit(idx);
        gpgpu_count(gpu, GS_FAULT_RECEIVED, 1);

        if (!valid) {
            if (fatal) {
                gpgpu_count(gpu, GS_FAULT_FATAL, 1);
                gpgpu_fault_abort_record(gpu, record, -EFAULT);
            } else {
                gpgpu_count(gpu, GS_FAULT_STALE, 1);
            }
            continue;
        }
        gpgpu_userptr_trace(lease, record, GPGPU_TRACE_MEM_FAULT,
                            get_unaligned_le64(record + GPGPU_V3_F_GPUVA), 0);
        gpgpu_fault_gate(gpu, 1);
        gpgpu_fault_gate(gpu, 5);
        /* 这两个注入调用真实校验函数：重复投递旧记录/非阻塞callback契约。
         * 不改设备producer、不绕过权限、不替代实际MM操作与数据断言。
         */
        if (gpgpu_fault_take_injection(gpu, 1)) {
            u8 stale[GPGPU_V3_FAULT_BYTES];

            memcpy(stale, record, sizeof(stale));
            stale[GPGPU_V3_F_TOKEN] ^= 0x80;
            if (gpgpu_userptr_repair(lease, stale) == -ESTALE)
                gpgpu_count(gpu, GS_FAULT_STALE, 1);
            else
                gpgpu_fault_abort(gpu, lease->image, -EIO);
        }
        if (gpgpu_fault_take_injection(gpu, 3) &&
            !gpgpu_userptr_probe_nonblock(lease))
            gpgpu_fault_abort(gpu, lease->image, -EIO);
        ret = gpgpu_userptr_repair(lease, record);
        if (ret == -ESTALE) {
            gpgpu_count(gpu, GS_FAULT_STALE, 1);
        } else if (ret) {
            gpgpu_count(gpu, GS_FAULT_FATAL, 1);
            gpgpu_fault_abort(gpu, lease->image, ret);
        } else {
            gpgpu_count(gpu, GS_FAULT_REPAIRED, 1);
        }
    }
    gpgpu_count(gpu, GS_UP_WORKERS, -1);
}

/* 调度 FQ 消费者；重复触发由 workqueue 合并，停机后不再排队。 */
void gpgpu_fault_kick(struct gpgpu_accel *gpu)
{
    if (gpu->replay && !READ_ONCE(gpu->stopping))
        schedule_work(&gpu->fault_work);
}

/* 初始化租期锁、门闩与 work；replay 设备额外分配 FQ 的 coherent 内存。
 * 失败返回 -ENOMEM，调用方不会继续注册 IRQ。 */
int gpgpu_fault_init(struct gpgpu_accel *gpu)
{
    mutex_init(&gpu->fault_lifetime_lock);
    sema_init(&gpu->fault_slot, 1);
    init_completion(&gpu->dma_stopped);
    atomic_set(&gpu->fault_gate, 0);
    atomic_set(&gpu->fault_gate_reached, 0);
    atomic_set(&gpu->fault_inject, 0);
    INIT_WORK(&gpu->fault_work, fault_work);
    if (!gpu->replay)
        return 0;
    gpu->fault_ring = dma_alloc_coherent(&gpu->pdev->dev, GPGPU_FAULT_RING_BYTES,
                                         &gpu->fault_dma, GFP_KERNEL);
    return gpu->fault_ring ? 0 : -ENOMEM;
}

/* 停止 FQ 消费者并排空在途租期，然后释放 coherent 环。
 * 调用方保证 IRQ/轮询不再提交新 work；异步租期交出 DMA 映射后才返回。 */
void gpgpu_fault_fini(struct gpgpu_accel *gpu)
{
    /* stopping已经置位，IRQ/poll不会再提交；先排空使用FQ的worker再free。 */
    cancel_work_sync(&gpu->fault_work);
    /* 停止ACK已发布，租期清理不再访问BAR；等待它归还映射后再释放绑定资源。 */
    mutex_lock(&gpu->fault_lifetime_lock);
    /* 异步job可能无限等待外部依赖，remove只收回其DMA租期，不等job最终释放。
     * 未run的根没有PFN；已run的访问在调用本函数前已有DMA_STOP ACK。
     * 同步ioctl有自己的有界等待，仍需join栈上lease，才能安全释放绑定资源。 */
    if (!gpgpu_userptr_stop_async(gpu)) {
        mutex_unlock(&gpu->fault_lifetime_lock);
        down(&gpu->fault_slot);
        up(&gpu->fault_slot);
    } else {
        mutex_unlock(&gpu->fault_lifetime_lock);
    }
    if (gpu->fault_ring)
        dma_free_coherent(&gpu->pdev->dev, GPGPU_FAULT_RING_BYTES,
                          gpu->fault_ring, gpu->fault_dma);
    gpu->fault_ring = NULL;
}

/* fault_slot仍由租期持有，摘指针到排空work之间不能插入下一租期。
 * IRQ稍后再排一个work也只会看到NULL，不会取得已释放的lease。 */
void gpgpu_fault_detach(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    unsigned long flags;

    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (gpu->fault_lease == lease)
        gpu->fault_lease = NULL;
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    cancel_work_sync(&gpu->fault_work);
}
