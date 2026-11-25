// SPDX-License-Identifier: GPL-2.0-only
/* 短期 pin 用户页，建立 DMA-mapped SG，并在 terminal seqno 后严格反向清理。 */
#include <linux/dma-mapping.h> /* dma_map/unmap_sgtable：建立和撤销设备 DMA 地址。 */
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/overflow.h>
#include <linux/ktime.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "gpgpu_drv.h"
#include "include/uapi/linux/gpgpu.h"
#include "gpgpu_trace.h"

/*
 * gpgpu_job_release_resources - 归还一个 job 占用的执行资源（幂等）。
 * 清理顺序与申请顺序相反：dma_unmap_sgtable() 撤销设备 DMA 映射 →
 * sg_free_table() 释放 SG 表 → unpin_user_pages[_dirty_lock]() 解除页固定
 * （D2H 要标脏）→ kvfree() 释放页指针数组 → gpgpu_bo_put() 归还 BO 引用。
 * job 正常完成、reset abort、提交失败回滚和 REAP 都走这一个函数。
 */
static void gpgpu_job_release_resources(struct gpgpu_job *job)
{
	/* 清理顺序与申请顺序相反：先 unmap，再释放 SG，最后 unpin 用户页和 BO。 */
	if (job->mapped) {
		/* unmap 让 IOMMU/DMA API 撤销设备可见映射；此后硬件不可再使用 sgt。 */
		dma_unmap_sgtable(&job->gdev->pdev->dev, &job->sgt, job->direction, 0);
		job->mapped = false;
	}
	if (job->sgt_ready) {
		sg_free_table(&job->sgt);
		job->sgt_ready = false;
	}
	if (job->pages) {
		/* D2H 已让设备写入这些页，必须在 unpin 时告诉内核它们需要回写。 */
		if (job->dirty)
			unpin_user_pages_dirty_lock(job->pages, job->npages, true);
		else
			unpin_user_pages(job->pages, job->npages);
		kvfree(job->pages);
		job->pages = NULL;
		job->npages = 0;
	}
	if (job->bo) {
		gpgpu_bo_put(job->bo);
		job->bo = NULL;
	}
	if (job->args_bo) {
		gpgpu_bo_put(job->args_bo);
		job->args_bo = NULL;
	}
	for (int i = 0; i < ARRAY_SIZE(job->bound_bos); i++) {
		if (job->bound_bos[i]) {
			gpgpu_bo_put(job->bound_bos[i]);
			job->bound_bos[i] = NULL;
		}
	}
}

/* gpgpu_job_discard - 释放执行资源后 kfree job 本身；失败提交和 REAP 共用。 */
void gpgpu_job_discard(struct gpgpu_job *job)
{
	/* 失败提交或 REAP 都从这里销毁 job 软件对象。 */
	gpgpu_job_release_resources(job);
	kfree(job);
}

/*
 * gpgpu_job_register - 给 job 分配本 file 的 job_id 并登记到 xarray。
 * ida_alloc_min() 发号，xa_store() 建立 job_id → job 映射；
 * 必须先登记再敲门铃，否则极快完成的 IRQ 会找不到对应的软件对象。
 */
int gpgpu_job_register(struct gpgpu_job *job)
{
	struct gpgpu_file *gfile = job->gfile;
	int id, ret;

	/* job ID 也属于当前 file，不能让另一个进程猜中后查询。 */
	mutex_lock(&gfile->object_lock);
	id = ida_alloc_min(&gfile->job_ids, 1, GFP_KERNEL);
	if (id < 0) {
		mutex_unlock(&gfile->object_lock);
		return id;
	}
	job->job_id = id;
	/* 先登记 job 再发布 doorbell；否则极快完成的 IRQ 找不到自己的软件对象。 */
	ret = xa_err(xa_store(&gfile->jobs, id, job, GFP_KERNEL));
	if (ret)
		ida_free(&gfile->job_ids, id);
	mutex_unlock(&gfile->object_lock);
	return ret;
}

/*
 * gpgpu_dma_submit - 准备并提交一笔 H2D/D2H 用户页 DMA。
 * 关键 API：access_ok() 先粗查用户地址范围；u64_to_user_ptr() 把 UAPI 的
 * u64 转成用户指针；check_add_overflow() 防 offset+bytes 溢出；
 * kvmalloc_array() 分配页指针数组；pin_user_pages_fast() 短期固定用户页；
 * sg_alloc_table_from_pages() 把页组成 SG 表；dma_map_sgtable() 得到设备
 * 可用的 DMA 地址。任何一步失败都按已取得的资源反向清理。
 */
int gpgpu_dma_submit(struct gpgpu_file *gfile, u32 direction, u32 handle,
		     u64 bo_offset, u64 user_ptr, u64 bytes, u64 *job_id)
{
	struct gpgpu_job *job;
	struct gpgpu_bo *bo;
	void __user *ptr = u64_to_user_ptr(user_ptr);
	u64 end, span;
	unsigned long page_start;
	unsigned int page_offset;
	long pinned;
	int ret;

	/* 先验证用户指针和 BO 范围，再做任何 pin 或 DMA 映射。 */
	if ((direction != GPGPU_MEMCPY_H2D && direction != GPGPU_MEMCPY_D2H) ||
	    !bytes || !access_ok(ptr, bytes) ||
	    check_add_overflow(bo_offset, bytes, &end))
		return -EINVAL;
	bo = gpgpu_bo_lookup(gfile, handle);
	if (!bo)
		return -ENOENT;
	if (end > bo->size) {
		ret = -EINVAL;
		goto out_put_bo;
	}
	page_offset = offset_in_page(user_ptr);
	/* 用户缓冲区可从页中间开始；span 覆盖首尾不对齐后实际需要 pin 的整页范围。 */
	if (check_add_overflow(bytes, (u64)page_offset, &span) ||
	    DIV_ROUND_UP_ULL(span, PAGE_SIZE) > INT_MAX) {
		ret = -EOVERFLOW;
		goto out_put_bo;
	}

	job = kzalloc_obj(*job, GFP_KERNEL);
	if (!job) {
		ret = -ENOMEM;
		goto out_put_bo;
	}
	INIT_LIST_HEAD(&job->pending_node);
	INIT_LIST_HEAD(&job->completed_node);
	job->gdev = gfile->gdev;
	job->gfile = gfile;
	job->reset_generation = READ_ONCE(gfile->gdev->reset_generation);
	job->bo = bo;
	job->type = GPGPU_JOB_DMA;
	job->bo_offset = bo_offset;
	job->bytes = bytes;
	job->direction = direction == GPGPU_MEMCPY_H2D ? DMA_TO_DEVICE : DMA_FROM_DEVICE;
	job->dirty = direction == GPGPU_MEMCPY_D2H;
	job->npages = DIV_ROUND_UP_ULL(span, PAGE_SIZE);
	job->pages = kvmalloc_array(job->npages, sizeof(*job->pages), GFP_KERNEL);
	if (!job->pages) {
		ret = -ENOMEM;
		goto out_free_job;
	}

	/* pin 必须从页首开始，但 SG 表仍保留 page_offset 和精确 bytes。 */
	page_start = (unsigned long)user_ptr & PAGE_MASK;
	/* FOLL_WRITE 只在 D2H 时需要，因为设备将修改这些用户页。 */
	pinned = pin_user_pages_fast(page_start, job->npages,
			job->dirty ? FOLL_WRITE : 0, job->pages);
	if (pinned != job->npages) {
		ret = pinned < 0 ? pinned : -EFAULT;
		if (pinned > 0)
			unpin_user_pages(job->pages, pinned);
		kvfree(job->pages);
		job->pages = NULL;
		goto out_free_job;
	}
	/* SG 把可能物理不连续的用户页变成一份统一 DMA 传输描述。 */
	ret = sg_alloc_table_from_pages(&job->sgt, job->pages, job->npages,
				  page_offset, bytes, GFP_KERNEL);
	if (ret)
		goto out_free_job;
	job->sgt_ready = true;
	/* 设备使用的是 DMA 地址，不是用户虚拟地址或 CPU 物理地址。 */
	ret = dma_map_sgtable(&job->gdev->pdev->dev, &job->sgt, job->direction, 0);
	if (ret)
		goto out_free_job;
	job->mapped = true;
	ret = gpgpu_job_register(job);
	if (ret)
		goto out_free_job;
	/* 此调用会写 descriptor、把 job 加入 pending_jobs，并最终敲 BAR4 doorbell。 */
	ret = gpgpu_queue_submit_dma_job(job);
	if (ret)
		goto out_free_job;
	trace_gpgpu_dma_map(job->bytes, job->npages, job->sgt.nents,
			    job->descriptor_count - 1);
	*job_id = job->job_id;
	return 0;

out_free_job:
	if (job->job_id) {
		mutex_lock(&gfile->object_lock);
		xa_erase(&gfile->jobs, job->job_id);
		ida_free(&gfile->job_ids, job->job_id);
		mutex_unlock(&gfile->object_lock);
	}
	gpgpu_job_discard(job);
	return ret;
out_put_bo:
	gpgpu_bo_put(bo);
	return ret;
}

/*
 * gpgpu_compute_submit - 校验并提交一次 COMPUTE。
 * kernel/args/绑定 BO 都按当前 file 的 handle 查找并持有引用；地址参数槽由
 * memcpy_toio() 就地改写成 VRAM 偏移（memcpy_toio 是写 MMIO/设备窗口的接口）。
 * 注意：这会改写 args BO，复用同一参数块前必须等上一次 COMPUTE 结束。
 */
int gpgpu_compute_submit(struct gpgpu_file *gfile, u32 kernel_handle,
			u32 args_handle, u64 kernel_offset, u64 args_offset,
			u32 args_size, const u16 grid[3], const u16 block[3],
		u32 max_cycles, u32 address_arg_mask,
		const struct gpgpu_ioctl_arg_binding bindings[8], u64 *job_id)
{
	struct gpgpu_job *job;
	u64 end;
	int i, ret;

	/* grid/block 必须每一维非零；kernel 和 args 只能来自当前 file 的 BO。 */
	for (i = 0; i < 3; i++)
		if (!grid[i] || !block[i])
			return -EINVAL;
	if (!IS_ALIGNED(kernel_offset, 4) || address_arg_mask & ~0xffU ||
	    (args_size && args_size != GPGPU_KERNEL_ARGS_BYTES) ||
	    (!args_size && (args_handle || args_offset)) ||
	    (!args_size && address_arg_mask) ||
	    (args_size && !IS_ALIGNED(args_offset, 8)))
		return -EINVAL;
	job = kzalloc_obj(*job, GFP_KERNEL);
	if (!job)
		return -ENOMEM;
	INIT_LIST_HEAD(&job->pending_node);
	INIT_LIST_HEAD(&job->completed_node);
	job->gdev = gfile->gdev;
	job->gfile = gfile;
	job->reset_generation = READ_ONCE(gfile->gdev->reset_generation);
	job->type = GPGPU_JOB_COMPUTE;
	job->bo = gpgpu_bo_lookup(gfile, kernel_handle);
	if (!job->bo) {
		ret = -ENOENT;
		goto out_discard;
	}
	if (check_add_overflow(kernel_offset, 4ULL, &end) || end > job->bo->size) {
		ret = -EINVAL;
		goto out_discard;
	}
	job->bo_offset = kernel_offset;
	if (args_size) {
		job->args_bo = gpgpu_bo_lookup(gfile, args_handle);
		if (!job->args_bo) {
			ret = -ENOENT;
			goto out_discard;
		}
		if (check_add_overflow(args_offset, (u64)args_size, &end) ||
		    end > job->args_bo->size) {
			ret = -EINVAL;
			goto out_discard;
		}
		job->args_offset = args_offset;
		job->args_size = args_size;
		/* 地址参数先由 handle+offset 描述，下面再写成设备可理解的 VRAM offset。 */
		/* address_arg_mask 表示哪些 u64 参数槽保存“另一个 BO 内的地址”。 */
		for (i = 0; i < GPGPU_KERNEL_ARGS_SLOTS; i++) {
			struct gpgpu_bo *bound;
			__le64 value;

			if (!(address_arg_mask & BIT(i))) {
				if (bindings[i].handle || bindings[i].reserved0 ||
				    bindings[i].offset) {
					ret = -EINVAL;
					goto out_discard;
				}
				continue;
			}
			if (bindings[i].reserved0) {
				ret = -EINVAL;
				goto out_discard;
			}
			bound = gpgpu_bo_lookup(gfile, bindings[i].handle);
			if (!bound) {
				ret = -ENOENT;
				goto out_discard;
			}
			if (bindings[i].offset >= bound->size) {
				gpgpu_bo_put(bound);
				ret = -EINVAL;
				goto out_discard;
			}
			job->bound_bos[i] = bound;
			value = cpu_to_le64(bound->offset + bindings[i].offset);
			/* 写入的是受控 VRAM offset，而非用户提供的裸指针。 */
			memcpy_toio(job->gdev->bar2 + job->args_bo->offset +
				    job->args_offset + i * sizeof(value), &value, sizeof(value));
		}
	}
	ret = gpgpu_job_register(job);
	if (ret)
		goto out_discard;
	ret = gpgpu_queue_submit_compute_job(job, grid, block, max_cycles);
	if (ret) {
		mutex_lock(&gfile->object_lock);
		xa_erase(&gfile->jobs, job->job_id);
		ida_free(&gfile->job_ids, job->job_id);
		mutex_unlock(&gfile->object_lock);
		goto out_discard;
	}
	*job_id = job->job_id;
	return 0;
out_discard:
	gpgpu_job_discard(job);
	return ret;
}

/*
 * gpgpu_job_complete - 把已完成边界的 job 批量收尾。
 * 读取 completed_seqno 后，在 pending_lock 下用 list_move_tail() 把
 * terminal_seqno <= completed 的 job 移到临时链表，缩小锁区间；随后逐个
 * 释放执行资源、写 job->status、挂入所属 file 的 completed FIFO 并唤醒等待者。
 * job 此时不能 kfree：WAIT/poll/REAP 还要读取结果。
 */
void gpgpu_job_complete(struct gpgpu_device *gdev)
{
	LIST_HEAD(done);
	struct gpgpu_job *job, *tmp;
	u64 completed;

	/* 先取硬件完成边界，再把所有已到 terminal seqno 的 job 批量收割。 */
	mutex_lock(&gdev->ring.lock);
	completed = gdev->ring.completed_seqno;
	mutex_unlock(&gdev->ring.lock);
	mutex_lock(&gdev->pending_lock);
	list_for_each_entry_safe(job, tmp, &gdev->pending_jobs, pending_node) {
		if (job->terminal_seqno <= completed)
			list_move_tail(&job->pending_node, &done);
	}
	mutex_unlock(&gdev->pending_lock);
	list_for_each_entry_safe(job, tmp, &done, pending_node) {
		list_del(&job->pending_node);
		/* terminal_seqno 已完成，DMA 不再引用用户页和 BO，可以安全归还资源。 */
		gpgpu_job_release_resources(job);
		job->status = 0;
		atomic64_dec(&gdev->pending_job_count);
		atomic64_inc(&gdev->completed_jobs);
		trace_gpgpu_complete(job->job_id, job->status,
				     ktime_get_ns() - job->submitted_at_ns);
		mutex_lock(&job->gfile->object_lock);
		/* job 变成 completed 后仍不能 kfree：WAIT/POLL/REAP 还需要读取其结果。 */
		list_add_tail(&job->completed_node, &job->gfile->completed_jobs);
		mutex_unlock(&job->gfile->object_lock);
		wake_up_all(&job->gfile->job_wq);
	}
}

/*
 * gpgpu_abort_all_jobs - reset/remove 的共同终态路径。
 * list_splice_init() 一次性把设备在途链表搬空，再逐个释放执行资源、
 * 标记错误 status 并送入各 file 的完成 FIFO，唤醒等待者。
 */
void gpgpu_abort_all_jobs(struct gpgpu_device *gdev, s32 status)
{
	LIST_HEAD(aborted);
	struct gpgpu_job *job, *tmp;

	/* reset/remove 不能等待硬件完成，因此统一给在途 job 一个错误终态。 */
	mutex_lock(&gdev->pending_lock);
	list_splice_init(&gdev->pending_jobs, &aborted);
	mutex_unlock(&gdev->pending_lock);
	list_for_each_entry_safe(job, tmp, &aborted, pending_node) {
		list_del(&job->pending_node);
		gpgpu_job_release_resources(job);
		job->status = status;
		atomic64_dec(&gdev->pending_job_count);
		atomic64_inc(&gdev->failed_jobs);
		atomic_set(&gdev->last_error, status);
		trace_gpgpu_complete(job->job_id, job->status,
				     ktime_get_ns() - job->submitted_at_ns);
		mutex_lock(&job->gfile->object_lock);
		list_add_tail(&job->completed_node, &job->gfile->completed_jobs);
		mutex_unlock(&job->gfile->object_lock);
		wake_up_all(&job->gfile->job_wq);
	}
}

/* gpgpu_file_jobs_done - 判断本 file 是否还有未进入终态的 job。 */
bool gpgpu_file_jobs_done(struct gpgpu_file *gfile)
{
	struct gpgpu_job *job;
	unsigned long index;
	bool done = true;

	/* close 只关心是否还有未完成 job，完成 FIFO 由后续路径消费。 */
	mutex_lock(&gfile->object_lock);
	xa_for_each(&gfile->jobs, index, job) {
		if (list_empty(&job->completed_node)) {
			done = false;
			break;
		}
	}
	mutex_unlock(&gfile->object_lock);
	return done;
}

/*
 * gpgpu_job_wait - 按 job_id 等待并读取终态，但不销毁 job。
 * timeout_ns：-1 无限等、0 立即查、正数为纳秒超时。
 * wait_event_interruptible_timeout() 是可被信号打断的等待；醒来后必须重新
 * 查表，因为“被唤醒”不等于“目标 job 已完成”（等待的是整个 file 的 FIFO）。
 */
int gpgpu_job_wait(struct gpgpu_file *gfile, u64 job_id, s64 timeout_ns,
		    s32 *status, u64 *terminal_seqno)
{
	struct gpgpu_job *job;
	long timeout;

	/* WAIT 不删除 job，只观察终态；REAP 才回收 ID 和软件对象。 */
	if (timeout_ns < -1)
		return -EINVAL;
	if (timeout_ns == -1)
		timeout = MAX_SCHEDULE_TIMEOUT;
	else
		timeout = nsecs_to_jiffies(timeout_ns);
	for (;;) {
		mutex_lock(&gfile->object_lock);
		job = xa_load(&gfile->jobs, job_id);
		if (!job) {
			mutex_unlock(&gfile->object_lock);
			return -ENOENT;
		}
		if (!list_empty(&job->completed_node)) {
			*status = job->status;
			*terminal_seqno = job->terminal_seqno;
			mutex_unlock(&gfile->object_lock);
			return 0;
		}
		mutex_unlock(&gfile->object_lock);
		if (!timeout)
			return -ETIMEDOUT;
		/* 条件检查放在 wait_event 内可避免“检查完正好完成”造成永久睡眠。 */
		timeout = wait_event_interruptible_timeout(gfile->job_wq,
			!list_empty_careful(&gfile->completed_jobs), timeout);
		if (timeout < 0)
			return timeout;
	}
}

/*
 * gpgpu_job_reap - 从本 file 的完成 FIFO 取走队首记录。
 * xa_erase() + ida_free() 使 job_id 可复用，随后 gpgpu_job_discard() 释放
 * job 元数据。FIFO 为空返回 -EAGAIN。
 */
int gpgpu_job_reap(struct gpgpu_file *gfile, u64 *job_id, s32 *status,
		    u64 *terminal_seqno)
{
	struct gpgpu_job *job;

	/* REAP 固定按当前 file 的完成 FIFO 顺序取出一个 job。 */
	mutex_lock(&gfile->object_lock);
	if (list_empty(&gfile->completed_jobs)) {
		mutex_unlock(&gfile->object_lock);
		return -EAGAIN;
	}
	job = list_first_entry(&gfile->completed_jobs, struct gpgpu_job,
				       completed_node);
	list_del(&job->completed_node);
	xa_erase(&gfile->jobs, job->job_id);
	ida_free(&gfile->job_ids, job->job_id);
	*job_id = job->job_id;
	*status = job->status;
	*terminal_seqno = job->terminal_seqno;
	mutex_unlock(&gfile->object_lock);
	gpgpu_job_discard(job);
	return 0;
}
