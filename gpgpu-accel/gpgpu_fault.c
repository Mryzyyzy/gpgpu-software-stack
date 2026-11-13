// SPDX-License-Identifier: GPL-2.0-only
/* 4A-4故障传输层：FQ独立于command ring，修复命令走独立mailbox。
 * 不把补页控制排在已暂停COPY后面，否则唯一消费者永远到不了恢复命令。
 * 一个串行engine每次只暂停一个执行点，固定64项FQ + 一个work足够；这里
 * 没有为每次IRQ分配内存，也没有第二套fence完成逻辑。
 */
#include <linux/dma-mapping.h>
#include <linux/module.h>
#include <linux/unaligned.h>
#include <drm/drm_drv.h>
#include "gpgpu_fault.h"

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

static void fault_work(struct work_struct *work)
{
    struct gpgpu_accel *gpu = container_of(work, struct gpgpu_accel, fault_work);
    unsigned budget = GPGPU_V3_FAULT_MAX_ENTRIES;
    unsigned long flags;
    int idx;

    if (!drm_dev_enter(&gpu->drm, &idx))
        return;
    while (budget--) {
        struct gpgpu_fault_lease *lease;
        u8 record[GPGPU_V3_FAULT_BYTES];
        u32 producer;
        bool valid, fatal;
        int ret;

        spin_lock_irqsave(&gpu->ring_lock, flags);
        producer = readl(gpu->bar0 + GPGPU_V3_REG_FQ_PRODUCER);
        if (gpu->stopping || producer == gpu->fault_consumer) {
            spin_unlock_irqrestore(&gpu->ring_lock, flags);
            break;
        }
        /* unsigned差值同时覆盖计数回绕；不信任超出实际ring容量的producer。 */
        if ((u32)(producer - gpu->fault_consumer) > GPGPU_V3_FAULT_MAX_ENTRIES ||
            readl(gpu->bar0 + GPGPU_V3_REG_FQ_STATUS)) {
            struct dma_fence *expected = gpgpu_fault_capture(gpu);

            spin_unlock_irqrestore(&gpu->ring_lock, flags);
            gpgpu_count(gpu, GS_FAULT_FATAL, 1);
            gpgpu_fault_cancel(gpu, expected, -EIO);
            break;
        }
        dma_rmb(); /* 先观察producer，之后才能信任设备先写入的64字节。 */
        memcpy(record, gpu->fault_ring +
            (gpu->fault_consumer & (GPGPU_V3_FAULT_MAX_ENTRIES - 1)) *
            GPGPU_V3_FAULT_BYTES, sizeof(record));
        lease = gpu->fault_lease;
        valid = lease && gpgpu_fault_matches(gpu, lease, record);
        fatal = !valid && gpgpu_fault_live(gpu, record);
        gpu->fault_consumer++;
        writel(gpu->fault_consumer, gpu->bar0 + GPGPU_V3_REG_FQ_CONSUMER);
        spin_unlock_irqrestore(&gpu->ring_lock, flags);
        gpgpu_count(gpu, GS_FAULT_RECEIVED, 1);
        if (!valid) {
            /* 普通BO故障没有userptr授权，立即错误结束；过期身份则只消费。
             * 不能用任意GPUVA给普通BO访问自动HMM，绕开file范围注册权限。 */
            if (fatal) {
                gpgpu_count(gpu, GS_FAULT_FATAL, 1);
                /* 这里要重新核对record身份，不能错误中止已切换的新任务。 */
                gpgpu_fault_abort_record(gpu, record, -EFAULT);
                continue;
            }
            gpgpu_count(gpu, GS_FAULT_STALE, 1);
            continue;
        }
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
    drm_dev_exit(idx);
}

void gpgpu_fault_kick(struct gpgpu_accel *gpu)
{
    if (gpu->replay && !READ_ONCE(gpu->stopping))
        schedule_work(&gpu->fault_work);
}

int gpgpu_fault_init(struct gpgpu_accel *gpu)
{
    mutex_init(&gpu->fault_mutex);
    INIT_WORK(&gpu->fault_work, fault_work);
    if (!gpu->replay)
        return 0;
    gpu->fault_ring = dma_alloc_coherent(&gpu->pdev->dev, GPGPU_FAULT_RING_BYTES,
                                         &gpu->fault_dma, GFP_KERNEL);
    return gpu->fault_ring ? 0 : -ENOMEM;
}

void gpgpu_fault_fini(struct gpgpu_accel *gpu)
{
    /* stopping已经置位，IRQ/poll不会再提交；先排空使用FQ的worker再free。 */
    cancel_work_sync(&gpu->fault_work);
    if (gpu->fault_ring)
        dma_free_coherent(&gpu->pdev->dev, GPGPU_FAULT_RING_BYTES,
                            gpu->fault_ring, gpu->fault_dma);
    gpu->fault_ring = NULL;
}

void gpgpu_fault_detach(struct gpgpu_fault_lease *lease)
{
    struct gpgpu_accel *gpu = lease->ctx->gpu;
    unsigned long flags;

    /* fault_mutex仍由ioctl持有，摘指针到排空work之间不能插入下一租期。
     * IRQ稍后再排一个work也只会看到NULL，不会取得已释放的lease。 */
    spin_lock_irqsave(&gpu->ring_lock, flags);
    if (gpu->fault_lease == lease)
        gpu->fault_lease = NULL;
    spin_unlock_irqrestore(&gpu->ring_lock, flags);
    cancel_work_sync(&gpu->fault_work);
}
