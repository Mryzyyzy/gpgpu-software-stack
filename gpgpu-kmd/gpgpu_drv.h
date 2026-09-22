/* SPDX-License-Identifier: GPL-2.0-only */
/* 内部驱动接口：将设备生命周期、命令 ring 与 IRQ 状态集中在这里。 */
#ifndef _GPGPU_DRV_H_
#define _GPGPU_DRV_H_

#include <linux/atomic.h>
#include <linux/completion.h>
#include <linux/dma-mapping.h>
#include <linux/genalloc.h>
#include <linux/idr.h>
#include <linux/kref.h>
#include <linux/list.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/pci.h>
#include <linux/scatterlist.h>
#include <linux/wait.h>
#include <linux/workqueue.h>
#include <linux/xarray.h>

#include "gpgpu_hw.h"
#include "include/uapi/linux/gpgpu.h"

enum gpgpu_state {
	GPGPU_STATE_PROBING,
	GPGPU_STATE_ONLINE,
	GPGPU_STATE_RESETTING,
	GPGPU_STATE_REMOVING,
	GPGPU_STATE_DEAD,
};

/* CPU 和设备共同访问的一致性内存 ring。head 由设备推进，tail 由驱动推进。 */
struct gpgpu_ring {
	struct gpgpu_command_desc *cpu;
	dma_addr_t dma;
	u32 entries;
	u32 mask;
	u32 head_shadow;
	u32 tail_shadow;
	u64 next_seqno;
	u64 completed_seqno;
	struct mutex lock;
	struct completion irq_completion;
	wait_queue_head_t space_wq;
};

struct gpgpu_bo {
	struct kref refcount;
	struct gpgpu_device *gdev;
	u64 offset;
	u64 size;
	u32 handle;
	u32 mmap_id;
};

struct gpgpu_file {
	struct gpgpu_device *gdev;
	struct mutex object_lock;
	struct xarray bos;
	struct xarray mmap_tokens;
	struct ida handles;
	struct ida mmap_ids;
	struct xarray jobs;
	struct ida job_ids;
	struct list_head completed_jobs;
	wait_queue_head_t job_wq;
	/* close 开始后不再接受新提交，但已发布 job 仍可被 reset 路径收尾。 */
	bool closing;
};

enum gpgpu_job_type { GPGPU_JOB_DMA, GPGPU_JOB_COMPUTE };

struct gpgpu_job {
	struct list_head pending_node;
	struct list_head completed_node;
	struct gpgpu_device *gdev;
	struct gpgpu_file *gfile;
	struct gpgpu_bo *bo;
	struct gpgpu_bo *args_bo;
	/* 每个绑定的参数地址在 job 生命周期内都要持有对应 BO。 */
	struct gpgpu_bo *bound_bos[8];
	struct page **pages;
	struct sg_table sgt;
	unsigned int npages;
	u64 bo_offset;
	u64 bytes;
	/* COMPUTE 参数 BO 的相对位置和固定 ABI 参数块长度。 */
	u64 args_offset;
	u32 args_size;
	u64 job_id;
	/* 首/末 descriptor 序号和发布时间用于可观测性，不暴露给用户 ABI。 */
	u64 first_seqno;
	u64 terminal_seqno;
	u64 submitted_at_ns;
	u64 reset_generation;
	u32 descriptor_count;
	s32 status;
	enum gpgpu_job_type type;
	enum dma_data_direction direction;
	bool sgt_ready;
	bool mapped;
	bool dirty;
};

struct gpgpu_device {
	struct kref refcount;
	struct pci_dev *pdev;
	void __iomem *bar0;
	void __iomem *bar2;
	void __iomem *bar4;

	struct miscdevice miscdev;
	struct mutex lifecycle_lock;
	/* submit 与 reset 互斥，保证 reset 不会重配仍在发布的 ring。 */
	struct mutex submit_lock;
	enum gpgpu_state state;
	struct completion reset_done;
	u64 reset_generation;
	s32 reset_status;
	int reset_result;
	struct gpgpu_ring ring;

	/* 顶半部 ACK 后写入原因，线程化处理函数统一消费。 */
	atomic_t pending_irq_bits;
	int irq_vectors;
	/* error vector 只调度它；真正的 reset 在可睡眠的 workqueue 上完成。 */
	struct work_struct reset_work;
	struct gen_pool *vram_pool;
	u64 vram_size;
	struct mutex pending_lock;
	struct list_head pending_jobs;
	/* debugfs 只读取这些原子快照，绝不参与正常提交或恢复逻辑。 */
	atomic64_t submitted_jobs;
	atomic64_t completed_jobs;
	atomic64_t failed_jobs;
	atomic64_t dma_bytes;
	atomic64_t dma_segments;
	atomic64_t descriptors;
	atomic64_t doorbells;
	atomic64_t interrupts;
	atomic64_t ring_waits;
	atomic64_t reset_count;
	atomic64_t error_count;
	atomic64_t active_bos;
	atomic64_t allocated_vram_bytes;
	atomic64_t pending_job_count;
	atomic_t last_error;
	struct dentry *debugfs_root;
};

static inline u32 gpgpu_readl(struct gpgpu_device *gdev, u32 offset)
{
	return readl(gdev->bar0 + offset);
}

static inline void gpgpu_writel(struct gpgpu_device *gdev, u32 offset,
				 u32 value)
{
	writel(value, gdev->bar0 + offset);
}

int gpgpu_queue_init(struct gpgpu_device *gdev);
void gpgpu_queue_fini(struct gpgpu_device *gdev);
int gpgpu_queue_reset(struct gpgpu_device *gdev);
void gpgpu_queue_handle_irq(struct gpgpu_device *gdev);
int gpgpu_queue_probe_selftest(struct gpgpu_device *gdev);
int gpgpu_queue_submit_dma_job(struct gpgpu_job *job);
int gpgpu_queue_submit_compute_job(struct gpgpu_job *job, const u16 grid[3],
				   const u16 block[3], u32 max_cycles);

int gpgpu_irq_init(struct gpgpu_device *gdev);
void gpgpu_irq_fini(struct gpgpu_device *gdev);
void gpgpu_device_get(struct gpgpu_device *gdev);
void gpgpu_device_put(struct gpgpu_device *gdev);
void gpgpu_schedule_reset(struct gpgpu_device *gdev, s32 status);
int gpgpu_device_reset(struct gpgpu_device *gdev, s32 status, u64 *generation);

int gpgpu_bo_init(struct gpgpu_device *gdev);
void gpgpu_bo_fini(struct gpgpu_device *gdev);
void gpgpu_bo_get(struct gpgpu_bo *bo);
void gpgpu_bo_put(struct gpgpu_bo *bo);
int gpgpu_bo_create(struct gpgpu_file *gfile, u64 bytes,
			     u32 *handle, u64 *mmap_offset);
int gpgpu_bo_destroy(struct gpgpu_file *gfile, u32 handle);
struct gpgpu_bo *gpgpu_bo_lookup(struct gpgpu_file *gfile, u32 handle);
void gpgpu_bo_close_file(struct gpgpu_file *gfile);
int gpgpu_bo_mmap(struct gpgpu_file *gfile, struct vm_area_struct *vma);

int gpgpu_dma_submit(struct gpgpu_file *gfile, u32 direction, u32 handle,
		     u64 bo_offset, u64 user_ptr, u64 bytes, u64 *job_id);
void gpgpu_dma_complete(struct gpgpu_device *gdev);
void gpgpu_abort_all_jobs(struct gpgpu_device *gdev, s32 status);
int gpgpu_compute_submit(struct gpgpu_file *gfile, u32 kernel_handle,
			u32 args_handle, u64 kernel_offset, u64 args_offset,
			u32 args_size, const u16 grid[3], const u16 block[3],
			u32 max_cycles, u32 address_arg_mask,
			const struct gpgpu_ioctl_arg_binding bindings[8], u64 *job_id);
int gpgpu_job_wait(struct gpgpu_file *gfile, u64 job_id, s64 timeout_ns,
		    s32 *status, u64 *terminal_seqno);
int gpgpu_job_reap(struct gpgpu_file *gfile, u64 *job_id, s32 *status,
		    u64 *terminal_seqno);
void gpgpu_job_complete(struct gpgpu_device *gdev);
int gpgpu_job_register(struct gpgpu_job *job);
void gpgpu_job_discard(struct gpgpu_job *job);
bool gpgpu_file_jobs_done(struct gpgpu_file *gfile);

int gpgpu_debugfs_init(struct gpgpu_device *gdev);
void gpgpu_debugfs_fini(struct gpgpu_device *gdev);

#endif /* _GPGPU_DRV_H_ */
