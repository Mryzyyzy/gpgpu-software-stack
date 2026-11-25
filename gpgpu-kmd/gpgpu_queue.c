// SPDX-License-Identifier: GPL-2.0-only
/*
 * 一致性命令 ring。
 *
 * 内核以 dma_alloc_coherent() 分配这块内存，CPU 与模拟设备看到的是同一份
 * descriptor；提交前 dma_wmb()，再写 BAR4 doorbell，这是本驱动最重要的
 * 可见性顺序约束。
 */
#include <linux/delay.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/ktime.h>
#include <linux/module.h>
#include <linux/string.h>
#include <linux/unaligned.h>

#include "gpgpu_drv.h"
#include "gpgpu_trace.h"

/*
 * gpgpu_read_completed_seqno - 稳定读取 64 位完成序号。
 * 设备把它拆成 HI/LO 两个 32 位寄存器，驱动按 高-低-高 读取；两次高半相同
 * 才说明低半属于同一个快照，否则重试。readl() 每次都是一次真实 MMIO 读。
 */
static u64 gpgpu_read_completed_seqno(struct gpgpu_device *gdev)
{
	u32 hi_before, lo, hi_after;

	/* 读高-低-高：只有两次高半一致时，低半才属于同一个 64 位快照。 */
	do {
		hi_before = gpgpu_readl(gdev, GPGPU_REG_QUEUE_COMPLETED_HI);
		lo = gpgpu_readl(gdev, GPGPU_REG_QUEUE_COMPLETED_LO);
		hi_after = gpgpu_readl(gdev, GPGPU_REG_QUEUE_COMPLETED_HI);
	} while (hi_before != hi_after);

	return ((u64)hi_after << 32) | lo;
}

/* gpgpu_queue_refresh_locked - 读设备 HEAD/完成序号，更新软件影子；调用者持 ring.lock。 */
static void gpgpu_queue_refresh_locked(struct gpgpu_device *gdev)
{
	struct gpgpu_ring *ring = &gdev->ring;
	u64 completed;

	ring->head_shadow = gpgpu_readl(gdev, GPGPU_REG_QUEUE_HEAD);
	completed = gpgpu_read_completed_seqno(gdev);
	if (completed > ring->completed_seqno)
		ring->completed_seqno = completed;
}

/*
 * gpgpu_queue_program_locked - 把 coherent ring 的 DMA 地址和参数写给设备。
 * 顺序遵循设备 ABI：先 RESET 清旧状态，再写 context/base/size/timeout，
 * 最后 ENABLE。writel() 是 32 位 MMIO 写；读 QUEUE_STATUS 确认设备接受配置。
 * 成功后软件影子 head/tail/seqno 全部归零，seqno 从 1 重新开始。
 */
static int gpgpu_queue_program_locked(struct gpgpu_device *gdev)
{
	struct gpgpu_ring *ring = &gdev->ring;
	u32 status;

	/* 下面的写入顺序就是设备 ABI 的“建队列事务”：先停旧状态，再给完整配置，最后 ENABLE。 */
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_RESET);
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_CONTEXT, 0);
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_BASE_LO, lower_32_bits(ring->dma));
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_BASE_HI, upper_32_bits(ring->dma));
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_SIZE, ring->entries);
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_TIMEOUT, GPGPU_QUEUE_TIMEOUT_MS);
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_ERROR, ~0U);
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ACK, GPGPU_IRQ_ALL);
	gpgpu_writel(gdev, GPGPU_REG_GLOBAL_CTRL, GPGPU_GLOBAL_CTRL_ENABLE);
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, GPGPU_IRQ_ALL);
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_ENABLE);

	status = gpgpu_readl(gdev, GPGPU_REG_QUEUE_STATUS);
	if (status & GPGPU_QUEUE_STATUS_ERROR) {
		dev_err(&gdev->pdev->dev, "命令 ring 配置失败：status=%#x error=%#x\n",
			status, gpgpu_readl(gdev, GPGPU_REG_QUEUE_ERROR));
		return -EIO;
	}

	ring->head_shadow = 0;
	ring->tail_shadow = 0;
	ring->next_seqno = 1;
	ring->completed_seqno = 0;
	return 0;
}

/*
 * gpgpu_queue_init - 分配并配置 descriptor ring。
 * dma_alloc_coherent() 同时返回 CPU 指针 ring->cpu 和设备 DMA 地址 ring->dma，
 * 适合 CPU 写、设备异步读的长期共享内存；CPU 一致性由 DMA API 保证。
 * mutex/completion/waitqueue 分别保护 ring、IRQ 短等待和 ring 空间等待。
 */
int gpgpu_queue_init(struct gpgpu_device *gdev)
{
	struct gpgpu_ring *ring = &gdev->ring;
	size_t bytes = sizeof(*ring->cpu) * GPGPU_QUEUE_ENTRIES;
	int ret;

	gpgpu_hw_build_asserts();
	mutex_init(&ring->lock);
	init_completion(&ring->irq_completion);
	init_waitqueue_head(&ring->space_wq);
	ring->entries = GPGPU_QUEUE_ENTRIES;
	ring->mask = GPGPU_QUEUE_ENTRIES - 1;

	ring->cpu = dma_alloc_coherent(&gdev->pdev->dev, bytes, &ring->dma,
					DMA_BIDIRECTIONAL);
	/* coherent 同时给出 CPU 指针和设备 DMA 地址，适合双方反复读写的 descriptor ring。 */
	if (!ring->cpu)
		return -ENOMEM;
	memset(ring->cpu, 0, bytes);

	mutex_lock(&ring->lock);
	ret = gpgpu_queue_program_locked(gdev);
	mutex_unlock(&ring->lock);
	if (ret)
		goto err_free_ring;

	return 0;

err_free_ring:
	dma_free_coherent(&gdev->pdev->dev, bytes, ring->cpu, ring->dma);
	ring->cpu = NULL;
	return ret;
}

/*
 * gpgpu_queue_fini - 停队列并释放 coherent ring。
 * 必须先 STOP/RESET 让设备停止读取，再 dma_free_coherent()，否则设备可能
 * 继续 DMA 到已经归还的内存。
 */
void gpgpu_queue_fini(struct gpgpu_device *gdev)
{
	struct gpgpu_ring *ring = &gdev->ring;
	size_t bytes = sizeof(*ring->cpu) * GPGPU_QUEUE_ENTRIES;

	if (!ring->cpu)
		return;

	/* 停止设备访问 DMA 内存后，才能将 coherent ring 归还给 DMA 子系统。 */
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_STOP);
	gpgpu_writel(gdev, GPGPU_REG_QUEUE_CTRL, GPGPU_QUEUE_CTRL_RESET);
	dma_free_coherent(&gdev->pdev->dev, bytes, ring->cpu, ring->dma);
	ring->cpu = NULL;
}

/* gpgpu_queue_reset - 复位后复用原 coherent 内存，重新编程设备 queue。 */
int gpgpu_queue_reset(struct gpgpu_device *gdev)
{
	struct gpgpu_ring *ring = &gdev->ring;
	int ret;

	if (!ring->cpu)
		return -ENODEV;

	mutex_lock(&ring->lock);
	ret = gpgpu_queue_program_locked(gdev);
	mutex_unlock(&ring->lock);
	if (!ret)
		dev_info(&gdev->pdev->dev, "queue 已完成 reset 并重新上线\n");
	return ret;
}

/*
 * gpgpu_queue_handle_irq - IRQ 线程侧刷新队列进度。
 * complete_all() 唤醒等待 IRQ 的短等待者（允许多个），wake_up_all() 唤醒
 * 等待 ring 空位的提交者。IRQ 可能早于序号更新到达，所以唤醒者仍会轮询确认。
 */
void gpgpu_queue_handle_irq(struct gpgpu_device *gdev)
{
	struct gpgpu_ring *ring = &gdev->ring;

	mutex_lock(&ring->lock);
	gpgpu_queue_refresh_locked(gdev);
	mutex_unlock(&ring->lock);

	/* IRQ 可能早于 completed_seqno 更新抵达；唤醒者会主动轮询再确认一次。 */
	/* complete_all 而非 complete：可能有多个提交者同时等待可用 ring 空间。 */
	complete_all(&ring->irq_completion);
	wake_up_all(&ring->space_wq);
}

/*
 * gpgpu_queue_append_locked - 在 ring 尾部写入一条描述符头并分配 seqno。
 * 调用者必须持有 ring.lock 且已保证有空槽。tail_shadow 是单调计数器，
 * 数组下标用 tail & mask 得到；memset() 先清零，保证 reserved/payload 合规。
 */
static u64 gpgpu_queue_append_locked(struct gpgpu_device *gdev, u8 opcode)
{
	struct gpgpu_ring *ring = &gdev->ring;
	struct gpgpu_command_desc *desc;
	u64 seqno = ring->next_seqno++;

	/* tail_shadow 永不因回绕而清零；mask 只用于选择 256 槽数组中的物理位置。 */
	desc = &ring->cpu[ring->tail_shadow & ring->mask];
	memset(desc, 0, sizeof(*desc));
	desc->version = cpu_to_le16(GPGPU_ABI_MAJOR);
	desc->opcode = opcode;
	desc->size = cpu_to_le16(sizeof(*desc));
	desc->seqno = cpu_to_le64(seqno);
	ring->tail_shadow++;
	return seqno;
}

/*
 * gpgpu_queue_wait_seqno - 等待设备完成序号达到 target。
 * 每轮先主动读寄存器；不够则 reinit_completion() 后最多等 20 ms。
 * 这样 IRQ 只是低延迟唤醒，丢中断时轮询仍能恢复；总超时返回 -ETIMEDOUT。
 */
static int gpgpu_queue_wait_seqno(struct gpgpu_device *gdev, u64 target)
{
	struct gpgpu_ring *ring = &gdev->ring;
	unsigned long deadline = jiffies + msecs_to_jiffies(GPGPU_QUEUE_TIMEOUT_MS);

	for (;;) {
		unsigned long left;

		mutex_lock(&ring->lock);
		gpgpu_queue_refresh_locked(gdev);
		if (ring->completed_seqno >= target) {
			mutex_unlock(&ring->lock);
			return 0;
		}
		mutex_unlock(&ring->lock);

		if (time_after_eq(jiffies, deadline))
			break;

		/* 每轮都重新初始化 completion；随后即便错过 IRQ，20ms 后仍会主动读寄存器。 */
		reinit_completion(&ring->irq_completion);
		left = deadline - jiffies;
		wait_for_completion_timeout(&ring->irq_completion,
			min(left, msecs_to_jiffies(20)));
	}

	return -ETIMEDOUT;
}

/*
 * gpgpu_queue_lock_space - 等到整笔 job 需要的槽位全部空出，并取得 ring.lock。
 * 注意：成功返回时持有 ring->lock，调用者写完描述符后负责 unlock。
 * 先整单预留，避免“前半个 job 已写入、后半个没空间”的半提交。
 * 单笔超过 ring 容量直接返回 -E2BIG；总等待超时返回 -ETIMEDOUT。
 */
static int gpgpu_queue_lock_space(struct gpgpu_device *gdev, u32 needed)
{
	struct gpgpu_ring *ring = &gdev->ring;
	unsigned long deadline = jiffies + msecs_to_jiffies(GPGPU_QUEUE_TIMEOUT_MS);

	if (!needed || needed > ring->entries)
		return -E2BIG;
	for (;;) {
		unsigned long left;
		u32 used;

		mutex_lock(&ring->lock);
		gpgpu_queue_refresh_locked(gdev);
		used = ring->tail_shadow - ring->head_shadow;
		/* u32 自然回绕仍可正确得到差值，前提是生产者从不超过 ring 容量。 */
		if (used + needed <= ring->entries)
			return 0;
		mutex_unlock(&ring->lock);
		if (time_after_eq(jiffies, deadline))
			return -ETIMEDOUT;
		atomic64_inc(&gdev->ring_waits);
		left = deadline - jiffies;
		/* IRQ 唤醒更快；即使正好错过，也只会在下一轮 20ms 轮询时继续。 */
		reinit_completion(&ring->irq_completion);
		wait_for_completion_timeout(&ring->irq_completion,
			min(left, msecs_to_jiffies(20)));
	}
}

/*
 * gpgpu_queue_probe_selftest - probe 阶段的可重复硬件自检。
 * 在保留区写模式值，提交 NOP → FENCE → VRAM 内部 DMA，再用
 * gpgpu_queue_wait_seqno() 等完成并回读校验。
 * dma_wmb() 是 DMA 写内存屏障：保证描述符先于 doorbell 对设备可见。
 */
int gpgpu_queue_probe_selftest(struct gpgpu_device *gdev)
{
	struct gpgpu_ring *ring = &gdev->ring;
	struct gpgpu_command_desc *dma_desc;
	const u32 source = 0x1000;
	const u32 destination = 0x2000;
	const u32 pattern = 0x1a2b3c4d;
	u64 target;
	u32 used;
	int ret;

	/* BAR2 映射的 VRAM 同时是 DMA 的源和目的；不依赖 guest 普通内存。 */
	writel(pattern, gdev->bar2 + source);
	writel(0, gdev->bar2 + destination);

	mutex_lock(&ring->lock);
	gpgpu_queue_refresh_locked(gdev);
	used = ring->tail_shadow - ring->head_shadow;
	if (used > ring->entries - 3) {
		mutex_unlock(&ring->lock);
		return -EBUSY;
	}

	gpgpu_queue_append_locked(gdev, GPGPU_CMD_NOP);
	gpgpu_queue_append_locked(gdev, GPGPU_CMD_FENCE);
	target = gpgpu_queue_append_locked(gdev, GPGPU_CMD_DMA);
	dma_desc = &ring->cpu[(ring->tail_shadow - 1) & ring->mask];
	put_unaligned_le64(source, &dma_desc->payload[GPGPU_DMA_PAYLOAD_SRC]);
	put_unaligned_le64(destination, &dma_desc->payload[GPGPU_DMA_PAYLOAD_DST]);
	put_unaligned_le32(sizeof(pattern),
			   &dma_desc->payload[GPGPU_DMA_PAYLOAD_LENGTH]);
	dma_desc->payload[GPGPU_DMA_PAYLOAD_SRC_SPACE] = GPGPU_DMA_SPACE_VRAM;
	dma_desc->payload[GPGPU_DMA_PAYLOAD_DST_SPACE] = GPGPU_DMA_SPACE_VRAM;

	/* descriptor 先全可见，再通知设备读取新的 tail，绝不能调换此顺序。 */
	/* 发布屏障：保证 descriptor 的普通内存写在 doorbell MMIO 写之前对设备可见。 */
	dma_wmb();
	writel(ring->tail_shadow, gdev->bar4 + GPGPU_DOORBELL_QUEUE0);
	mutex_unlock(&ring->lock);

	ret = gpgpu_queue_wait_seqno(gdev, target);
	if (ret) {
		dev_err(&gdev->pdev->dev, "ring 自检等待 seqno=%llu 超时\n", target);
		return ret;
	}
	if (readl(gdev->bar2 + destination) != pattern) {
		dev_err(&gdev->pdev->dev, "VRAM DMA 自检数据不匹配\n");
		return -EIO;
	}
	if (gpgpu_readl(gdev, GPGPU_REG_QUEUE_STATUS) & GPGPU_QUEUE_STATUS_ERROR)
		return -EIO;

	dev_info(&gdev->pdev->dev,
		 "ring 自检通过：NOP/FENCE/DMA，完成 seqno=%llu\n", target);
	return 0;
}

/*
 * gpgpu_queue_append_dma_locked - 写一条 DMA 描述符。
 * 按 h2d 决定 src/dst：一端是 SYSTEM DMA 地址，另一端是 VRAM 偏移；
 * 地址空间字节 0 表示 SYSTEM、1 表示 VRAM。put_unaligned_le*() 负责小端编码。
 */
static u64 gpgpu_queue_append_dma_locked(struct gpgpu_device *gdev,
					 dma_addr_t system, u64 vram,
					 u32 length, bool h2d)
{
	struct gpgpu_ring *ring = &gdev->ring;
	struct gpgpu_command_desc *desc;
	u64 seqno = gpgpu_queue_append_locked(gdev, GPGPU_CMD_DMA);

	desc = &ring->cpu[(ring->tail_shadow - 1) & ring->mask];
	if (h2d) {
		put_unaligned_le64(system, &desc->payload[GPGPU_DMA_PAYLOAD_SRC]);
		put_unaligned_le64(vram, &desc->payload[GPGPU_DMA_PAYLOAD_DST]);
		desc->payload[GPGPU_DMA_PAYLOAD_SRC_SPACE] = 0;
		desc->payload[GPGPU_DMA_PAYLOAD_DST_SPACE] = GPGPU_DMA_SPACE_VRAM;
	} else {
		put_unaligned_le64(vram, &desc->payload[GPGPU_DMA_PAYLOAD_SRC]);
		put_unaligned_le64(system, &desc->payload[GPGPU_DMA_PAYLOAD_DST]);
		desc->payload[GPGPU_DMA_PAYLOAD_SRC_SPACE] = GPGPU_DMA_SPACE_VRAM;
		desc->payload[GPGPU_DMA_PAYLOAD_DST_SPACE] = 0;
	}
	put_unaligned_le32(length, &desc->payload[GPGPU_DMA_PAYLOAD_LENGTH]);
	return seqno;
}

/*
 * gpgpu_queue_submit_dma_job - 把一笔 DMA job 展开成描述符并发布。
 * 两遍扫描 SG：第一遍合并相邻 DMA 地址、算出整单 needed；第二遍才写 ring。
 * for_each_sgtable_dma_sg() 遍历的是 dma_map_sgtable() 之后的 DMA 段。
 * 发布顺序：写描述符 → 挂 pending_jobs → dma_wmb() → 写 BAR4 doorbell。
 * 成功返回时 job 已可被 IRQ 完成路径看见；ring.lock 由本函数释放。
 */
int gpgpu_queue_submit_dma_job(struct gpgpu_job *job)
{
	struct gpgpu_device *gdev = job->gdev;
	struct gpgpu_ring *ring = &gdev->ring;
	struct scatterlist *sg;
	dma_addr_t pending_dma = 0;
	u64 vram = job->bo->offset + job->bo_offset;
	u32 pending_len = 0;
	u32 needed = 1;
	int i, ret;

	/* 先按连续 DMA 地址合并后计数，避免 SG 很碎时把可提交 job 误判为过大。 */
	for_each_sgtable_dma_sg(&job->sgt, sg, i) {
		dma_addr_t dma = sg_dma_address(sg);
		u32 length = sg_dma_len(sg);

		if (pending_len && pending_dma + pending_len == dma &&
		    length <= U32_MAX - pending_len) {
			pending_len += length;
			continue;
		}
		if (pending_len)
			needed++;
		pending_dma = dma;
		pending_len = length;
	}
	if (pending_len)
		needed++;
	/* needed 的第一项是 FENCE，剩余项才是合并后的 DMA descriptor。 */
	ret = gpgpu_queue_lock_space(gdev, needed);
	if (ret)
		return ret;

	pending_dma = 0;
	pending_len = 0;
	job->first_seqno = ring->next_seqno;
	job->descriptor_count = needed;

	for_each_sgtable_dma_sg(&job->sgt, sg, i) {
		dma_addr_t dma = sg_dma_address(sg);
		u32 length = sg_dma_len(sg);

		if (pending_len && pending_dma + pending_len == dma &&
		    length <= U32_MAX - pending_len) {
			pending_len += length;
			continue;
		}
		if (pending_len) {
			gpgpu_queue_append_dma_locked(gdev, pending_dma, vram,
						      pending_len,
						      job->direction == DMA_TO_DEVICE);
			vram += pending_len;
		}
		pending_dma = dma;
		pending_len = length;
	}
	if (pending_len) {
		gpgpu_queue_append_dma_locked(gdev, pending_dma, vram, pending_len,
					      job->direction == DMA_TO_DEVICE);
	}
	job->terminal_seqno = gpgpu_queue_append_locked(gdev, GPGPU_CMD_FENCE);

	/* job 必须先可被完成路径看见，再发布 doorbell。 */
	mutex_lock(&gdev->pending_lock);
	list_add_tail(&job->pending_node, &gdev->pending_jobs);
	mutex_unlock(&gdev->pending_lock);
	job->submitted_at_ns = ktime_get_ns();
	atomic64_inc(&gdev->pending_job_count);
	atomic64_inc(&gdev->submitted_jobs);
	atomic64_add(job->bytes, &gdev->dma_bytes);
	atomic64_add(needed - 1, &gdev->dma_segments);
	atomic64_add(needed, &gdev->descriptors);
	dma_wmb();
	writel(ring->tail_shadow, gdev->bar4 + GPGPU_DOORBELL_QUEUE0);
	atomic64_inc(&gdev->doorbells);
	trace_gpgpu_submit(job->job_id, job->first_seqno, job->terminal_seqno,
			   job->descriptor_count);
	mutex_unlock(&ring->lock);
	return 0;
}

/*
 * gpgpu_queue_submit_compute_job - 写一条 COMPUTE 描述符并敲门铃。
 * 该描述符自身就是终态边界，terminal_seqno 即它的 seqno。
 * payload 里放 kernel/args 的 VRAM 偏移、grid/block、args_size 和 max_cycles。
 */
int gpgpu_queue_submit_compute_job(struct gpgpu_job *job, const u16 grid[3],
				   const u16 block[3], u32 max_cycles)
{
	struct gpgpu_device *gdev = job->gdev;
	struct gpgpu_ring *ring = &gdev->ring;
	struct gpgpu_command_desc *desc;
	int ret;

	ret = gpgpu_queue_lock_space(gdev, 1);
	if (ret)
		return ret;
	job->first_seqno = ring->next_seqno;
	job->descriptor_count = 1;
	job->terminal_seqno = gpgpu_queue_append_locked(gdev, GPGPU_CMD_COMPUTE);
	desc = &ring->cpu[(ring->tail_shadow - 1) & ring->mask];
	put_unaligned_le64(job->bo->offset + job->bo_offset,
			   &desc->payload[GPGPU_COMPUTE_KERNEL_ADDR]);
	put_unaligned_le64(job->args_bo ? job->args_bo->offset + job->args_offset : 0,
			   &desc->payload[GPGPU_COMPUTE_KERNEL_ARGS]);
	put_unaligned_le16(grid[0], &desc->payload[GPGPU_COMPUTE_GRID_X]);
	put_unaligned_le16(grid[1], &desc->payload[GPGPU_COMPUTE_GRID_Y]);
	put_unaligned_le16(grid[2], &desc->payload[GPGPU_COMPUTE_GRID_Z]);
	put_unaligned_le16(block[0], &desc->payload[GPGPU_COMPUTE_BLOCK_X]);
	put_unaligned_le16(block[1], &desc->payload[GPGPU_COMPUTE_BLOCK_Y]);
	put_unaligned_le16(block[2], &desc->payload[GPGPU_COMPUTE_BLOCK_Z]);
	put_unaligned_le32(job->args_size,
			   &desc->payload[GPGPU_COMPUTE_ARGS_SIZE]);
	put_unaligned_le32(max_cycles,
			   &desc->payload[GPGPU_COMPUTE_MAX_CYCLES]);
	mutex_lock(&gdev->pending_lock);
	list_add_tail(&job->pending_node, &gdev->pending_jobs);
	mutex_unlock(&gdev->pending_lock);
	job->submitted_at_ns = ktime_get_ns();
	atomic64_inc(&gdev->pending_job_count);
	atomic64_inc(&gdev->submitted_jobs);
	atomic64_inc(&gdev->descriptors);
	dma_wmb();
	writel(ring->tail_shadow, gdev->bar4 + GPGPU_DOORBELL_QUEUE0);
	atomic64_inc(&gdev->doorbells);
	trace_gpgpu_submit(job->job_id, job->first_seqno, job->terminal_seqno,
			   job->descriptor_count);
	mutex_unlock(&ring->lock);
	return 0;
}
