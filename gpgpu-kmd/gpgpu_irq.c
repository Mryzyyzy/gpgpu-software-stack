// SPDX-License-Identifier: GPL-2.0-only
/* MSI-X 顶半部只确认中断；可能睡眠的 ring 收尾工作留给线程化下半部。 */
#include <linux/interrupt.h>
#include <linux/module.h>

#include "gpgpu_drv.h"

static irqreturn_t gpgpu_irq_top(int irq, void *data)
{
	/* 顶半部只读取、ACK 和记录原因，避免在硬中断上下文做复杂工作。 */
	struct gpgpu_device *gdev = data;
	u32 status;

	/* 设备已开始拆除时不再触碰 BAR，避免 remove 与 IRQ 竞争。 */
	if (READ_ONCE(gdev->state) != GPGPU_STATE_ONLINE)
		return IRQ_NONE;

	status = gpgpu_readl(gdev, GPGPU_REG_IRQ_STATUS) & GPGPU_IRQ_ALL;
	if (!status)
		return IRQ_NONE;

	/* 本设备采用写 1 清除；先 ACK，避免电平型 pending 中断反复进入。 */
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ACK, status);
	atomic64_inc(&gdev->interrupts);
	/* 多条 MSI-X 可在下半部运行前抵达；atomic_or 把原因合并而非覆盖。 */
	atomic_or(status, &gdev->pending_irq_bits);
	return IRQ_WAKE_THREAD;
}

static irqreturn_t gpgpu_irq_thread(int irq, void *data)
{
	/* 线程化下半部可以访问锁、完成队列和 reset workqueue。 */
	struct gpgpu_device *gdev = data;
	/* xchg 原子地“取走并清零”本轮原因，新的 IRQ 会为下一轮重新置位。 */
	u32 reasons = atomic_xchg(&gdev->pending_irq_bits, 0);

	/* 每类完成都读取 completed_seqno 并唤醒等待者，路径保持统一。 */
	/* 先刷新完成边界，再将已完成 job 迁入 file 私有 completed FIFO。 */
	gpgpu_queue_handle_irq(gdev);
	gpgpu_job_complete(gdev);

	if (reasons & GPGPU_IRQ_ERROR) {
		s32 status = (gpgpu_readl(gdev, GPGPU_REG_QUEUE_ERROR) &
			      GPGPU_QUEUE_ERR_TIMEOUT) ? -ETIMEDOUT : -EIO;

		dev_err(&gdev->pdev->dev,
			"设备报告错误：queue_status=%#x queue_error=%#x\n",
			gpgpu_readl(gdev, GPGPU_REG_QUEUE_STATUS),
			gpgpu_readl(gdev, GPGPU_REG_QUEUE_ERROR));
		atomic64_inc(&gdev->error_count);
		atomic_set(&gdev->last_error, status);
		/* reset 涉及 MMIO 和 mutex，必须放到可睡眠的 workqueue 中。 */
		gpgpu_schedule_reset(gdev, status);
	}

	return IRQ_HANDLED;
}

int gpgpu_irq_init(struct gpgpu_device *gdev)
{
	/* 申请三条 MSI-X：kernel 完成、DMA 完成和 error。 */
	static const char * const irq_names[GPGPU_MSIX_VECTORS] = {
		"gpgpu-kernel", "gpgpu-dma", "gpgpu-error",
	};
	int i, ret;

	/* min=max=3 表示本驱动不接受降级成更少 vector，也不回退 INTx/MSI。 */
	ret = pci_alloc_irq_vectors(gdev->pdev, GPGPU_MSIX_VECTORS,
				    GPGPU_MSIX_VECTORS, PCI_IRQ_MSIX);
	if (ret < 0)
		return ret;
	if (ret != GPGPU_MSIX_VECTORS) {
		pci_free_irq_vectors(gdev->pdev);
		return -ENOSPC;
	}

	for (i = 0; i < GPGPU_MSIX_VECTORS; i++) {
		/* IRQF_ONESHOT 使内核在对应线程化处理结束前屏蔽该线，避免重入。 */
		ret = request_threaded_irq(pci_irq_vector(gdev->pdev, i),
					   gpgpu_irq_top, gpgpu_irq_thread,
					   IRQF_ONESHOT, irq_names[i], gdev);
		if (ret)
			goto err_free_irqs;
	}

	gdev->irq_vectors = GPGPU_MSIX_VECTORS;
	return 0;

err_free_irqs:
	while (--i >= 0)
		free_irq(pci_irq_vector(gdev->pdev, i), gdev);
	pci_free_irq_vectors(gdev->pdev);
	return ret;
}

void gpgpu_irq_fini(struct gpgpu_device *gdev)
{
	/* 按 init 的逆序释放每条向量，避免 remove 后仍有回调进入。 */
	int i;

	for (i = 0; i < gdev->irq_vectors; i++)
		free_irq(pci_irq_vector(gdev->pdev, i), gdev);
	if (gdev->irq_vectors)
		pci_free_irq_vectors(gdev->pdev);
	gdev->irq_vectors = 0;
}
