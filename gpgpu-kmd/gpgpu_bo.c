// SPDX-License-Identifier: GPL-2.0-only
/*
 * 阶段 2 的 BO 代表 BAR2 显存窗口里的一段连续区间。
 * BO_CREATE 分配区间，返回 ioctl 用的 handle 和 mmap 用的 token。
 * gpgpu_bo_mmap() 用 token 查到 BO，再把它对应的 BAR2 页映射到进程。
 * 句柄、token、用户映射和在途任务分别持有引用，最后一份归还后释放区间。
 */
#include <linux/overflow.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "gpgpu_drv.h"

#define GPGPU_VRAM_GUARD_BYTES (64 * 1024)

/*
 * gpgpu_bo_release - BO 的 kref 归零回调。
 * handle、mmap token、VMA、在途 job 都放手后，才把 VRAM 区间还给 gen_pool，
 * 并归还 BO 持有的设备引用。
 */
static void gpgpu_bo_release(struct kref *refcount)
{
	/* 最后一个引用消失时，才把 VRAM 区间和设备引用一起归还。 */
	struct gpgpu_bo *bo = container_of(refcount, struct gpgpu_bo, refcount);

	/* offset 是相对于 VRAM 起点的字节偏移。把这段区间归还给设备的分配池。 */
	gen_pool_free(bo->gdev->vram_pool, bo->offset, bo->size);
	atomic64_dec(&bo->gdev->active_bos);
	atomic64_sub(bo->size, &bo->gdev->allocated_vram_bytes);
	/* BO 使用期间持有设备引用，保证分配池至少活到区间归还为止。 */
	gpgpu_device_put(bo->gdev);
	kfree(bo);
}

/* gpgpu_bo_get - 增加一份 BO 引用；调用者必须已有有效引用。 */
void gpgpu_bo_get(struct gpgpu_bo *bo)
{
	/* job、VMA 或 handle 查表临时使用 BO 时都必须先增加引用。 */
	kref_get(&bo->refcount);
}

/* gpgpu_bo_put - 归还一份 BO 引用，计数归零时回收 VRAM 区间。 */
void gpgpu_bo_put(struct gpgpu_bo *bo)
{
	/* 只有 kref 归零才会真正释放 VRAM 和 BO 结构体。 */
	kref_put(&bo->refcount, gpgpu_bo_release);
}

/*
 * gpgpu_bo_init - 建立设备级 VRAM 区间分配池。
 * gen_pool_create(PAGE_SHIFT, -1)：按 4 KiB 粒度管理区间，nid=-1 交给内核选
 * NUMA 节点；gen_pool_add() 把 [64 KiB, vram_size) 作为一个 chunk 加入池。
 * gen_pool 管理的是“VRAM 偏移”这组数字，不是 CPU 指针或物理页。
 */
int gpgpu_bo_init(struct gpgpu_device *gdev)
{
	u64 usable;
	int ret;

	/* 低 64 KiB 留给设备自检和保留语义，用户 BO 从后面开始分配。 */
	if (gdev->vram_size <= GPGPU_VRAM_GUARD_BYTES)
		return -EINVAL;

	/* PAGE_SHIFT 令 allocator 的最小粒度为页，和 mmap 的最小粒度保持一致。 */
	gdev->vram_pool = gen_pool_create(PAGE_SHIFT, -1);
	if (!gdev->vram_pool)
		return -ENOMEM;
	/* 池里的区间从显存偏移 64 KiB 开始，单位为字节。 */
	usable = gdev->vram_size - GPGPU_VRAM_GUARD_BYTES;
	ret = gen_pool_add(gdev->vram_pool, GPGPU_VRAM_GUARD_BYTES, usable, -1);
	if (ret) {
		gen_pool_destroy(gdev->vram_pool);
		gdev->vram_pool = NULL;
	}
	return ret;
}

/* gpgpu_bo_fini - 销毁 VRAM 池；只应在设备对象最终释放时调用。 */
void gpgpu_bo_fini(struct gpgpu_device *gdev)
{
	/* 设备对象最终释放时回收整个池，此时各 BO 已归还自己的区间。 */
	if (gdev->vram_pool)
		gen_pool_destroy(gdev->vram_pool);
	gdev->vram_pool = NULL;
}

/*
 * gpgpu_bo_lookup - 按 handle 在当前 file 的 BO 表中查找并取引用。
 * xa_load() 是 XArray 的按整数下标取值接口；查到后立刻 gpgpu_bo_get()，
 * 避免解锁后被并发的 BO_DESTROY 释放。调用者用完必须 gpgpu_bo_put()。
 */
struct gpgpu_bo *gpgpu_bo_lookup(struct gpgpu_file *gfile, u32 handle)
{
	struct gpgpu_bo *bo;

	/* 在当前打开实例的 handle 表中查找，并在解锁前取引用。 */
	/* 返回的引用由调用者负责归还，避免它在使用期间被 BO_DESTROY 释放。 */
	mutex_lock(&gfile->object_lock);
	bo = xa_load(&gfile->bos, handle);
	if (bo)
		gpgpu_bo_get(bo);
	mutex_unlock(&gfile->object_lock);
	return bo;
}

/*
 * gpgpu_bo_create - 分配一块 BO，并建立 handle 和 mmap token 两条索引。
 * bos[handle] 供提交/销毁等 ioctl 使用，mmap_tokens[token] 供 mmap 使用。
 * 关键 API：gen_pool_alloc_algo(..., gen_pool_best_fit, ...) 从 VRAM 池中找
 * 最贴合请求的空洞；ida_alloc_min() 从 1 开始发整数编号；xa_store() 把编号
 * 映射到 BO 指针；kref_init()/gpgpu_bo_get() 为两张表各建立一份引用。
 */
int gpgpu_bo_create(struct gpgpu_file *gfile, u64 bytes,
			     u32 *handle, u64 *mmap_offset)
{
	struct gpgpu_bo *bo;
	unsigned long offset;
	int id, token, ret;

	/* UAPI 只接受页对齐大小，避免 mmap 和 VRAM allocator 出现半页边界。 */
	if (!bytes || bytes > U32_MAX || !IS_ALIGNED(bytes, PAGE_SIZE))
		return -EINVAL;

	/* 先分配内核里的 BO 元数据，再为该 BO 预留一段显存地址。 */
	bo = kzalloc_obj(*bo, GFP_KERNEL);
	if (!bo)
		return -ENOMEM;
	/* best-fit 尽量填补小空洞，降低反复创建/销毁 BO 后的碎片。 */
	offset = gen_pool_alloc_algo(gfile->gdev->vram_pool, bytes,
				    gen_pool_best_fit, NULL);
	if (!offset) {
		kfree(bo);
		return -ENOSPC;
	}

	kref_init(&bo->refcount);
	bo->gdev = gfile->gdev;
	gpgpu_device_get(bo->gdev);
	bo->offset = offset;
	bo->size = bytes;
	atomic64_inc(&gfile->gdev->active_bos);
	atomic64_add(bytes, &gfile->gdev->allocated_vram_bytes);

	/* 在两张独立的编号表中从 1 起分配，0 保留为无效值。 */
	mutex_lock(&gfile->object_lock);
	id = ida_alloc_min(&gfile->handles, 1, GFP_KERNEL);
	if (id < 0) {
		ret = id;
		goto err_unlock_put;
	}
	token = ida_alloc_min(&gfile->mmap_ids, 1, GFP_KERNEL);
	if (token < 0) {
		ret = token;
		goto err_free_handle;
	}
	bo->handle = id;
	bo->mmap_id = token;
	/* 新 BO 初始 kref=1 属于 handle；下面额外加一份给 mmap token。 */
	ret = xa_err(xa_store(&gfile->bos, id, bo, GFP_KERNEL));
	if (ret)
		goto err_free_token;
	gpgpu_bo_get(bo); /* mmap token 自己持有一个引用。 */
	ret = xa_err(xa_store(&gfile->mmap_tokens, token, bo, GFP_KERNEL));
	if (ret) {
		gpgpu_bo_put(bo);
		xa_erase(&gfile->bos, id);
		goto err_free_token;
	}
	mutex_unlock(&gfile->object_lock);

	/*
	 * mmap() 的最后一个参数以字节为单位，所以把 token 左移 PAGE_SHIFT。
	 * 例如 4 KiB 页下，token=1 返回 0x1000。内核会将它转回 vm_pgoff=1。
	 */
	*handle = id;
	*mmap_offset = (u64)token << PAGE_SHIFT;
	return 0;

err_free_token:
	/* 失败时按取得资源的逆序回收，最后 put BO 以归还显存区间。 */
	ida_free(&gfile->mmap_ids, token);
err_free_handle:
	ida_free(&gfile->handles, id);
err_unlock_put:
	mutex_unlock(&gfile->object_lock);
	gpgpu_bo_put(bo);
	return ret;
}

/*
 * gpgpu_bo_destroy - 撤销 BO 的 handle 和 mmap token。
 * xa_erase() 返回被删除的表项（取消映射），随后 ida_free() 归还编号。
 * 这里只放掉两张表各自的引用；VMA/在途 job 仍持有引用时 BO 继续存活。
 */
int gpgpu_bo_destroy(struct gpgpu_file *gfile, u32 handle)
{
	struct gpgpu_bo *bo;

	/* 一次撤销两张表里的入口。已有任务和用户映射继续持有自己的 BO 引用。 */
	mutex_lock(&gfile->object_lock);
	bo = xa_erase(&gfile->bos, handle);
	if (!bo) {
		mutex_unlock(&gfile->object_lock);
		return -ENOENT;
	}
	xa_erase(&gfile->mmap_tokens, bo->mmap_id);
	ida_free(&gfile->handles, handle);
	ida_free(&gfile->mmap_ids, bo->mmap_id);
	mutex_unlock(&gfile->object_lock);

	/* 先后释放 handle 和 token 两个引用；VMA/job 若存在仍会保住 BO。 */
	gpgpu_bo_put(bo);
	gpgpu_bo_put(bo);
	return 0;
}

/*
 * gpgpu_vma_open - VMA 打开/复制回调。
 * 首次 mmap 和 fork/VMA 拆分都会走到这里，每份 VMA 各取一份 BO 引用。
 */
static void gpgpu_vma_open(struct vm_area_struct *vma)
{
	/*
	 * 首次 mmap 成功时驱动主动调用一次。fork 或 VMA 拆分时内核也可能
	 * 调用这个回调，使产生的新 VMA 拥有自己的 BO 引用。
	 */
	gpgpu_bo_get(vma->vm_private_data);
}

/* gpgpu_vma_close - VMA 销毁回调，归还该映射持有的 BO 引用。 */
static void gpgpu_vma_close(struct vm_area_struct *vma)
{
	/* munmap() 或进程退出销毁 VMA 时，归还这段映射持有的引用。 */
	gpgpu_bo_put(vma->vm_private_data);
}

static const struct vm_operations_struct gpgpu_vm_ops = {
	.open = gpgpu_vma_open,
	.close = gpgpu_vma_close,
};

/*
 * gpgpu_bo_mmap - 把一块 BO 对应的 BAR2 页映射进用户 VMA。
 * 用户传入的 mmap_offset 被内核换算成 vma->vm_pgoff，本驱动把它当 token 用，
 * 不是物理页号。关键 API：pci_resource_start() 取 BAR2 物理基址；
 * remap_pfn_range() 把物理页号映射到用户地址；pgprot_writecombine() 设置
 * write-combine 属性；vm_flags_set() 标记 VM_IO/VM_DONTEXPAND/VM_DONTDUMP。
 */
int gpgpu_bo_mmap(struct gpgpu_file *gfile, struct vm_area_struct *vma)
{
	struct gpgpu_bo *bo;
	u64 length = vma->vm_end - vma->vm_start;
	phys_addr_t phys;
	int ret;

	/* 第一步，用 token 查找本次打开实例的 BO。token 0 和超出 u32 的值无效。 */
	if (!vma->vm_pgoff || vma->vm_pgoff > U32_MAX)
		return -EINVAL;
	mutex_lock(&gfile->object_lock);
	bo = xa_load(&gfile->mmap_tokens, vma->vm_pgoff);
	/* 持锁取临时引用，确保解锁之后仍可使用 BO。 */
	if (bo)
		gpgpu_bo_get(bo);
	mutex_unlock(&gfile->object_lock);
	if (!bo)
		return -ENOENT;
	/* 映射从 BO 的第 0 字节开始，长度可以是整个 BO 或它的前缀。 */
	if (!length || length > bo->size) {
		ret = -EINVAL;
		goto out_put;
	}
	/*
	 * 第二步，算出要映射的 Guest 物理地址。pci_resource_start() 返回 BAR2
	 * 窗口基址，再加上 BO 在显存内的 byte offset，得到该 BO 的物理起点。
	 */
	if (check_add_overflow(pci_resource_start(gfile->gdev->pdev, GPGPU_BAR_VRAM),
			       bo->offset, &phys)) {
		ret = -EOVERFLOW;
		goto out_put;
	}

	/* 将 BO 交给 VMA 的 open/close 回调，用于管理用户映射持有的引用。 */
	vma->vm_ops = &gpgpu_vm_ops;
	vma->vm_private_data = bo;
	/* 为显存页请求 write-combine 属性，使连续 CPU 写入有机会被合并。 */
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	/* 标记为设备 I/O 映射，禁止扩展，并从 core dump 排除。 */
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	/*
	 * 第三步，建立用户虚拟页到 BAR2 物理页的映射。phys >> PAGE_SHIFT
	 * 把字节地址转成 remap_pfn_range() 所需的物理页号（PFN）。
	 * 之后用户读取 mmap() 返回的指针时，CPU 按页表访问对应的 BAR2 页。
	 */
	ret = remap_pfn_range(vma, vma->vm_start, phys >> PAGE_SHIFT,
			      length, vma->vm_page_prot);
	if (ret)
		goto out_put;
	/* 成功后给 VMA 单独取一份引用，再归还查表时持有的临时引用。 */
	gpgpu_vma_open(vma);
	gpgpu_bo_put(bo);
	return 0;

out_put:
	/* 映射未完成，此时只需归还查表时的临时引用。 */
	gpgpu_bo_put(bo);
	return ret;
}

/*
 * gpgpu_bo_close_file - file 释放时清空 BO/token 两张表。
 * xa_for_each() 遍历 XArray；删除当前项后它会从下一个下标继续，因此可在循环内
 * xa_erase()。每删一项归还该表持有的 BO 引用，最后销毁 IDA 和 XArray 本身。
 */
void gpgpu_bo_close_file(struct gpgpu_file *gfile)
{
	unsigned long index;
	struct gpgpu_bo *bo;

	/* 文件 release 时清空两张表，各表中的条目分别归还自己持有的引用。 */
	mutex_lock(&gfile->object_lock);
	xa_for_each(&gfile->bos, index, bo) {
		xa_erase(&gfile->bos, index);
		gpgpu_bo_put(bo);
	}
	xa_for_each(&gfile->mmap_tokens, index, bo) {
		xa_erase(&gfile->mmap_tokens, index);
		gpgpu_bo_put(bo);
	}
	ida_destroy(&gfile->handles);
	ida_destroy(&gfile->mmap_ids);
	mutex_unlock(&gfile->object_lock);
	xa_destroy(&gfile->bos);
	xa_destroy(&gfile->mmap_tokens);
}
