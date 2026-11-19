/* SPDX-License-Identifier: MIT */
/* 最小用户态运行时：默认 accel/GPUVA；显式 TRANSPORT=legacy 保留阶段2接口。 */
#ifndef GPGPU_RUNTIME_H
#define GPGPU_RUNTIME_H

#include <stddef.h>
#include <stdint.h>

typedef struct gpgpu_device gpgpu_device;
typedef struct gpgpu_buffer gpgpu_buffer;

/* 打开设备时协商得到的只读硬件信息。 */
typedef struct gpgpu_device_info {
    uint32_t uapi_version;      /* 当前 transport 的 UAPI 版本。 */
	uint32_t device_abi;        /* QEMU 设备 ABI，格式为 major << 16 | minor。 */
	uint32_t caps;              /* 设备能力位，如 command ring、PCI DMA、MSI-X。 */
    uint32_t queue_entries;     /* legacy 的 ring 槽数；accel 不暴露内部 ring，返回0。 */
	uint32_t kernel_args_bytes; /* 当前固定为 8 个 u64，即 64 字节。 */
	uint64_t vram_bytes;        /* BAR2 总容量；并非本进程已经占用的大小。 */
} gpgpu_device_info;

/* 5P：storage拥有物理VRAM BO，不占GPUVA；view映射其中页对齐片段。
 * storage/view只属于创建它的device，调用Close后都失效。
 * 调用者必须排除对象销毁与使用并发；内部设备锁不赋予悬挂指针安全性。 */
typedef struct gpgpu_storage gpgpu_storage;
/* 异步提交的句柄。它只在创建它的 gpgpu_device 对象存活期间有效。 */
typedef struct gpgpu_job {
    uint64_t id; /* runtime 私有 job ID，由 gpgpuWait 消费；不是 transport seqno。 */
} gpgpu_job;

typedef enum gpgpu_status {
	GPGPU_STATUS_OK = 0,     /* 请求已成功；异步 API 仍需对返回 job 调用 gpgpuWait。 */
	GPGPU_STATUS_INVALID,    /* 参数、权限/能力、所属mm或buffer范围不合法。 */
	GPGPU_STATUS_NO_MEMORY,  /* 用户态分配失败，或 KMD/VRAM 没有空间。 */
	GPGPU_STATUS_TIMEOUT,    /* KMD 等待设备进展或 kernel 执行超过预算。 */
	GPGPU_STATUS_DEVICE_LOST,/* 设备被移除、正在关闭或无法继续使用。 */
	GPGPU_STATUS_BUSY,       /* reset/恢复期间暂时拒绝提交。 */
	GPGPU_STATUS_IO,         /* 未能更细分的 ioctl 或设备错误。 */
} gpgpu_status;

/* 不兼容设备返回INVALID。Free有view时返回BUSY；不静默释放悬挂映射。
 * Map的offset/bytes须4KiB对齐，view可直接作为Memcpy/Launch的buffer参数。
 * Unmap先同步本device所有job，再等UNMAP ACK；成功后才回收VA和view。 */
gpgpu_status gpgpuStorageAlloc(gpgpu_device *, uint64_t bytes, gpgpu_storage **);
gpgpu_status gpgpuStorageFree(gpgpu_storage *);
gpgpu_status gpgpuStorageMap(gpgpu_storage *, uint64_t offset, size_t bytes, gpgpu_buffer **);
gpgpu_status gpgpuStorageUnmap(gpgpu_buffer *);

/* 指针参数只由 BO capability 表达，offset 始终相对于那个 BO。 */
typedef struct gpgpu_arg_binding {
    gpgpu_buffer *buffer; /* 指针实际指向的 BO；accel 重定位为本 file 的 GPUVA。 */
	size_t offset;        /* 相对该 BO 的字节偏移，绝不是 CPU 虚拟地址。 */
} gpgpu_arg_binding;

/* 一次 COMPUTE 描述；accel 为每次 launch 单独生成不可复用的64B参数快照。 */
typedef struct gpgpu_launch_info {
	gpgpu_buffer *kernel;       /* RV32/RV32F 指令所在的 BO。 */
	size_t kernel_offset;        /* kernel BO 内的入口，必须覆盖至少一条 4 字节指令。 */
	gpgpu_buffer *args;         /* 固定 64 字节参数块所在 BO。 */
	size_t args_offset;          /* 参数块在 args BO 内的起点。 */
	size_t args_size;            /* 当前只能为 64。 */
	uint16_t grid[3];            /* grid.x/y/z：要执行多少个线程块。 */
	uint16_t block[3];           /* block.x/y/z：单个线程块内有多少线程。 */
	uint32_t max_cycles;         /* 单 warp 周期上限；0 表示使用设备默认值。 */
	uint8_t address_arg_mask;    /* 低 8 位：哪些参数槽需要按 arg_bindings 重定位。 */
	gpgpu_arg_binding arg_bindings[8]; /* 对应参数块的 8 个 u64 槽位。 */
} gpgpu_launch_info;

/* 默认 /dev/accel/accel0；GPGPU_DEVICE 可选其他 accel 节点，失败不回退旧 cdev。 */
gpgpu_status gpgpuOpen(gpgpu_device **out);
/* 返回 gpgpuOpen 时缓存的能力快照，不会再次发起 ioctl。 */
gpgpu_status gpgpuGetInfo(gpgpu_device *dev, gpgpu_device_info *out);
/* 5A-4的只读能力查询：使用这个device原fd，不另开默认节点。
 * Native结构不是设备wire布局；缺能力/legacy明确返回INVALID。 */
typedef struct gpgpu_compute_info {
    uint32_t kernel_abi,backend;
    uint64_t builtin_mask,fast_mask;
    uint32_t package_limit,scratch_limit,step_bytes,step_macs;
} gpgpu_compute_info;
/* 同一device file的真实内存限额；不能用固定64MiB猜测动态显存。 */
typedef struct gpgpu_memory_limits { uint64_t vram,max_bo,file,system; } gpgpu_memory_limits;
gpgpu_status gpgpuGetMemoryLimits(gpgpu_device *,gpgpu_memory_limits *);
/* 统计runtime持有的页对齐物理BO。storage的view不重复计费；不代表
 * 宿主RSS、页表或KMD全部内存。reset只清高水位/传输计数，禁止在途job。 */
typedef struct gpgpu_memory_stats {
    uint64_t vram,system,peak_vram,peak_system,h2d_bytes,d2h_bytes,allocations;
} gpgpu_memory_stats;
gpgpu_status gpgpuGetMemoryStats(gpgpu_device *,gpgpu_memory_stats *,int reset);
gpgpu_status gpgpuGetComputeInfo(gpgpu_device *,gpgpu_compute_info *);
/* 校验应用请求范围，不能放宽到BO页对齐后的尾部。Disjoint还识别
 * 同一storage不同view的物理offset，防止仅比较buffer指针漏掉别名。
 * 调用者仍须保活buffer，不能与Free/Close并发；这不是悬挂指针防护。 */
gpgpu_status gpgpuCheckBufferRange(gpgpu_device *,gpgpu_buffer *,size_t offset,size_t bytes);
gpgpu_status gpgpuCheckBufferDisjoint(gpgpu_device *,gpgpu_buffer *,size_t,size_t,
                                    gpgpu_buffer *,size_t,size_t);
/* 收尾所有任务和 D2H CPU copy，再关闭 fd；不能与其他 API 并发调用。 */
void gpgpuClose(gpgpu_device *dev);
/* 在 BAR2 VRAM 中创建 BO；size 可不对齐，runtime/KMD 会按页向上取整。 */
gpgpu_status gpgpuMalloc(gpgpu_device *dev, size_t size, gpgpu_buffer **out);
/* accel 先同步并等待 UNMAP ACK，再释放 handle/VA；不能与该 buffer 的使用并发。 */
void gpgpuFree(gpgpu_buffer *buffer);
/* 异步把普通用户内存复制到dst BO；成功时job返回可等待编号。
 * accel在返回前已把src复制到独占staging，调用者随后可修改src。 */
gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *dst, size_t dst_offset,
			    const void *src, size_t size, gpgpu_job *job);
/* 异步下载到普通用户内存；dst必须保活至Wait/Synchronize完成。
 * 设备COPY完成只说明staging有效，runtime还需CPU memcpy，不能提前读取dst。 */
gpgpu_status gpgpuMemcpyD2H(void *dst, gpgpu_buffer *src, size_t src_offset,
			    size_t size, gpgpu_job *job);
/* accel 地址槽变为 GPUVA，原参数 BO 不被修改；legacy 仍使用受控 VRAM offset。 */
gpgpu_status gpgpuLaunchKernel(gpgpu_device *dev,
				const gpgpu_launch_info *info, gpgpu_job *job);
/* 等待并取得指定job终态；UINT64_MAX表示无限等待。等待超时不消费在途job，
 * 可重试；已经结束的设备错误则消费该job。不可用job ID代替硬件seqno。 */
gpgpu_status gpgpuWait(gpgpu_device *dev, gpgpu_job job, uint64_t timeout_ns);
/* 等全部任务并收尾每个 D2H CPU copy；状态保留到各 gpgpuWait 消费，有界1024项。 */
gpgpu_status gpgpuDeviceSynchronize(gpgpu_device *dev);
/* legacy 请求 queue reset；accel 未提供用户 RESET，返回 DEVICE_LOST，需 Close/Open。 */
gpgpu_status gpgpuReset(gpgpu_device *dev);
/* managed同址映射：默认SYSTEM；4B接口可显式预取/按需迁入PRIVATE，不永久pin。
 * Alloc在一个1MiB低地址匿名arena中按页首适配，多个数组可属于同一提交范围。
 * Register用于已有的页对齐低地址匿名私有范围，与arena互斥；不接管CPU内存。
 * Free/Unregister先同步所有任务；提交成功至Wait之间应用不得并发改写相关CPU数据。
 * legacy或缺USERPTR_COMPUTE能力时明确INVALID，不静默退化为CPU计算/复制。
 */
gpgpu_status gpgpuManagedAlloc(gpgpu_device *, size_t, void **);
gpgpu_status gpgpuManagedFree(gpgpu_device *, void *);
gpgpu_status gpgpuManagedRegister(gpgpu_device *, void *, size_t);
gpgpu_status gpgpuManagedUnregister(gpgpu_device *);
/* args是8个主机u64值，runtime逐槽转为小端快照。指针槽直接填managed CPU VA；
 * info只使用kernel/offset、grid/block/max_cycles，args BO及重定位字段必须为空。
 * prefetch_pages=1/4/16；邻页在真实fault时准备，任务终态全部unpin，跨任务重新证明。
 * 返回job沿用gpgpuWait；内核单租期满返回BUSY，可等待前一job后重试。
 */
gpgpu_status gpgpuLaunchManaged(gpgpu_device *, const gpgpu_launch_info *,
                               const uint64_t args[8], unsigned prefetch_pages, gpgpu_job *);
/* 4B实验接口：仍使用同一CPU指针。SYSTEM为同步回迁，PRIVATE为尽力预取。
 * runtime先等待本device全部任务；应用仍须自行排除其他线程/进程的并发写。
 * 只接受本runtime已分配子块或Register范围内的整页区间，窗口1/4/16页。
 * PRIVATE受配额/冷却影响，成功不保证全部页仍驻留；绝不等同于pin到显存。
 * CAP_SYS_ADMIN及显式private_migrate/migration_lru模式必需，缺能力明确拒绝。
 * DEVICE_LOST后Query/Prefetch/Alloc/Launch不再发新请求；Unregister/Close仍可
 * 清理。Synchronize的空链表不能证明已接受却丢失完成fd的任务已经停止。
 */
typedef enum { GPGPU_MANAGED_SYSTEM = 0, GPGPU_MANAGED_PRIVATE = 1 } gpgpu_managed_target;
typedef struct {
    uint64_t processed_pages, private_pages, system_pages, failed_pages;
    uint64_t resident_pages, quota_bytes, emergency_bytes, h2d_bytes, d2h_bytes;
} gpgpu_managed_stats;
gpgpu_status gpgpuManagedQuery(gpgpu_device *, gpgpu_managed_stats *);
gpgpu_status gpgpuManagedPrefetch(gpgpu_device *, void *, size_t,
                                gpgpu_managed_target, unsigned window, gpgpu_managed_stats *);
/* 与LaunchManaged共用提交实现；额外允许GPU缺页尝试迁入PRIVATE，容量不足
 * 使用真实SYSTEM PTE。已驻留PRIVATE直接映射VRAM，不绕道CPU fault回迁。
 * Wait确认撤根/引用归还后CPU才读取；GPU写脏内容由CPU普通缺页自动回迁。 */
gpgpu_status gpgpuLaunchManagedPrivate(gpgpu_device *, const gpgpu_launch_info *,
                                      const uint64_t args[8], unsigned, gpgpu_job *);
/* 5B参数策略：只用于调用方持有的8个标量值。返回前复制到本job独占的
 * SYSTEM快照，再重定位BO binding；与旧LaunchKernel同SUBMIT/fence/隔离。
 * 旧接口可能读取GPU写过的args BO，不能用这个接口悄悄替代其语义。
 * info.args/args_size/args_offset须为空，address_arg_mask仍按8槽检查。 */
gpgpu_status gpgpuLaunchValues(gpgpu_device *, const gpgpu_launch_info *,
                               const uint64_t values[8], gpgpu_job *);
/* 可选的CPU值参数页缓存，capacity为0–8，默认0。只复用成功完成的参数页，
 * 不缓存普通COPY staging，不改变LaunchKernel的GPU参数快照语义。
 * 修改策略要求没有未消费job，否则BUSY；0同步清空空闲页。启用后SYSTEM
 * 当前量最多额外保留capacity*4096字节，Close仍回收全部对象。 */
gpgpu_status gpgpuSetLaunchCache(gpgpu_device *, unsigned capacity);
/* 本机诊断统计，累计成功被内核接纳的操作，非wire/UAPI、非GPU执行时间。 */
typedef struct { uint64_t vm_binds, copies, copy_bytes, computes; } gpgpu_runtime_profile;
gpgpu_status gpgpuGetRuntimeProfile(gpgpu_device *, gpgpu_runtime_profile *);
/* 在同一个短租期内预建整个已Register范围的PTE；最多64页。PRIVATE仅选
 * 驻留策略，准备与回收仍受HMM/notifier约束。普通ManagedAlloc注册1MiB，
 * 大于本扩展上限，需显式Register一个不超过256KiB的授权范围。 */
gpgpu_status gpgpuLaunchManagedStart(gpgpu_device *, const gpgpu_launch_info *,
                                     const uint64_t args[8], gpgpu_managed_target, gpgpu_job *);
const char *gpgpuStatusString(gpgpu_status status);

/*
 * 同一设备对象可被多个提交线程共享；单个 gpgpu_buffer 在释放后不可再使用。
 * gpgpuClose 是所有使用该 device/buffer 的线程结束后的最终操作，不能并发调用。
 */

#endif /* GPGPU_RUNTIME_H */
