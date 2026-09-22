// SPDX-License-Identifier: GPL-2.0-only
/* 每个打开文件私有的 VRAM BO、handle 和 mmap token。 */
#include <linux/overflow.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/slab.h>

#include "gpgpu_drv.h"

#define GPGPU_VRAM_GUARD_BYTES (64 * 1024)

static void gpgpu_bo_release(struct kref *refcount)
{
	/* 最后一个引用消失时，才把 VRAM 区间和设备引用一起归还。 */
	struct gpgpu_bo *bo = container_of(refcount, struct gpgpu_bo, refcount);

	/* gen_pool 管理的是 BAR2 内的“地址区间”，并不分配普通系统 RAM。 */
	gen_pool_free(bo->gdev->vram_pool, bo->offset, bo->size);
	atomic64_dec(&bo->gdev->active_bos);
	atomic64_sub(bo->size, &bo->gdev->allocated_vram_bytes);
	gpgpu_device_put(bo->gdev);
	kfree(bo);
}

void gpgpu_bo_get(struct gpgpu_bo *bo)
{
	/* job、VMA 或 handle 查表临时使用 BO 时都必须先增加引用。 */
	kref_get(&bo->refcount);
}

void gpgpu_bo_put(struct gpgpu_bo *bo)
{
	/* 只有 kref 归零才会真正释放 VRAM 和 BO 结构体。 */
	kref_put(&bo->refcount, gpgpu_bo_release);
}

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
	usable = gdev->vram_size - GPGPU_VRAM_GUARD_BYTES;
	ret = gen_pool_add(gdev->vram_pool, GPGPU_VRAM_GUARD_BYTES, usable, -1);
	if (ret) {
		gen_pool_destroy(gdev->vram_pool);
		gdev->vram_pool = NULL;
	}
	return ret;
}

void gpgpu_bo_fini(struct gpgpu_device *gdev)
{
	if (gdev->vram_pool)
		gen_pool_destroy(gdev->vram_pool);
	gdev->vram_pool = NULL;
}

struct gpgpu_bo *gpgpu_bo_lookup(struct gpgpu_file *gfile, u32 handle)
{
	struct gpgpu_bo *bo;

	/* 查表期间锁住 xarray，并把临时引用带出锁的保护范围。 */
	mutex_lock(&gfile->object_lock);
	bo = xa_load(&gfile->bos, handle);
	if (bo)
		gpgpu_bo_get(bo);
	mutex_unlock(&gfile->object_lock);
	return bo;
}

int gpgpu_bo_create(struct gpgpu_file *gfile, u64 bytes,
			     u32 *handle, u64 *mmap_offset)
{
	struct gpgpu_bo *bo;
	unsigned long offset;
	int id, token, ret;

	/* UAPI 只接受页对齐大小，避免 mmap 和 VRAM allocator 出现半页边界。 */
	if (!bytes || bytes > U32_MAX || !IS_ALIGNED(bytes, PAGE_SIZE))
		return -EINVAL;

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

	/* handle 和 mmap token 都是当前 file 私有的不透明 capability。 */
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

	*handle = id;
	*mmap_offset = (u64)token << PAGE_SHIFT;
	return 0;

err_free_token:
	ida_free(&gfile->mmap_ids, token);
err_free_handle:
	ida_free(&gfile->handles, id);
err_unlock_put:
	mutex_unlock(&gfile->object_lock);
	gpgpu_bo_put(bo);
	return ret;
}

int gpgpu_bo_destroy(struct gpgpu_file *gfile, u32 handle)
{
	struct gpgpu_bo *bo;

	/* 从 capability 表摘除后，旧 handle 立即失效；job/VMA 引用仍然有效。 */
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

static void gpgpu_vma_open(struct vm_area_struct *vma)
{
	/* 每个 VMA 都持有一份 BO 引用，防止用户还在访问时 BO 被释放。 */
	/* fork 或 VMA 拆分都可能调用 open，因此每个实际 VMA 都独立持有 BO。 */
	gpgpu_bo_get(vma->vm_private_data);
}

static void gpgpu_vma_close(struct vm_area_struct *vma)
{
	/* VMA 消失时释放 gpgpu_vma_open 建立的引用。 */
	gpgpu_bo_put(vma->vm_private_data);
}

static const struct vm_operations_struct gpgpu_vm_ops = {
	.open = gpgpu_vma_open,
	.close = gpgpu_vma_close,
};

int gpgpu_bo_mmap(struct gpgpu_file *gfile, struct vm_area_struct *vma)
{
	struct gpgpu_bo *bo;
	u64 length = vma->vm_end - vma->vm_start;
	phys_addr_t phys;
	int ret;

	/* vm_pgoff 不是物理页号，而是用户拿到的 file-private mmap token。 */
	if (!vma->vm_pgoff || vma->vm_pgoff > U32_MAX)
		return -EINVAL;
	mutex_lock(&gfile->object_lock);
	bo = xa_load(&gfile->mmap_tokens, vma->vm_pgoff);
	if (bo)
		gpgpu_bo_get(bo);
	mutex_unlock(&gfile->object_lock);
	if (!bo)
		return -ENOENT;
	if (!length || length > bo->size) {
		ret = -EINVAL;
		goto out_put;
	}
	if (check_add_overflow(pci_resource_start(gfile->gdev->pdev, GPGPU_BAR_VRAM),
			       bo->offset, &phys)) {
		ret = -EOVERFLOW;
		goto out_put;
	}

	vma->vm_ops = &gpgpu_vm_ops;
	vma->vm_private_data = bo;
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	/* 禁止 mremap 扩张、core dump 和普通匿名页语义；这是设备 MMIO 映射。 */
	vm_flags_set(vma, VM_IO | VM_DONTEXPAND | VM_DONTDUMP);
	/* BAR2 物理页号加 BO 相对页偏移后，直接映射到用户 VMA；无需复制数据。 */
	ret = remap_pfn_range(vma, vma->vm_start, phys >> PAGE_SHIFT,
			      length, vma->vm_page_prot);
	if (ret)
		goto out_put;
	gpgpu_vma_open(vma);
	gpgpu_bo_put(bo); /* 查表得到的临时引用。 */
	return 0;

out_put:
	gpgpu_bo_put(bo);
	return ret;
}

void gpgpu_bo_close_file(struct gpgpu_file *gfile)
{
	unsigned long index;
	struct gpgpu_bo *bo;

	/* release 路径清除两个 capability 表，但不越过 job/VMA 的剩余引用。 */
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
