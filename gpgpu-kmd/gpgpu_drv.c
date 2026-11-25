// SPDX-License-Identifier: GPL-2.0-only
/*
 * 教学 GPGPU 的 PCI 入口。
 *
 * miscdevice 承担稳定的 /dev/gpgpu0 生命周期锚点；KMD 在这里串行化 submit、
 * reset 和 close。probe 的 DMA ring 自检仍是 PCI 绑定成功的端到端基础验收。
 */
#include <linux/fs.h>
#include <linux/jiffies.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/poll.h>
#include <linux/slab.h>
#include <linux/uaccess.h>

#include "gpgpu_drv.h"
#include "include/uapi/linux/gpgpu.h"
#include "gpgpu_trace.h"

/*
 * gpgpu_device_release - gdev 的 kref 归零回调。
 * 最后一个 file、BO 和 PCI remove 都放手后，才真正销毁 VRAM 池并释放 gdev。
 * container_of()：由内嵌的 refcount 成员反推出外层 struct gpgpu_device。
 */
static void gpgpu_device_release(struct kref *refcount)
{
	struct gpgpu_device *gdev = container_of(refcount, struct gpgpu_device,
						    refcount);

	/* 到这里说明 PCI remove 引用和所有 file/BO 引用都已消失。 */
	gpgpu_bo_fini(gdev);
	kfree(gdev);
}

/*
 * gpgpu_device_get - 为仍要访问设备对象的代码增加一份设备引用。
 *
 * kref_get() 只做原子自增，不会睡眠，也不会检查对象是否已经释放；调用者必须
 * 已经持有一份有效引用（例如当前 file 自己的引用）才能继续 get。
 * 典型调用点：open 时把设备交给新 file、BO 创建时让 BO 持有设备。
 */
void gpgpu_device_get(struct gpgpu_device *gdev)
{
	kref_get(&gdev->refcount);
}

/*
 * gpgpu_device_put - 归还一份设备引用，必要时触发设备对象释放。
 *
 * kref_put() 原子减一；只有减到 0 时才调用 gpgpu_device_release()。
 * 因此本函数可能睡眠（release 里会 gen_pool_destroy / kfree），不能在硬中断里调用。
 */
void gpgpu_device_put(struct gpgpu_device *gdev)
{
	kref_put(&gdev->refcount, gpgpu_device_release);
}

/*
 * gpgpu_begin_reset - 尝试取得本轮设备复位的所有权。
 *
 * 返回值：
 *   1  - 调用者成为 reset owner，必须继续调用 gpgpu_finish_reset()；
 *   0  - 已有复位正在进行，调用者应等待 gdev->reset_done；
 *   <0 - 设备不在可复位状态（例如已经 DEAD/REMOVING），返回 -ENODEV。
 *
 * lifecycle_lock 保护设备状态机，保证同一时刻只有一个 owner 把 ONLINE
 * 切到 RESETTING。WRITE_ONCE() 避免编译器把状态写拆开或缓存在寄存器里。
 * reinit_completion() 为这一轮复位重新初始化完成量：completion 是一次性
 * 事件，复用前必须 reinit，否则上一次的 complete 会让等待者立即返回。
 */
static int gpgpu_begin_reset(struct gpgpu_device *gdev, s32 status)
{
	int ret = 0;

	mutex_lock(&gdev->lifecycle_lock);
	if (gdev->state == GPGPU_STATE_ONLINE) {
		/* 只有第一个触发者把 ONLINE 切走，其他人会等待同一轮 reset_done。 */
		WRITE_ONCE(gdev->state, GPGPU_STATE_RESETTING);
		gdev->reset_status = status;
		reinit_completion(&gdev->reset_done);
		ret = 1;
	} else if (gdev->state == GPGPU_STATE_RESETTING) {
		ret = 0;
	} else {
		ret = -ENODEV;
	}
	mutex_unlock(&gdev->lifecycle_lock);
	return ret;
}

/*
 * gpgpu_finish_reset - 执行完整的设备级恢复，并结束这一轮复位。
 *
 * 调用者已经通过 gpgpu_begin_reset() 把 state 切到 RESETTING。
 *
 * 顺序很重要：
 *   1. submit_lock：与“写 descriptor + 敲门铃”的提交路径互斥；
 *   2. 关设备中断使能，避免复位过程中又收到完成/错误中断；
 *   3. gpgpu_abort_all_jobs()：把在途 job 标为错误终态并送入各 file 的完成 FIFO；
 *   4. gpgpu_queue_reset()：复用原 coherent 内存，重新写 base/size/ENABLE；
 *   5. 成功时 generation++ 并回 ONLINE；失败则进入 DEAD，不再接受新工作。
 *
 * complete_all() 唤醒所有等待同一轮复位结果的线程；mutex_unlock() 在 complete
 * 之后，保证等待者醒来时能读到已经写好的 reset_result/generation。
 */
static int gpgpu_finish_reset(struct gpgpu_device *gdev)
{
	s32 status;
	u64 generation;
	int ret;

	/* submit_lock 把“发布 descriptor”与“重配同一个 ring”变成互斥事务。 */
	mutex_lock(&gdev->submit_lock);
	/* 先让设备安静下来，再把所有旧 generation 的 job 送入 completed FIFO。 */
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
	mutex_lock(&gdev->lifecycle_lock);
	status = gdev->reset_status;
	mutex_unlock(&gdev->lifecycle_lock);
	gpgpu_abort_all_jobs(gdev, status);
	ret = gpgpu_queue_reset(gdev);
	mutex_unlock(&gdev->submit_lock);

	mutex_lock(&gdev->lifecycle_lock);
	gdev->reset_result = ret;
	if (ret) {
		WRITE_ONCE(gdev->state, GPGPU_STATE_DEAD);
	} else {
		/* generation 只在成功重建后递增，用户可据此判断旧异步上下文已经作废。 */
		gdev->reset_generation++;
		WRITE_ONCE(gdev->state, GPGPU_STATE_ONLINE);
	}
	generation = gdev->reset_generation;
	complete_all(&gdev->reset_done);
	mutex_unlock(&gdev->lifecycle_lock);
	atomic64_inc(&gdev->reset_count);
	atomic_set(&gdev->last_error, status);
	trace_gpgpu_reset(status, generation);
	return ret;
}

/*
 * gpgpu_schedule_reset - 在可睡眠的 workqueue 上下文中安排一次复位。
 *
 * 错误 IRQ 线程里不能直接做复位：复位要拿 mutex、释放 DMA 映射、重配 MMIO，
 * 这些操作可能睡眠。schedule_work() 把 gdev->reset_work 交给内核工作队列线程，
 * 由 gpgpu_reset_workfn() 稍后执行。
 * 如果已有复位在进行（begin_reset 返回 0），这里什么也不做，让现有 owner 收尾。
 */
void gpgpu_schedule_reset(struct gpgpu_device *gdev, s32 status)
{
	if (gpgpu_begin_reset(gdev, status) > 0)
		schedule_work(&gdev->reset_work);
}

/*
 * gpgpu_device_reset - 同步复位入口。
 * owner 直接执行复位；其他调用者等待同一轮 reset_done 后取结果。
 * 成功时回填 generation，供用户区分复位前后的异步上下文。
 */
int gpgpu_device_reset(struct gpgpu_device *gdev, s32 status, u64 *generation)
{
	int owner, ret;

	owner = gpgpu_begin_reset(gdev, status);
	if (owner < 0)
		return owner;
	if (owner > 0)
		ret = gpgpu_finish_reset(gdev);
	else {
		wait_for_completion(&gdev->reset_done);
		mutex_lock(&gdev->lifecycle_lock);
		ret = gdev->reset_result;
		mutex_unlock(&gdev->lifecycle_lock);
	}
	if (!ret && generation) {
		mutex_lock(&gdev->lifecycle_lock);
		*generation = gdev->reset_generation;
		mutex_unlock(&gdev->lifecycle_lock);
	}
	return ret;
}

/* gpgpu_reset_workfn - workqueue 回调，实际执行 gpgpu_finish_reset()。 */
static void gpgpu_reset_workfn(struct work_struct *work)
{
	struct gpgpu_device *gdev = container_of(work, struct gpgpu_device,
						    reset_work);
	int ret;

	ret = gpgpu_finish_reset(gdev);
	if (ret)
		dev_err(&gdev->pdev->dev, "queue reset 失败：%d\n", ret);
}

/*
 * gpgpu_open - 每次 open 建立一个 gpgpu_file。
 * 它持有本 fd 私有的 BO/token/job 表，但不是硬件 context；所有 file 共享一条 ring。
 * 内核 API：container_of() 由内嵌 miscdev 找回 gdev；kref_get() 保住设备；
 * kzalloc_obj() 分配并清零对象；xa_init()/ida_init() 初始化查表与编号器；
 * init_waitqueue_head() 初始化 WAIT/poll 的等待队列。
 */
static int gpgpu_open(struct inode *inode, struct file *file)
{
	struct miscdevice *miscdev = file->private_data;
	struct gpgpu_device *gdev = container_of(miscdev, struct gpgpu_device,
						      miscdev);
	struct gpgpu_file *gfile;
	int ret = 0;

	/* 取设备引用必须和 ONLINE 检查在同一临界区，避免 remove 刚好释放 gdev。 */
	mutex_lock(&gdev->lifecycle_lock);
	if (gdev->state != GPGPU_STATE_ONLINE)
		ret = -ENODEV;
	else
		gpgpu_device_get(gdev);
	mutex_unlock(&gdev->lifecycle_lock);
	if (ret)
		return ret;
	gfile = kzalloc_obj(*gfile, GFP_KERNEL);
	if (!gfile) {
		gpgpu_device_put(gdev);
		return -ENOMEM;
	}
	gfile->gdev = gdev;
	mutex_init(&gfile->object_lock);
	xa_init(&gfile->bos);
	xa_init(&gfile->mmap_tokens);
	ida_init(&gfile->handles);
	ida_init(&gfile->mmap_ids);
	xa_init(&gfile->jobs);
	ida_init(&gfile->job_ids);
	INIT_LIST_HEAD(&gfile->completed_jobs);
	init_waitqueue_head(&gfile->job_wq);

	/* 后续 ioctl 只从 file 得到私有对象表，不暴露全局设备地址。 */
	file->private_data = gfile;
	return nonseekable_open(inode, file);
}

/*
 * gpgpu_release - 最后一个 fd 引用关闭时的收尾。
 * 先禁止新提交，限时等待本 file 的在途 job；超时才请求设备级复位；
 * 随后 REAP 清空完成 FIFO，销毁 ID/Object 表并归还设备引用。
 */
static int gpgpu_release(struct inode *inode, struct file *file)
{
	struct gpgpu_file *gfile = file->private_data;
	struct gpgpu_device *gdev = gfile->gdev;
	long left;

	/* close 是关闭闸门，不立即释放仍可能被硬件引用的对象。 */
	WRITE_ONCE(gfile->closing, true);
	left = wait_event_timeout(gfile->job_wq, gpgpu_file_jobs_done(gfile),
				  msecs_to_jiffies(GPGPU_QUEUE_TIMEOUT_MS));
	if (!left && !gpgpu_file_jobs_done(gfile))
		gpgpu_device_reset(gdev, -ETIMEDOUT, NULL);

	while (!gpgpu_job_reap(gfile, &(u64){ 0 }, &(s32){ 0 }, &(u64){ 0 }))
		;
	/* 所有 job 已从 xarray/FIFO 删除后，才能销毁 file 私有的 ID 与 BO capability 表。 */
	ida_destroy(&gfile->job_ids);
	xa_destroy(&gfile->jobs);
	gpgpu_bo_close_file(gfile);
	kfree(gfile);
	gpgpu_device_put(gdev);
	return 0;
}

/*
 * gpgpu_submit_lock - 取得提交锁并检查 file/设备状态。
 * 成功返回 0 时调用者持有 gdev->submit_lock，必须自行 unlock；
 * 失败时函数内部已解锁，返回 -ESHUTDOWN（file 关闭中）或 -EAGAIN（设备非 ONLINE）。
 */
static int gpgpu_submit_lock(struct gpgpu_file *gfile)
{
	struct gpgpu_device *gdev = gfile->gdev;
	int ret = 0;

	/* 成功返回时调用者拥有 submit_lock，必须在所有失败分支之外显式 unlock。 */
	mutex_lock(&gdev->submit_lock);
	if (READ_ONCE(gfile->closing))
		ret = -ESHUTDOWN;
	else if (READ_ONCE(gdev->state) != GPGPU_STATE_ONLINE)
		ret = -EAGAIN;
	if (ret)
		mutex_unlock(&gdev->submit_lock);
	return ret;
}

/*
 * gpgpu_ioctl - 用户态 UAPI 的总入口。
 * 统一流程：copy_from_user() 把不可信参数复制进内核（不能直接解引用用户指针）
 * → 校验 size/flags/reserved → 分派到 BO/DMA/COMPUTE/WAIT/REAP/RESET
 * → 需要返回结果时用 copy_to_user() 回填。
 * 用户始终拿不到 descriptor、DMA 地址或 VRAM 绝对偏移。
 */
static long gpgpu_ioctl(struct file *file, unsigned int command,
			 unsigned long argument)
{
	struct gpgpu_file *gfile = file->private_data;
	void __user *argp = (void __user *)argument;

	switch (command) {
	case GPGPU_IOCTL_BO_CREATE: {
		struct gpgpu_ioctl_bo_create args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0 ||
		    !args.bytes || !IS_ALIGNED(args.bytes, PAGE_SIZE))
			return -EINVAL;
		/* 返回的是当前 file 私有 capability，不是 BAR2 中的真实位置。 */
		ret = gpgpu_bo_create(gfile, args.bytes, &args.handle,
				      &args.mmap_offset);
		if (ret)
			return ret;
		if (copy_to_user(argp, &args, sizeof(args))) {
			gpgpu_bo_destroy(gfile, args.handle);
			return -EFAULT;
		}
		return 0;
	}
	case GPGPU_IOCTL_GET_INFO: {
		struct gpgpu_ioctl_get_info args;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0 ||
		    args.uapi_version != GPGPU_UAPI_VERSION)
			return -EINVAL;
		/* 这是纯查询，不创建 BO、不触碰 ring，也不会改变设备状态。 */
		args.device_abi = (GPGPU_ABI_MAJOR << 16) | GPGPU_ABI_MINOR;
		args.caps = gpgpu_readl(gfile->gdev, GPGPU_REG_DEVICE_CAPS);
		args.queue_entries = gfile->gdev->ring.entries;
		args.kernel_args_bytes = GPGPU_KERNEL_ARGS_BYTES;
		args.vram_bytes = gfile->gdev->vram_size;
		return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0;
	}
	case GPGPU_IOCTL_BO_DESTROY: {
		struct gpgpu_ioctl_bo_destroy args;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.reserved0)
			return -EINVAL;
		return gpgpu_bo_destroy(gfile, args.handle);
	}
	case GPGPU_IOCTL_MEMCPY: {
		struct gpgpu_ioctl_memcpy args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* submit_lock 防止 reset 与“写 descriptor + doorbell”交错发生。 */
		ret = gpgpu_submit_lock(gfile);
		if (ret)
			return ret;
		ret = gpgpu_dma_submit(gfile, args.direction, args.handle,
				       args.bo_offset, args.user_ptr, args.bytes,
				       &args.job_id);
		mutex_unlock(&gfile->gdev->submit_lock);
		if (ret)
			return ret;
		return copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0;
	}
	case GPGPU_IOCTL_SUBMIT: {
		struct gpgpu_ioctl_submit args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0 ||
		    args.reserved1)
			return -EINVAL;
		/* COMPUTE 和 DMA 共享硬件 ring，故也必须拿同一把提交锁。 */
		ret = gpgpu_submit_lock(gfile);
		if (ret)
			return ret;
		ret = gpgpu_compute_submit(gfile, args.kernel_handle, args.args_handle,
			args.kernel_offset, args.args_offset, args.args_size, args.grid,
			args.block, args.max_cycles, args.address_arg_mask, args.bindings,
			&args.job_id);
		mutex_unlock(&gfile->gdev->submit_lock);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	case GPGPU_IOCTL_WAIT: {
		struct gpgpu_ioctl_wait args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* WAIT 只观察 job；真正移除 job 和释放其元数据的是 REAP。 */
		ret = gpgpu_job_wait(gfile, args.job_id, args.timeout_ns, &args.status,
				     &args.terminal_seqno);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	case GPGPU_IOCTL_REAP: {
		struct gpgpu_ioctl_reap args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* REAP 按该 file 的完成 FIFO 取一个 job，并使其 job ID 失效。 */
		ret = gpgpu_job_reap(gfile, &args.job_id, &args.status,
				      &args.terminal_seqno);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	case GPGPU_IOCTL_RESET: {
		struct gpgpu_ioctl_reset args;
		int ret;

		if (copy_from_user(&args, argp, sizeof(args)))
			return -EFAULT;
		if (args.size != sizeof(args) || args.flags || args.reserved0)
			return -EINVAL;
		/* 显式 reset 与 error/timeout reset 走同一状态机和统一清理路径。 */
		ret = gpgpu_device_reset(gfile->gdev, -EIO, &args.generation);
		return ret ? ret : (copy_to_user(argp, &args, sizeof(args)) ? -EFAULT : 0);
	}
	default:
		return -ENOTTY;
	}
}

/*
 * gpgpu_mmap - 把 mmap 请求转给 BO 层。
 * vma 的 vm_pgoff 在本驱动中是 file 私有 token，不是物理页号；
 * 因此用户无法借此映射 BAR0/BAR4 或别人的 VRAM。
 */
static int gpgpu_mmap(struct file *file, struct vm_area_struct *vma)
{
	return gpgpu_bo_mmap(file->private_data, vma);
}

/*
 * gpgpu_poll - 可读表示“有完成但尚未 REAP 的 job”，不是可读 VRAM 数据。
 * poll_wait() 只登记等待队列；真实状态仍在 object_lock 下重新检查。
 * 设备复位/死亡上报 EPOLLERR，移除上报 EPOLLHUP。
 */
static __poll_t gpgpu_poll(struct file *file, poll_table *wait)
{
	struct gpgpu_file *gfile = file->private_data;
	__poll_t mask = 0;

	/* poll_wait 只登记等待队列；真正的可读状态仍需在 object_lock 下重新检查。 */
	poll_wait(file, &gfile->job_wq, wait);
	mutex_lock(&gfile->object_lock);
	if (!list_empty(&gfile->completed_jobs))
		mask |= EPOLLIN | EPOLLRDNORM;
	mutex_unlock(&gfile->object_lock);
	if (READ_ONCE(gfile->gdev->state) == GPGPU_STATE_RESETTING ||
	    READ_ONCE(gfile->gdev->state) == GPGPU_STATE_DEAD)
		mask |= EPOLLERR;
	if (READ_ONCE(gfile->gdev->state) >= GPGPU_STATE_REMOVING)
		mask |= EPOLLHUP;
	return mask;
}

static const struct file_operations gpgpu_fops = {
	/* miscdevice 将这些回调绑定到每个 /dev/gpgpu0 文件描述符。 */
	.owner = THIS_MODULE,
	.open = gpgpu_open,
	.release = gpgpu_release,
	.unlocked_ioctl = gpgpu_ioctl,
	.mmap = gpgpu_mmap,
	.poll = gpgpu_poll,
	.llseek = noop_llseek,
};

/*
 * gpgpu_validate_device - 读 BAR0 确认 magic、ABI 主版本、必需能力和 VRAM 容量。
 * readl() 是 MMIO 读接口，不能换成普通指针解引用。
 * 只有全部匹配才让 probe 继续，避免把不兼容设备暴露成 /dev/gpgpu0。
 */
static int gpgpu_validate_device(struct gpgpu_device *gdev)
{
	u32 magic, abi, caps;
	u64 vram_size;

	magic = gpgpu_readl(gdev, GPGPU_REG_DEVICE_ID);
	abi = gpgpu_readl(gdev, GPGPU_REG_ABI_VERSION);
	caps = gpgpu_readl(gdev, GPGPU_REG_DEVICE_CAPS);
	vram_size = (u64)gpgpu_readl(gdev, GPGPU_REG_VRAM_SIZE_LO) |
		    ((u64)gpgpu_readl(gdev, GPGPU_REG_VRAM_SIZE_HI) << 32);

	if (magic != GPGPU_DEVICE_ID_VALUE) {
		dev_err(&gdev->pdev->dev, "错误的设备 magic：%#x\n", magic);
		return -ENODEV;
	}
	/* ABI_VERSION 的高 16 位为 major，低 16 位为 minor（设备值为 0x00010000）。 */
	if ((abi >> 16) != GPGPU_ABI_MAJOR) {
		dev_err(&gdev->pdev->dev, "不兼容的 ABI：%u.%u\n", abi >> 16,
			abi & 0xffff);
		return -EPROTONOSUPPORT;
	}
	if ((caps & GPGPU_REQUIRED_CAPS) != GPGPU_REQUIRED_CAPS) {
		dev_err(&gdev->pdev->dev, "设备 capability 不完整：%#x\n", caps);
		return -EOPNOTSUPP;
	}
	if (!vram_size)
		return -EINVAL;
	gdev->vram_size = vram_size;

	dev_info(&gdev->pdev->dev,
		 "已确认 ABI %u.%u，VRAM=%llu MiB，caps=%#x\n",
		 abi >> 16, abi & 0xffff, vram_size >> 20, caps);
	return 0;
}

/*
 * gpgpu_probe - PCI 匹配 1234:1337 后由 PCI core 调用。
 * 顺序：enable → DMA mask → Bus Master → BAR 映射 → ABI 校验 → BO 池 →
 * MSI-X → ring → 自检 → /dev/gpgpu0。每个 err_ 标签只回收已经取得的资源。
 * 关键 API：pcim_enable_device() 受 devres 管理的设备使能；
 * dma_set_mask_and_coherent() 协商设备可寻址宽度；
 * pci_set_master() 打开 Bus Master，允许设备发起 DMA；
 * pcim_iomap_regions() 申请并映射 BAR，失败/移除时由 devres 自动回收。
 */
static int gpgpu_probe(struct pci_dev *pdev, const struct pci_device_id *id)
{
	struct gpgpu_device *gdev;
	void __iomem * const *bars;
	int ret;

	gdev = kzalloc_obj(*gdev, GFP_KERNEL);
	if (!gdev)
		return -ENOMEM;

	kref_init(&gdev->refcount);                   /* 持有设备对象的初始引用，计数从 1 开始。 */
	gdev->pdev = pdev;                                 /* 保存 PCI 设备指针，后续用它申请 MSI-X 等资源。 */
	gdev->state = GPGPU_STATE_PROBING;                 /* 标记设备仍在初始化。 */
	mutex_init(&gdev->lifecycle_lock);                 /* 保护设备状态切换和 open 时取引用。 */
	mutex_init(&gdev->submit_lock);                    /* 让写命令、敲门铃与复位重配 ring 互斥。 */
	init_completion(&gdev->reset_done);              /* 复位结束时用它唤醒等待者。 */
	atomic_set(&gdev->pending_irq_bits, 0);        /* 清空待 IRQ 线程处理的原因位。 */
	mutex_init(&gdev->pending_lock);                    /* 保护在途任务链表的增删和遍历。 */
	INIT_LIST_HEAD(&gdev->pending_jobs);          /* 让链表头的前后指针都指向自身。 */
	INIT_WORK(&gdev->reset_work, gpgpu_reset_workfn);   /* 登记异步复位的回调。 */
	atomic_set(&gdev->last_error, 0);              /* 初始无错误，后续记录最近一次错误码。 */
	pci_set_drvdata(pdev, gdev);                  /* 关联驱动私有对象，供 remove 时取回。 */

	ret = pcim_enable_device(pdev);
	/* pcim_ 前缀表示 BAR 映射等 devres 资源会在 probe 失败/remove 时自动回收。 */
	if (ret)
		goto err_put;

	/* 优先请求 64 位 DMA 地址；旧平台不支持时回退到 32 位，并非立即失败。 */
	ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(64));
	if (ret) {
		ret = dma_set_mask_and_coherent(&pdev->dev, DMA_BIT_MASK(32));
		if (ret)
			goto err_put;
	}
	/* 设置 Command.BusMaster，使 QEMU 设备经 pci_dma_read/write 访问 guest RAM。 */
	pci_set_master(pdev);

	/* pcim_iomap_regions 同时申请并映射三个 BAR，失败路径由 devres 自动回收。 */
	ret = pcim_iomap_regions(pdev, BIT(GPGPU_BAR_CTRL) |
				 BIT(GPGPU_BAR_VRAM) |
				 BIT(GPGPU_BAR_DOORBELL), KBUILD_MODNAME);
	if (ret)
		goto err_clear_master;
	bars = pcim_iomap_table(pdev);
	/* 表项按 BAR 编号索引；每个指针是内核虚拟 MMIO 地址，而非 PCI 物理地址。 */
	gdev->bar0 = bars[GPGPU_BAR_CTRL];
	gdev->bar2 = bars[GPGPU_BAR_VRAM];
	gdev->bar4 = bars[GPGPU_BAR_DOORBELL];
	if (!gdev->bar0 || !gdev->bar2 || !gdev->bar4) {
		ret = -ENODEV;
		goto err_clear_master;
	}

	ret = gpgpu_validate_device(gdev);
	if (ret)
		goto err_clear_master;
	/* allocator 在任何用户打开设备前建好，避免 ioctl 首次分配时才暴露半初始化状态。 */
	ret = gpgpu_bo_init(gdev);
	if (ret)
		goto err_clear_master;

	ret = gpgpu_irq_init(gdev);
	if (ret) {
		dev_err(&pdev->dev, "无法分配三路 MSI-X：%d\n", ret);
		goto err_bo;
	}

	/* IRQ 必须先注册：ring 自检提交后需要真实 MSI-X 或轮询路径来得到完成。 */
	ret = gpgpu_queue_init(gdev);
	if (ret)
		goto err_irq;

	/* IRQ 已就绪、ring 已启用，才允许后续打开 /dev/gpgpu0。 */
	WRITE_ONCE(gdev->state, GPGPU_STATE_ONLINE);
	ret = gpgpu_queue_probe_selftest(gdev);
	if (ret)
		goto err_queue;

	/* misc core 选一个空闲 minor，udev/Buildroot 据此创建 /dev/gpgpu0。 */
	gdev->miscdev.minor = MISC_DYNAMIC_MINOR;
	gdev->miscdev.name = "gpgpu0";
	gdev->miscdev.fops = &gpgpu_fops;
	gdev->miscdev.parent = &pdev->dev;
	ret = misc_register(&gdev->miscdev);
	if (ret) {
		dev_err(&pdev->dev, "无法注册 /dev/gpgpu0：%d\n", ret);
		goto err_queue;
	}
	ret = gpgpu_debugfs_init(gdev);
	if (ret && ret != -ENODEV)
		dev_warn(&pdev->dev, "无法创建 debugfs 观察节点：%d\n", ret);

	dev_info(&pdev->dev, "阶段 2 驱动已上线，/dev/gpgpu0 可用\n");
	return 0;

err_queue:
	/* 从这里向下是 probe 的反向清理路径，顺序与上面的获取顺序相反。 */
	WRITE_ONCE(gdev->state, GPGPU_STATE_DEAD);
	cancel_work_sync(&gdev->reset_work);
	gpgpu_queue_fini(gdev);
err_irq:
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
	gpgpu_irq_fini(gdev);
err_bo:
err_clear_master:
	pci_clear_master(pdev);
err_put:
	pci_set_drvdata(pdev, NULL);
	gpgpu_device_put(gdev);
	return ret;
}

/*
 * gpgpu_remove - PCI 解绑/热拔除路径。
 * 先隔离新用户，再结束异步活动，最后归还硬件/DMA 资源；
 * cancel_work_sync() 确保 reset worker 不会在资源释放后继续访问 gdev。
 */
static void gpgpu_remove(struct pci_dev *pdev)
{
	struct gpgpu_device *gdev = pci_get_drvdata(pdev);

	/* 先阻止新 open，再屏蔽和同步中断，最后释放设备可见的 DMA ring。 */
	mutex_lock(&gdev->lifecycle_lock);
	WRITE_ONCE(gdev->state, GPGPU_STATE_REMOVING);
	mutex_unlock(&gdev->lifecycle_lock);
	misc_deregister(&gdev->miscdev);
	/* 已打开 fd 不会被强行失效；它们持有的 gdev kref 会延后最终释放。 */
	gpgpu_debugfs_fini(gdev);
	cancel_work_sync(&gdev->reset_work);
	gpgpu_abort_all_jobs(gdev, -EIO);
	gpgpu_writel(gdev, GPGPU_REG_IRQ_ENABLE, 0);
	gpgpu_irq_fini(gdev);
	gpgpu_queue_fini(gdev);
	pci_clear_master(pdev);
	pci_set_drvdata(pdev, NULL);
	WRITE_ONCE(gdev->state, GPGPU_STATE_DEAD);
	gpgpu_device_put(gdev);
}

/*
 * PCI ID 表：PCI_DEVICE() 生成 vendor/device 匹配项，PCI core 枚举到
 * 1234:1337 时调用 probe。MODULE_DEVICE_TABLE() 把这张表导出到模块元数据，
 * 供 udev/modprobe 做自动加载匹配（当前教学 guest 仍用 insmod 手动加载）。
 */
static const struct pci_device_id gpgpu_pci_ids[] = {
	{ PCI_DEVICE(GPGPU_PCI_VENDOR_ID, GPGPU_PCI_DEVICE_ID) },
	{ }
};
MODULE_DEVICE_TABLE(pci, gpgpu_pci_ids);

static struct pci_driver gpgpu_pci_driver = {
	.name = "gpgpu",
	.id_table = gpgpu_pci_ids,
	.probe = gpgpu_probe,
	.remove = gpgpu_remove,
};
/* module_pci_driver() 宏生成 module_init/exit，向 PCI core 注册/注销本驱动。 */
module_pci_driver(gpgpu_pci_driver);

MODULE_DESCRIPTION("QEMU 教学 GPGPU PCI 驱动（阶段 2）");
MODULE_LICENSE("GPL");
