/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_DRM_GPGPU_ACCEL_H_
#define _UAPI_DRM_GPGPU_ACCEL_H_

#include <drm/drm.h>

/* 应用与内核的边界：只用固定宽度类型，64位字段显式8字节对齐，
 * 避免宿主/guest或32/64位编译器布局不同。这里不是设备descriptor格式：
 * ioctl结构遵守本机UAPI约定；设备页表/descriptor另按ABI显式编码小端。
 * 输入先清零，只填要求的字段；reserved必须为0，不用内核私有指针扩展接口。 */
/* 自定义 ioctl 的所有结构都以这四个字段开头；未知版本/标志必须拒绝。 */
#define GPGPU_ACCEL_UAPI_VERSION 1U
#define GPGPU_ACCEL_PAGE_SIZE 4096U
#define GPGPU_ACCEL_GPUVA_BITS 32U
#define GPGPU_ACCEL_MAX_BIND_OPS 64U
#define GPGPU_ACCEL_MAX_PENDING_JOBS 1024U
#define GPGPU_ACCEL_MAX_CONTEXTS 64U
#define GPGPU_ACCEL_MAX_ACCESS_BOS 64U

#define GPGPU_ACCEL_CAP_BO       (1U << 0)
#define GPGPU_ACCEL_CAP_GPUVM    (1U << 1)
#define GPGPU_ACCEL_CAP_SCHED    (1U << 2)
#define GPGPU_ACCEL_CAP_PRIME    (1U << 3)
/* 仅显式同步 COPY 镜像，不包含设备 fault replay 或页面迁移。 */
#define GPGPU_ACCEL_CAP_USERPTR_COPY (1U << 4)
/* 设备ABI1.2 + HMM就绪时，COPY可先提交空PTE，由真实GPU缺页驱动补页。 */
#define GPGPU_ACCEL_CAP_USERPTR_REPLAY (1U << 5)
/* 原SUBMIT可异步执行一个授权userptr范围，任务终态撤销短pin。 */
#define GPGPU_ACCEL_CAP_USERPTR_COMPUTE (1U << 6)

/* QUERY输入仅填size/version，其余为0。device_caps是硬件协议能力，
 * accel_caps是此驱动实际开放给用户的接口能力；资源限额以返回值为准。 */
struct drm_gpgpu_query {
    __u32 size;
    __u32 version;
    __u32 flags;
    __u32 reserved;
    __u32 device_abi;
    __u32 device_caps;
    __u32 accel_caps;
    __u32 gpuva_bits;
    __u32 page_size;
    __u32 max_contexts;
    __u32 max_bind_ops;
    __u32 max_pending_jobs;
    __aligned_u64 vram_bytes;
    __aligned_u64 context_id; /* 当前open的逻辑ID，不是有限硬件槽号。 */
    __aligned_u64 reset_epoch; /* 设备执行代次；变化后旧任务可能被取消。 */
};

#define GPGPU_ACCEL_DOMAIN_SYSTEM 1U
#define GPGPU_ACCEL_DOMAIN_VRAM   2U

/* CREATE输出handle仅在当前file有效，bytes必须按4KiB对齐；
 * 创建存储不会自动VM_BIND，更不会把CPU mmap地址变成GPUVA。 */
struct drm_gpgpu_bo_create {
    __u32 size, version, flags, reserved;
    __aligned_u64 bytes;
    __u32 domain, handle;
};

struct drm_gpgpu_bo_info {
    __u32 size, version, flags, reserved;
    __u32 handle, domain;
    __aligned_u64 bytes;
};

/* offset输出交给mmap的DRM fake offset，不是物理地址、DMA地址或GPUVA。
 * 查到同一offset的其他file仍须拥有对象访问授权。 */
struct drm_gpgpu_bo_mmap_offset {
    __u32 size, version, flags, reserved;
    __u32 handle, reserved2;
    __aligned_u64 offset;
};

#define GPGPU_ACCEL_CPU_READ  (1U << 0)
#define GPGPU_ACCEL_CPU_WRITE (1U << 1)
/* PREP等待相关GPU fence后做CPU cache接管；FINI交还可见性，方向须匹配。
 * timeout_ns只供PREP，0表示非阻塞；不承诺外部exporter回调的实时耗时，
 * 也不是阻止其他进程CPU/GPU访问的跨进程互斥锁。 */
struct drm_gpgpu_cpu_access {
    __u32 size, version, flags, reserved;
    __u32 handle, access;
    __aligned_u64 timeout_ns;
};

#define GPGPU_ACCEL_BIND_MAP   1U
#define GPGPU_ACCEL_BIND_UNMAP 2U
#define GPGPU_ACCEL_BIND_REMAP 3U
#define GPGPU_ACCEL_PERM_READ  (1U << 0)
#define GPGPU_ACCEL_PERM_WRITE (1U << 1)
#define GPGPU_ACCEL_PERM_EXEC  (1U << 2)
/* 单条操作：[gpuva,gpuva+bytes)映射BO的bo_offset起点；单位均为字节。
 * UNMAP仅填gpuva/bytes/op，handle/offset/perms为0；MAP拒绝已有重叠，
 * REMAP允许替换目标范围，未覆盖的左右残片保留。 */
struct drm_gpgpu_bind_op {
    __aligned_u64 gpuva;
    __aligned_u64 bo_offset;
    __aligned_u64 bytes;
    __u32 handle;
    __u16 op;
    __u16 perms;
};

/* ops_ptr是调用进程的用户地址，内核一次性复制数组，不是设备DMA地址。
 * batch失败整批不发布；成功只是接受计划，输出fence才表达安装/失效终态。
 * in/out_point=0表示binary，非零表示timeline；未提交的未来依赖被拒绝。 */
struct drm_gpgpu_vm_bind {
    __u32 size, version, flags, reserved;
    __aligned_u64 ops_ptr;
    __u32 op_count, reserved2;
    __u32 in_syncobj, out_syncobj;
    __aligned_u64 in_point;
    __aligned_u64 out_point;
};

#define GPGPU_ACCEL_BO_READ  (1U << 0)
#define GPGPU_ACCEL_BO_WRITE (1U << 1)
/* 显式访问集合用于补充同步；正式compute仍保守遍历VM映射，不能靠少报
 * 此表绕过共享BO的resv依赖。handle始终按本file权限查找。 */
struct drm_gpgpu_bo_access {
    __u32 handle;
    __u32 access;
};

/* MANAGED使用同一SUBMIT/syncobj/fence；reserved2仅在MANAGED时解释为注册ID。
 * 一次提交只授权一个范围，可在范围内放多个数组；全设备最多一个在途managed
 * 租期，满时EBUSY，普通BO任务仍可排队。预取窗口1/4/16页，失败不扩大授权。 */
#define GPGPU_SUBMIT_MANAGED (1U << 0)
#define GPGPU_SUBMIT_PREFETCH_4 (1U << 1)
#define GPGPU_SUBMIT_PREFETCH_16 (1U << 2)
/* 实验性4B：CPU缺页数据可按需迁入PRIVATE；容量不足保留SYSTEM。
 * 需PRIVATE_COMPUTE能力和CAP_SYS_ADMIN，不改变96B SUBMIT布局。 */
#define GPGPU_SUBMIT_PRIVATE (1U << 3)
/* 5B-6：只准备本次userptr_handle的整个登记范围，最多64个4KiB页。
 * scheduler等待依赖后、安装根/发布COMPUTE前执行；不改变邻页预取语义，
 * 不占reserved，不留下跨任务pin；失败以原完成fence报告。 */
#define GPGPU_SUBMIT_PREFETCH_ON_START (1U << 4)
#define GPGPU_ACCEL_CAP_PREFETCH_ON_START (1U << 13)
#define GPGPU_PREFETCH_START_MAX_PAGES 64U
#define GPGPU_PREFETCH_START_TIMEOUT_MS 2000U

/* SUBMIT的kernel/args是本context GPUVA，绝不是用户CPU指针或VRAM物理地址。
 * grid/block为三维工作规模，max_cycles为执行预算；零值使用驱动默认预算。
 * args_bytes为0或固定64B，执行期间args内容需由应用/runtime保证不被改写。 */
struct drm_gpgpu_submit {
    __u32 size, version, flags, reserved;
    __aligned_u64 kernel_gpuva;
    __aligned_u64 args_gpuva;
    __u16 grid[3];
    __u16 block[3];
    __u32 args_bytes;
    __u32 max_cycles;
    __u32 in_syncobj;
    __u32 out_syncobj;
    __aligned_u64 in_point;
    __aligned_u64 out_point;
    __aligned_u64 accesses_ptr;
    __u32 access_count;
    union { __u32 reserved2; __u32 userptr_handle; }; /* 总布局保持96B。 */
};

/* 双端GPUVA COPY，经设备页表检查源R/目标W；同backing重叠明确拒绝。
 * 完成fence表示设备不再访问该批次，但不代替runtime的D2H CPU memcpy。 */
struct drm_gpgpu_copy {
    __u32 size, version, flags, reserved;
    __aligned_u64 src_gpuva, dst_gpuva, bytes;
    __u32 in_syncobj, out_syncobj;
    __aligned_u64 in_point, out_point;
};

#define GPGPU_ACCEL_CONTEXT_READY 0U
#define GPGPU_ACCEL_CONTEXT_FAULT 1U
#define GPGPU_ACCEL_CONTEXT_LOST  2U
#define GPGPU_ACCEL_CONTEXT_CONTENT_LOST 3U /* full reset清VRAM，旧file必须重开并重新上传。 */
#define GPGPU_ACCEL_FAULT_ERRNO (1U << 31) /* 通用任务错误，低位为正 errno；否则为设备fault_info。 */
/* 出错file为FAULT；全设备reset影响的其他旧file可为LOST；full reset丢VRAM
 * 报CONTENT_LOST。不是“清错误位继续用”，当前恢复约定是关闭重开。 */
struct drm_gpgpu_context_status {
    __u32 size, version, flags, reserved;
    __u32 state, fault_reason;
    __aligned_u64 reset_epoch, fault_gpuva;
};

/* 4A-3：仅支持低于2GiB的匿名私有VMA，READ必需，WRITE可选，无EXEC。
 * 注册只保留范围/notifier，不 pin；handle 独立于 GEM，不可 mmap/PRIME。
 * COPY 仅准备操作触及的页（最多1MiB），在 ioctl 返回前撤销设备根、
 * DMA unmap 和 unpin。普通端为现有GPUVA；direction=TO_USERPTR 表示设备写CPU页。
 * flags=0主动准备；DEMAND在ABI1.2上先提交无效PTE，再由真实缺页补页续跑。
 * 不提供异步/外部依赖，忙的依赖返回EBUSY。调用期间CPU/GPU数据由应用同步。
 * 拒绝UFFD；DEMAND合法MM变化经暂停/撤销/复查后继续，权限失效/注销/mm退出错误结束。
 */
#define GPGPU_USERPTR_MAX_BYTES (1U << 20)
#define GPGPU_USERPTR_MAX_RANGES 64U
#define GPGPU_USERPTR_COPY_TIMEOUT_MS 2000U
/* flags=0保持4A-3主动准备语义；DEMAND不改变结构布局或授权边界。 */
#define GPGPU_USERPTR_COPY_DEMAND (1U << 0)
#define GPGPU_USERPTR_DEMAND_TIMEOUT_MS 6000U
#define GPGPU_USERPTR_TO_GPUVA 0U
#define GPGPU_USERPTR_TO_USERPTR 1U
struct drm_gpgpu_userptr_register {
    __u32 size, version, flags, reserved;
    __aligned_u64 cpu_va, bytes;
    __u32 perms, handle;
};
struct drm_gpgpu_userptr_unregister {
    __u32 size, version, flags, reserved;
    __u32 handle, reserved2;
};
struct drm_gpgpu_userptr_copy {
    __u32 size, version, flags, reserved;
    __u32 handle, direction;
    __aligned_u64 offset, gpuva, bytes;
};
/* 专属QUERY保持原QUERY布局稳定；输入仅size/version，其余字段必须清零。 */
struct drm_gpgpu_userptr_query {
    __u32 size, version, flags, reserved;
    __u32 max_range_bytes, max_ranges, copy_timeout_ms, reserved2;
};
#define DRM_GPGPU_USERPTR_QUERY 0x0e
#define DRM_IOCTL_GPGPU_USERPTR_QUERY DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_QUERY, struct drm_gpgpu_userptr_query)
#define DRM_GPGPU_USERPTR_REGISTER 0x0b
#define DRM_GPGPU_USERPTR_UNREGISTER 0x0c
#define DRM_GPGPU_USERPTR_COPY 0x0d
#define DRM_IOCTL_GPGPU_USERPTR_REGISTER DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_REGISTER, struct drm_gpgpu_userptr_register)
#define DRM_IOCTL_GPGPU_USERPTR_UNREGISTER DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_UNREGISTER, struct drm_gpgpu_userptr_unregister)
#define DRM_IOCTL_GPGPU_USERPTR_COPY DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_COPY, struct drm_gpgpu_userptr_copy)

#define DRM_GPGPU_QUERY            0x00
#define DRM_GPGPU_BO_CREATE        0x01
#define DRM_GPGPU_BO_INFO          0x02
#define DRM_GPGPU_BO_MMAP_OFFSET   0x03
#define DRM_GPGPU_CPU_PREP         0x04
#define DRM_GPGPU_CPU_FINI         0x05
#define DRM_GPGPU_VM_BIND          0x06
#define DRM_GPGPU_SUBMIT           0x07
#define DRM_GPGPU_COPY             0x08
#define DRM_GPGPU_CONTEXT_STATUS   0x09

/* DRM_COMMAND_BASE之后是驱动私有命令区；DRM_IOWR把方向、命令号和结构大小
 * 编入ioctl号。不要手工拼魔数，也不要在不升级协议时改结构字段顺序。 */
#define DRM_IOCTL_GPGPU_QUERY DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_QUERY, struct drm_gpgpu_query)
#define DRM_IOCTL_GPGPU_BO_CREATE DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_BO_CREATE, struct drm_gpgpu_bo_create)
#define DRM_IOCTL_GPGPU_BO_INFO DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_BO_INFO, struct drm_gpgpu_bo_info)
#define DRM_IOCTL_GPGPU_BO_MMAP_OFFSET DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_BO_MMAP_OFFSET, struct drm_gpgpu_bo_mmap_offset)
#define DRM_IOCTL_GPGPU_CPU_PREP DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_CPU_PREP, struct drm_gpgpu_cpu_access)
#define DRM_IOCTL_GPGPU_CPU_FINI DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_CPU_FINI, struct drm_gpgpu_cpu_access)
#define DRM_IOCTL_GPGPU_VM_BIND DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_VM_BIND, struct drm_gpgpu_vm_bind)
#define DRM_IOCTL_GPGPU_SUBMIT DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_SUBMIT, struct drm_gpgpu_submit)
#define DRM_IOCTL_GPGPU_COPY DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_COPY, struct drm_gpgpu_copy)
#define DRM_IOCTL_GPGPU_CONTEXT_STATUS DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_CONTEXT_STATUS, struct drm_gpgpu_context_status)

/*
 * 3C 的特权验收入口，不替代 3E 的 GPUVA SUBMIT/COPY。必须同时开启模块
 * enable_test_submit 参数并具备 CAP_SYS_ADMIN；地址由内核从 GEM backing 得到。
 * NOP 可携带访问表验证同步；COPY 自动把源/目标加入 READ/WRITE 集合。
 */
#define GPGPU_TEST_NOP 0U
#define GPGPU_TEST_COPY 1U
#define GPGPU_TEST_DROP_IRQ (1U << 0)
#define GPGPU_TEST_BAD_DESC (1U << 1)
#define GPGPU_TEST_HANG (1U << 2)
#define GPGPU_TEST_DELAY (1U << 3) /* 延迟 100ms 敲门铃，只用于确定性依赖验收。 */
struct drm_gpgpu_test_job {
    __u32 size, version, flags, reserved;
    __u32 op, src_handle, dst_handle, access_count;
    __aligned_u64 src_offset, dst_offset, bytes, accesses_ptr;
    __u32 in_syncobj, out_syncobj;
    __aligned_u64 in_point, out_point;
    __u32 test_flags, reserved2;
};
#define DRM_GPGPU_TEST_JOB 0x0a
#define DRM_IOCTL_GPGPU_TEST_JOB DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_TEST_JOB, struct drm_gpgpu_test_job)

/* 4B-0特权可行性入口，非通用DEVICE_PRIVATE managed ABI；只在显式spike开关时声明。
 * QUERY输出驻留页数/真实CPU回迁次数/元数据资源字节；MIGRATE仅接受一个低地址页。
 * XOR32通过设备维护通道改VRAM，用于验证CPU回迁读到最新内容，非SIMT算子证明。
 */
#define GPGPU_ACCEL_CAP_PRIVATE_SPIKE (1U << 7)
#define GPGPU_PRIVATE_QUERY   0U
#define GPGPU_PRIVATE_MIGRATE 1U
#define GPGPU_PRIVATE_XOR32   2U
#define GPGPU_PRIVATE_RETURN  3U
#define GPGPU_PRIVATE_INJECT  4U
struct drm_gpgpu_private_spike {
    __u32 size, version, flags, reserved;
    __u32 op, word_offset;
    __aligned_u64 cpu_va, value;
    __aligned_u64 resident, cpu_faults, metadata_bytes;
};
#define DRM_GPGPU_PRIVATE_SPIKE 0x0f
#define DRM_IOCTL_GPGPU_PRIVATE_SPIKE DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_PRIVATE_SPIKE, struct drm_gpgpu_private_spike)

/* 4B-1/2：独立于单页spike的显式批量迁移接口，仍不代表SIMT PRIVATE PTE能力。
 * 64页为一个有界批次，按CPU VA升序处理并逐页返回结果；ioctl返回0仅表示
 * results写回成功，各页是否迁移必须检查status。无效请求在动页前整体拒绝。
 * results_ptr指向count个16B结果；输入数组无需初始化，内核不读取其内容。
 * XOR仅是root诊断写，要求INSPECT得到的generation，旧代次返回ESTALE。
 */
#define GPGPU_ACCEL_CAP_PRIVATE_MIGRATE (1U << 8)
#define GPGPU_MIGRATE_MAX_PAGES 64U
#define GPGPU_MIGRATE_QUERY    0U
#define GPGPU_MIGRATE_TO_VRAM  1U
#define GPGPU_MIGRATE_TO_RAM   2U
#define GPGPU_MIGRATE_INSPECT  3U
#define GPGPU_MIGRATE_XOR32    4U
#define GPGPU_MIGRATE_INJECT   5U
#define GPGPU_MIGRATE_PIN      6U /* root测试：真实FOLL_PIN，必须UNPIN或解绑释放。 */
#define GPGPU_MIGRATE_UNPIN    7U
#define GPGPU_PAGE_CPU         0U
#define GPGPU_PAGE_TO_GPU      1U
#define GPGPU_PAGE_GPU         2U
#define GPGPU_PAGE_TO_CPU      3U
#define GPGPU_PAGE_FAULTED     4U
#define GPGPU_PAGE_UNRESOLVED  5U /* 隔离/权限失败时未判明backing，不能冒报CPU/GPU。 */
/* INJECT的value，word_offset是批次内从0开始的页序号；只消费一次。
 * BAD_DMA真正向设备提交不可达总线地址，区别于仅在驱动返回EIO的COPY注入。 */
#define GPGPU_MIGRATE_FAIL_MAP      1U
#define GPGPU_MIGRATE_FAIL_COPY     2U
#define GPGPU_MIGRATE_FAIL_RESERVE  3U
#define GPGPU_MIGRATE_BAD_DMA       4U
#define GPGPU_MIGRATE_FAIL_COMMIT   5U
struct drm_gpgpu_migrate_page {
    __s32 status; /* 0成功或已在目标域；负errno为该页失败，其他页继续。 */
    __u32 state;
    __aligned_u64 generation; /* 非0的槽代次，不是PFN/VRAM地址。 */
};
struct drm_gpgpu_migrate {
    __u32 size, version, flags, reserved;
    __u32 op, count;
    __aligned_u64 cpu_va, results_ptr, generation;
    __u32 word_offset, value;
    __aligned_u64 migrated, resident, quota_bytes, emergency_bytes;
    __aligned_u64 h2d_bytes, d2h_bytes, owner_notifications;
};
#define DRM_GPGPU_MIGRATE 0x10
#define DRM_IOCTL_GPGPU_MIGRATE DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_MIGRATE, struct drm_gpgpu_migrate)

/* 4B-3：仅显式开启采样策略时接受ALLOW_SYSTEM。status=0、state=CPU表示
 * 已安全留在系统页，不计为migrated；flags=0仍保持原严格迁入/ENOSPC语义。 */
#define GPGPU_MIGRATE_ALLOW_SYSTEM (1U << 0)
#define GPGPU_ACCEL_CAP_PRIVATE_POLICY (1U << 9)
#define GPGPU_ACCEL_CAP_PRIVATE_COMPUTE (1U << 10)
#define GPGPU_POLICY_QUERY  0U
#define GPGPU_POLICY_CONFIG 1U
#define GPGPU_POLICY_INJECT 2U
#define GPGPU_POLICY_REPLENISH_OOM 1U /* 禁止后续补充GFP目标，不透支已有回迁保底。 */
#define GPGPU_POLICY_D2H_ONCE      2U /* 下一次D2H提交真实不可达DMA地址。 */
#define GPGPU_POLICY_D2H_STICKY    3U /* 每次D2H失败，验证隔离/SIGBUS和延迟回收。 */
struct drm_gpgpu_migrate_policy {
    __u32 size, version, flags, reserved;
    __u32 op, high_percent, low_percent, scan_limit;
    __u32 prefetch_pages, cooldown_ms, inject, inject_arg;
    __aligned_u64 sampled, scanned, evicted, fallback, cpu_faults, bounce_skips;
    __aligned_u64 copy_errors, quarantined, emergency_pages, resident, pools;
};
#define DRM_GPGPU_MIGRATE_POLICY 0x11
#define DRM_IOCTL_GPGPU_MIGRATE_POLICY DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_MIGRATE_POLICY, struct drm_gpgpu_migrate_policy)

/* 5P：独立容量查询，旧72B QUERY不变。输入只填size/version。 */
#define GPGPU_ACCEL_CAP_VRAM_STORAGE (1U << 11)
struct drm_gpgpu_memory_info {
    __u32 size, version, flags, reserved;
    __aligned_u64 vram_bytes, max_vram_bo, file_bytes, system_bytes;
    __u32 zero_chunk_bytes, access_words;
};
#define DRM_GPGPU_MEMORY_INFO 0x12
#define DRM_IOCTL_GPGPU_MEMORY_INFO DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_MEMORY_INFO, struct drm_gpgpu_memory_info)

/* 5A-1：只读计算契约查询。size/version之外输入必须0，不改变旧QUERY。
 * builtin_mask/fast_mask的bit0对应DEMO_ADD1；fast=0不是暂时繁忙而是未实现。 */
#define GPGPU_ACCEL_CAP_KERNEL_CONTRACT (1U << 12)
struct drm_gpgpu_compute_info {
    __u32 size, version, flags, reserved;
    __u32 kernel_abi, backend;
    __aligned_u64 builtin_mask, fast_mask;
    __u32 package_limit, scratch_limit, step_bytes, step_macs;
};
#define DRM_GPGPU_COMPUTE_INFO 0x13
#define DRM_IOCTL_GPGPU_COMPUTE_INFO DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_COMPUTE_INFO, struct drm_gpgpu_compute_info)

#endif
