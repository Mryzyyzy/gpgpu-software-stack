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

/*
 * 对象总览（详见 docs/01-学习指南/.../13-阶段2-KMD架构与函数调用详解.md 第 2 节）：
 *
 *   gpgpu_device  一台 PCI 设备：BAR、ring、VRAM 池、IRQ、复位状态和统计；
 *   gpgpu_file    一次独立 open：本 fd 私有的 BO/token/job 表和完成 FIFO；
 *   gpgpu_bo      BAR2 内一段 VRAM 区间：offset/size + kref；
 *   gpgpu_job     一笔异步请求：资源、首尾 seqno、status 和两个链表节点。
 *
 * 锁顺序（同时持有多把锁时按此顺序，避免死锁）：
 *   lifecycle_lock -> submit_lock -> ring.lock -> pending_lock -> object_lock
 * 其中 object_lock 是每个 file 独立的，持有时不应等待硬件完成。
 * IRQ 顶半部不得获取 mutex，复杂工作放到线程化下半部。
 */

enum gpgpu_state {
	GPGPU_STATE_PROBING,  /* probe 尚未完成，不能 open 或提交。 */
	GPGPU_STATE_ONLINE,   /* BAR、IRQ、ring 都已就绪，允许用户请求。 */
	GPGPU_STATE_RESETTING,/* 错误恢复中；submit 被拒绝，旧 job 将转为终态。 */
	GPGPU_STATE_REMOVING, /* PCI remove 已开始，阻止新的硬件访问。 */
	GPGPU_STATE_DEAD,     /* 硬件资源已撤销，只等待 kref 归零。 */
};

/* CPU 和设备共同访问的一致性内存 ring。head 由设备推进，tail 由驱动推进。 */
struct gpgpu_ring {
	struct gpgpu_command_desc *cpu; /* CPU 虚拟地址：内核在此填写 descriptor。 */
	dma_addr_t dma;                 /* DMA 地址：写入硬件 QUEUE_BASE，设备从此取 descriptor。 */
	u32 entries;                    /* 固定槽位数，必须为 2 的幂。 */
	u32 mask;                       /* entries - 1；把单调计数器映射到环形数组下标。 */
	u32 head_shadow;                /* 从硬件 HEAD 镜像的消费者计数器。 */
	u32 tail_shadow;                /* 驱动已发布的生产者计数器。 */
	u64 next_seqno;                 /* 下一个 descriptor 的单调完成序号。 */
	u64 completed_seqno;            /* 从硬件读回的最近完成序号。 */
	struct mutex lock;              /* 保护 ring 内容及 head/tail/seqno 软件影子。 */
	struct completion irq_completion; /* IRQ 到达时唤醒短等待者。 */
	wait_queue_head_t space_wq;    /* ring 满时，submit 在此等待设备推进 HEAD。 */
};

/* BO 是 BAR2 VRAM 中的一段受控区间，不把绝对 VRAM 地址暴露给用户态。 */
struct gpgpu_bo {
	struct kref refcount;           /* handle、mmap VMA、在途 job 分别持有引用。 */
	struct gpgpu_device *gdev;      /* 持有设备引用，防止 remove 后 BO 访问悬空设备。 */
	u64 offset;                     /* 相对 BAR2 起点的 VRAM 偏移。 */
	u64 size;                       /* 页对齐大小。 */
	u32 handle;                     /* 当前 file 的私有 capability。 */
	u32 mmap_id;                    /* 当前 file 的私有 mmap token。 */
};

/* 一个 open("/dev/gpgpu0") 对应一个 gpgpu_file，也就是用户对象隔离边界。 */
struct gpgpu_file {
	struct gpgpu_device *gdev;      /* open 时取得、release 时归还的设备引用。 */
	struct mutex object_lock;       /* 同时保护 BO/token/job 表及完成 FIFO。 */
	struct xarray bos;              /* handle -> BO；不能跨 file 查询。 */
	struct xarray mmap_tokens;      /* mmap token -> BO；防止把 vm_pgoff 当物理地址。 */
	struct ida handles;             /* 分配稠密、小范围的 BO handle。 */
	struct ida mmap_ids;            /* 分配只在当前 file 有意义的 mmap token。 */
	struct xarray jobs;             /* job ID -> 尚可 WAIT 的 job。 */
	struct ida job_ids;             /* job ID 分配器；REAP 后 ID 可以复用。 */
	struct list_head completed_jobs;/* 已终态、等待用户 REAP 的 FIFO。 */
	wait_queue_head_t job_wq;      /* poll/WAIT 等待某个 job 进入终态。 */
	/* close 开始后不再接受新提交，但已发布 job 仍可被 reset 路径收尾。 */
	bool closing;
};

enum gpgpu_job_type { GPGPU_JOB_DMA, GPGPU_JOB_COMPUTE };

/* job 连接用户请求和硬件 descriptor；它活到 REAP、reset 或 release 的清理时刻。 */
struct gpgpu_job {
	struct list_head pending_node;  /* 挂在设备 pending_jobs，按 terminal_seqno 判断完成。 */
	struct list_head completed_node;/* 挂在所属 file 的 completed_jobs，供 REAP 取走。 */
	struct gpgpu_device *gdev;      /* 设备级统计、ring 和 pending 队列的归属。 */
	struct gpgpu_file *gfile;       /* job ID 与完成 FIFO 的归属，决定进程隔离。 */
	struct gpgpu_bo *bo;            /* DMA 的目标 BO，或 COMPUTE 的 kernel BO。 */
	struct gpgpu_bo *args_bo;       /* COMPUTE 的参数块 BO；无参数时为 NULL。 */
	/* 每个绑定的参数地址在 job 生命周期内都要持有对应 BO。 */
	struct gpgpu_bo *bound_bos[8];
	struct page **pages;            /* DMA job 短期 pin 的用户页数组。 */
	struct sg_table sgt;            /* 用户页经 DMA/IOMMU 映射后的 scatter-gather 表。 */
	unsigned int npages;            /* pages 数量；不等于 DMA segment 数量。 */
	u64 bo_offset;                  /* BO 内此次 DMA 的起始偏移。 */
	u64 bytes;                      /* 用户可观察的数据长度，不包括页首对齐填充。 */
	/* COMPUTE 参数 BO 的相对位置和固定 ABI 参数块长度。 */
	u64 args_offset;
	u32 args_size;
	u64 job_id;                     /* 仅对所属 file 有意义的不透明异步请求编号。 */
	/* 首/末 descriptor 序号和发布时间用于可观测性，不暴露给用户 ABI。 */
	u64 first_seqno;
	u64 terminal_seqno;
	u64 submitted_at_ns;
	u64 reset_generation;
	u32 descriptor_count;           /* 本 job 写入 ring 的 descriptor 数量。 */
	s32 status;                     /* 0 成功，负 errno 表示 reset、DMA 或验证失败。 */
	enum gpgpu_job_type type;       /* 决定 descriptor 类型与资源释放方式。 */
	enum dma_data_direction direction; /* 给 DMA API 的传输方向。 */
	bool sgt_ready;                 /* sg_alloc_table_from_pages() 是否成功，决定能否 free。 */
	bool mapped;                    /* dma_map_sgtable() 是否成功，决定能否 unmap。 */
	bool dirty;                     /* D2H 后用户页被设备写过，unpin 时需标记脏页。 */
};

struct gpgpu_device {
	struct kref refcount;           /* PCI remove 与最后一个 fd release 都会 put。 */
	struct pci_dev *pdev;           /* PCI core 对本设备的对象。 */
	void __iomem *bar0;             /* 寄存器和 MSI-X table 所在的控制 BAR。 */
	void __iomem *bar2;             /* 映射到 CPU 的模拟 VRAM BAR。 */
	void __iomem *bar4;             /* 写 tail doorbell 的 BAR。 */

	struct miscdevice miscdev;      /* 提供 /dev/gpgpu0 和 file_operations。 */
	struct mutex lifecycle_lock;    /* 串行化 ONLINE/RESETTING/REMOVING 状态转换。 */
	/* submit 与 reset 互斥，保证 reset 不会重配仍在发布的 ring。 */
	struct mutex submit_lock;
	enum gpgpu_state state;
	struct completion reset_done;   /* 多个 reset 请求可等待同一轮恢复结果。 */
	u64 reset_generation;           /* 每次实际 reset 加一，供 UAPI 观测设备历次重建。 */
	s32 reset_status;               /* 触发本次 reset 的原始 errno。 */
	int reset_result;               /* queue 重建最终结果。 */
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

/* gpgpu_readl - 读 BAR0 中一个 32 位寄存器；offset 是 BAR0 内字节偏移。 */
static inline u32 gpgpu_readl(struct gpgpu_device *gdev, u32 offset)
{
	/* readl() 表达这是 __iomem MMIO，并提供架构要求的访问顺序。 */
	return readl(gdev->bar0 + offset);
}

/* gpgpu_writel - 向 BAR0 中一个 32 位寄存器写入 value。 */
static inline void gpgpu_writel(struct gpgpu_device *gdev, u32 offset,
				 u32 value)
{
	/* writel() 不是普通内存赋值；它会生成一次对 PCIe BAR0 的寄存器写。 */
	writel(value, gdev->bar0 + offset);
}

/* ---- queue：coherent ring、描述符发布和完成进度 ---- */
int gpgpu_queue_init(struct gpgpu_device *gdev);
void gpgpu_queue_fini(struct gpgpu_device *gdev);
int gpgpu_queue_reset(struct gpgpu_device *gdev);
void gpgpu_queue_handle_irq(struct gpgpu_device *gdev);
int gpgpu_queue_probe_selftest(struct gpgpu_device *gdev);
int gpgpu_queue_submit_dma_job(struct gpgpu_job *job);
int gpgpu_queue_submit_compute_job(struct gpgpu_job *job, const u16 grid[3],
				   const u16 block[3], u32 max_cycles);

/* ---- irq：三路 MSI-X 的注册、释放与复位调度 ---- */
int gpgpu_irq_init(struct gpgpu_device *gdev);
void gpgpu_irq_fini(struct gpgpu_device *gdev);
void gpgpu_device_get(struct gpgpu_device *gdev);
void gpgpu_device_put(struct gpgpu_device *gdev);
void gpgpu_schedule_reset(struct gpgpu_device *gdev, s32 status);
int gpgpu_device_reset(struct gpgpu_device *gdev, s32 status, u64 *generation);

/* ---- bo：VRAM 区间、handle/token、mmap 和引用计数 ---- */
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

/* ---- dma/compute：用户页 DMA、COMPUTE、job 生命周期 ---- */
int gpgpu_dma_submit(struct gpgpu_file *gfile, u32 direction, u32 handle,
		     u64 bo_offset, u64 user_ptr, u64 bytes, u64 *job_id);
/* 历史声明：当前没有实现或调用；统一完成路径是 gpgpu_job_complete()。 */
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

/* ---- debugfs：只读观测节点，不参与正常提交/恢复 ---- */
int gpgpu_debugfs_init(struct gpgpu_device *gdev);
void gpgpu_debugfs_fini(struct gpgpu_device *gdev);

#endif /* _GPGPU_DRV_H_ */
