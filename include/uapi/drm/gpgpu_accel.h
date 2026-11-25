/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_DRM_GPGPU_ACCEL_H_
#define _UAPI_DRM_GPGPU_ACCEL_H_

#include <drm/drm.h>

/*
 * GPGPU accel UAPI
 *
 * 所有顶层 ioctl 参数结构都以 size/version/flags/reserved 四个字段开头
 * （drm_gpgpu_bind_op、drm_gpgpu_bo_access、drm_gpgpu_migrate_page 是数组
 * 元素，不带这四个字段）：
 *
 *   size     必须等于 sizeof(struct ...)，用于识别用户编译的旧结构。
 *   version  必须等于 GPGPU_ACCEL_UAPI_VERSION。
 *   flags    只使用本节定义的位；未定义时必须为 0。
 *   reserved 必须为 0，留给未来扩展。
 *
 * 其他约定：
 *
 *   - 输入结构先清零，只填本 ioctl 要求的字段；输出字段由内核填写。
 *   - 带 _ptr 的字段是调用进程的用户地址，内核只在本 ioctl 内复制，
 *     不会把它当作设备 DMA 地址保存。
 *   - GPUVA 是设备虚拟地址，不是 CPU 指针、DMA 地址或 VRAM 偏移。
 *   - __aligned_u64 保证 64 位字段 8 字节对齐，避免 32/64 位布局差异。
 *   - 这里的结构是本机 UAPI，不是设备 descriptor；设备 ABI 另行显式编码小端。
 *   - 字段顺序是 ABI，禁止重排、改类型或复用 reserved 字段。
 */

/* ------------------------------------------------------------------------- */
/* 通用限制                                                                  */
/* ------------------------------------------------------------------------- */

#define GPGPU_ACCEL_UAPI_VERSION        1U
#define GPGPU_ACCEL_PAGE_SIZE           4096U
#define GPGPU_ACCEL_GPUVA_BITS          32U
#define GPGPU_ACCEL_MAX_BIND_OPS        64U
#define GPGPU_ACCEL_MAX_PENDING_JOBS    1024U
#define GPGPU_ACCEL_MAX_CONTEXTS        64U
#define GPGPU_ACCEL_MAX_ACCESS_BOS      64U

/* ------------------------------------------------------------------------- */
/* accel_caps：驱动实际开放给用户的接口能力                                  */
/* ------------------------------------------------------------------------- */

#define GPGPU_ACCEL_CAP_BO              (1U << 0)  /* BO_CREATE/INFO/MMAP_OFFSET */
#define GPGPU_ACCEL_CAP_GPUVM           (1U << 1)  /* VM_BIND 与 GPUVA */
#define GPGPU_ACCEL_CAP_SCHED           (1U << 2)  /* SUBMIT/COPY 与 syncobj */
#define GPGPU_ACCEL_CAP_PRIME           (1U << 3)  /* dma-buf export/import */

/* 仅显式同步 COPY 镜像，不包含设备 fault replay 或页面迁移。 */
#define GPGPU_ACCEL_CAP_USERPTR_COPY    (1U << 4)

/* 设备 ABI 1.2 + HMM 就绪时，COPY 可先提交空 PTE，由真实 GPU 缺页补页。 */
#define GPGPU_ACCEL_CAP_USERPTR_REPLAY  (1U << 5)

/* 原 SUBMIT 可异步执行一个授权 userptr 范围，任务终态撤销短 pin。 */
#define GPGPU_ACCEL_CAP_USERPTR_COMPUTE (1U << 6)

/* 4B-0：DEVICE_PRIVATE spike，非通用 managed ABI。 */
#define GPGPU_ACCEL_CAP_PRIVATE_SPIKE   (1U << 7)

/* 4B-1/2：显式批量迁移接口。 */
#define GPGPU_ACCEL_CAP_PRIVATE_MIGRATE (1U << 8)

/* 4B-3：迁移策略/采样接口。 */
#define GPGPU_ACCEL_CAP_PRIVATE_POLICY  (1U << 9)

/* 允许对 PRIVATE 页执行 SIMT 计算。 */
#define GPGPU_ACCEL_CAP_PRIVATE_COMPUTE (1U << 10)

/* 5P：大显存容量/存储查询。 */
#define GPGPU_ACCEL_CAP_VRAM_STORAGE    (1U << 11)

/* 5A-1：只读计算契约查询。 */
#define GPGPU_ACCEL_CAP_KERNEL_CONTRACT (1U << 12)

/* 5B-6：userptr 在 scheduler 启动时按需预取。 */
#define GPGPU_ACCEL_CAP_PREFETCH_ON_START (1U << 13)

/* ------------------------------------------------------------------------- */
/* 查询                                                                      */
/* ------------------------------------------------------------------------- */

/*
 * QUERY 输入只填 size/version，其余输入字段必须为 0。
 *
 * device_caps 是硬件/设备协议能力位；accel_caps 是当前驱动实际开放给
 * 用户的接口能力位。资源限额以本次返回值为准。
 */
struct drm_gpgpu_query {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_query) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 device_abi;       /* 输出：设备 ABI 版本 */
        __u32 device_caps;      /* 输出：设备/硬件协议能力位 */
        __u32 accel_caps;       /* 输出：驱动实际开放的能力位 */
        __u32 gpuva_bits;       /* 输出：GPUVA 位宽，当前 32 */
        __u32 page_size;        /* 输出：页大小，当前 4096 */
        __u32 max_contexts;     /* 输出：最大逻辑 context 数 */
        __u32 max_bind_ops;     /* 输出：单次 VM_BIND 最大操作数 */
        __u32 max_pending_jobs; /* 输出：最大在途 job 数 */

        __aligned_u64 vram_bytes;   /* 输出：可用 VRAM 字节数 */
        __aligned_u64 context_id;   /* 输出：当前 open 的逻辑 context ID */
        __aligned_u64 reset_epoch;  /* 输出：reset 代次；变化后旧任务可能失效 */
};

/* ------------------------------------------------------------------------- */
/* BO 管理                                                                   */
/* ------------------------------------------------------------------------- */

#define GPGPU_ACCEL_DOMAIN_SYSTEM 1U  /* 系统内存，由 shmem/GEM 管理 */
#define GPGPU_ACCEL_DOMAIN_VRAM   2U  /* 显存，由 drm_mm 管理 */

/*
 * BO_CREATE：
 *   - bytes 必须按 4 KiB 对齐；
 *   - domain 选择 SYSTEM 或 VRAM；
 *   - handle 输出只在当前 file 内有效；
 *   - 创建存储不会自动 VM_BIND，也不会把 CPU mmap 地址变成 GPUVA。
 */
struct drm_gpgpu_bo_create {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_bo_create) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __aligned_u64 bytes;    /* 输入：请求字节数，4 KiB 对齐 */
        __u32 domain;           /* 输入：GPGPU_ACCEL_DOMAIN_* */
        __u32 handle;           /* 输出：当前 file 内的 BO handle */
};

/*
 * BO_INFO：
 *   - 输入 handle，输出该 BO 的 domain 和字节数；
 *   - 只能查询当前 file 拥有的 handle。
 */
struct drm_gpgpu_bo_info {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_bo_info) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 handle;           /* 输入：BO handle */
        __u32 domain;           /* 输出：SYSTEM 或 VRAM */
        __aligned_u64 bytes;    /* 输出：BO 字节数 */
};

/*
 * BO_MMAP_OFFSET：
 *   - 输入 handle，输出给 mmap() 使用的 DRM fake offset；
 *   - offset 不是物理地址、DMA 地址或 GPUVA；
 *   - 其他 file 即使拿到同一 offset，也必须拥有对象访问授权。
 */
struct drm_gpgpu_bo_mmap_offset {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_bo_mmap_offset) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 handle;           /* 输入：BO handle */
        __u32 reserved2;        /* 输入：必须为 0 */
        __aligned_u64 offset;   /* 输出：DRM fake mmap offset */
};

/* ------------------------------------------------------------------------- */
/* CPU 访问                                                                  */
/* ------------------------------------------------------------------------- */

#define GPGPU_ACCEL_CPU_READ  (1U << 0)
#define GPGPU_ACCEL_CPU_WRITE (1U << 1)

/*
 * CPU_PREP / CPU_FINI：
 *   - PREP 等待相关 GPU fence，然后做 CPU cache 接管；
 *   - FINI 交还可见性，access 方向必须与 PREP 匹配；
 *   - timeout_ns 只供 PREP 使用，0 表示非阻塞；
 *   - 这不是阻止其他进程 CPU/GPU 访问的跨进程互斥锁。
 */
struct drm_gpgpu_cpu_access {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_cpu_access) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 handle;           /* 输入：BO handle */
        __u32 access;           /* 输入：CPU_READ / CPU_WRITE */
        __aligned_u64 timeout_ns; /* 输入：PREP 超时；0 表示非阻塞 */
};

/* ------------------------------------------------------------------------- */
/* GPUVA 绑定                                                                */
/* ------------------------------------------------------------------------- */

#define GPGPU_ACCEL_BIND_MAP   1U  /* 建立新映射 */
#define GPGPU_ACCEL_BIND_UNMAP 2U  /* 撤销已有映射 */
#define GPGPU_ACCEL_BIND_REMAP 3U  /* 替换目标范围 */

#define GPGPU_ACCEL_PERM_READ  (1U << 0)
#define GPGPU_ACCEL_PERM_WRITE (1U << 1)
#define GPGPU_ACCEL_PERM_EXEC  (1U << 2)

/*
 * 单条 VM_BIND 操作：
 *   - 把 [gpuva, gpuva + bytes) 映射到 BO 的 bo_offset 起点；
 *   - 单位均为字节，gpuva/bo_offset/bytes 必须按页对齐；
 *   - UNMAP 只填 gpuva/bytes/op，handle/bo_offset/perms 必须为 0；
 *   - MAP 拒绝已有重叠；REMAP 允许替换目标范围，未覆盖的左右残片保留。
 */
struct drm_gpgpu_bind_op {
        __aligned_u64 gpuva;    /* 输入：目标 GPUVA 起点 */
        __aligned_u64 bo_offset;/* 输入：BO 内起始偏移 */
        __aligned_u64 bytes;    /* 输入：映射长度 */
        __u32 handle;           /* 输入：BO handle；UNMAP 时为 0 */
        __u16 op;               /* 输入：MAP / UNMAP / REMAP */
        __u16 perms;            /* 输入：PERM_READ / WRITE / EXEC 位 */
};

/*
 * VM_BIND：
 *   - ops_ptr 是调用进程的用户地址，内核一次性复制 op_count 个 bind_op；
 *   - batch 失败整批不发布；成功只是接受计划，输出 fence 才表达安装/失效终态；
 *   - in_point/out_point = 0 表示 binary syncobj，非零表示 timeline；
 *   - 未提交的未来依赖会被拒绝。
 */
struct drm_gpgpu_vm_bind {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_vm_bind) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __aligned_u64 ops_ptr;  /* 输入：bind_op 数组的用户地址 */
        __u32 op_count;         /* 输入：数组元素数，最多 MAX_BIND_OPS */
        __u32 reserved2;        /* 输入：必须为 0 */

        __u32 in_syncobj;       /* 输入：依赖 syncobj；0 表示无 */
        __u32 out_syncobj;      /* 输入：完成 syncobj；0 表示无 */
        __aligned_u64 in_point; /* 输入：依赖 timeline 点 */
        __aligned_u64 out_point;/* 输出：完成 timeline 点 */
};

#define GPGPU_ACCEL_BO_READ  (1U << 0)
#define GPGPU_ACCEL_BO_WRITE (1U << 1)

/*
 * 显式访问集合，用于补充同步：
 *   - handle 始终按当前 file 的权限查找；
 *   - 正式 COMPUTE 仍会保守遍历 VM 映射，不能靠少报此表绕过共享 BO 的
 *     resv 依赖。
 */
struct drm_gpgpu_bo_access {
        __u32 handle;           /* 输入：BO handle */
        __u32 access;           /* 输入：BO_READ / BO_WRITE */
};

/* ------------------------------------------------------------------------- */
/* 提交与拷贝                                                                */
/* ------------------------------------------------------------------------- */

/*
 * SUBMIT flags：
 *
 *   MANAGED         使用 userptr managed 租期；必须置位才能使用其他
 *                   submit flags。此时 reserved2 解释为 userptr_handle，
 *                   范围由 USERPTR_REGISTER 授权；非 MANAGED 时 flags 必须
 *                   为 0，reserved2 也必须为 0。
 *   PREFETCH_4/16   请求 4 页或 16 页邻页预取窗口。
 *   PRIVATE         实验性 4B：CPU 缺页数据可按需迁入 PRIVATE；需要
 *                   PRIVATE_COMPUTE 能力和 CAP_SYS_ADMIN。
 *   PREFETCH_ON_START 5B-6：在 scheduler 等待依赖后、安装根/发布 COMPUTE
 *                   前，只准备本次 userptr_handle 的整个登记范围，最多
 *                   PREFETCH_START_MAX_PAGES 个 4 KiB 页。
 */
#define GPGPU_SUBMIT_MANAGED            (1U << 0)
#define GPGPU_SUBMIT_PREFETCH_4         (1U << 1)
#define GPGPU_SUBMIT_PREFETCH_16        (1U << 2)
#define GPGPU_SUBMIT_PRIVATE            (1U << 3)
#define GPGPU_SUBMIT_PREFETCH_ON_START  (1U << 4)

#define GPGPU_PREFETCH_START_MAX_PAGES   64U
#define GPGPU_PREFETCH_START_TIMEOUT_MS  2000U

/*
 * SUBMIT：
 *   - kernel_gpuva / args_gpuva 是本 context 的 GPUVA，
 *     绝不是用户 CPU 指针或 VRAM 物理地址；
 *   - kernel_gpuva 必须 4 字节对齐；args_gpuva 必须 8 字节对齐；
 *   - grid/block 是三维工作规模；max_cycles 是执行预算，0 使用默认值；
 *   - args_bytes 为 0 或固定 64 B；为 0 时 args_gpuva 必须为 0；
 *     执行期间 args 内容必须保持不变；
 *   - accesses_ptr 指向 bo_access 数组，可为空；
 *   - union 中的 userptr_handle 只在 MANAGED 时有效。
 */
struct drm_gpgpu_submit {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_submit) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：GPGPU_SUBMIT_* */
        __u32 reserved;         /* 输入：必须为 0 */

        __aligned_u64 kernel_gpuva; /* 输入：kernel 代码 GPUVA */
        __aligned_u64 args_gpuva;   /* 输入：参数块 GPUVA；0 表示无参数 */

        __u16 grid[3];          /* 输入：三维线程块数 */
        __u16 block[3];         /* 输入：每个线程块内的线程数 */
        __u32 args_bytes;       /* 输入：参数块字节数，0 或 64 */
        __u32 max_cycles;       /* 输入：执行预算；0 使用默认值 */

        __u32 in_syncobj;       /* 输入：依赖 syncobj；0 表示无 */
        __u32 out_syncobj;      /* 输入：完成 syncobj；0 表示无 */
        __aligned_u64 in_point; /* 输入：依赖 timeline 点 */
        __aligned_u64 out_point;/* 输出：完成 timeline 点 */

        __aligned_u64 accesses_ptr; /* 输入：bo_access 数组的用户地址 */
        __u32 access_count;     /* 输入：bo_access 数组元素数 */

        union {
                __u32 reserved2;      /* 非 MANAGED 时必须为 0 */
                __u32 userptr_handle; /* MANAGED 时的 userptr 注册句柄 */
        };                      /* 总布局保持 96 B */
};

/*
 * COPY：
 *   - 双端都是 GPUVA，设备经页表检查源 R、目标 W；
 *   - 同一 backing 的源/目标重叠会明确拒绝；
 *   - 完成 fence 表示设备不再访问该批次，但不代替 runtime 的 D2H CPU memcpy。
 */
struct drm_gpgpu_copy {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_copy) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __aligned_u64 src_gpuva; /* 输入：源 GPUVA */
        __aligned_u64 dst_gpuva; /* 输入：目标 GPUVA */
        __aligned_u64 bytes;     /* 输入：拷贝字节数 */

        __u32 in_syncobj;       /* 输入：依赖 syncobj；0 表示无 */
        __u32 out_syncobj;      /* 输入：完成 syncobj；0 表示无 */
        __aligned_u64 in_point; /* 输入：依赖 timeline 点 */
        __aligned_u64 out_point;/* 输出：完成 timeline 点 */
};

/* ------------------------------------------------------------------------- */
/* Context 状态                                                              */
/* ------------------------------------------------------------------------- */

#define GPGPU_ACCEL_CONTEXT_READY        0U
#define GPGPU_ACCEL_CONTEXT_FAULT        1U /* 当前 file 自身出错 */
#define GPGPU_ACCEL_CONTEXT_LOST         2U /* 设备 reset 导致旧 context 失效 */
#define GPGPU_ACCEL_CONTEXT_CONTENT_LOST 3U /* full reset 清空 VRAM，需重开并重传 */

/* fault_reason 的 bit31：置位表示低位是通用 errno；否则是设备 fault_info。 */
#define GPGPU_ACCEL_FAULT_ERRNO (1U << 31)

/*
 * CONTEXT_STATUS：
 *   - READY/FAULT/LOST/CONTENT_LOST 表示当前 context 健康状态；
 *   - 当前恢复约定是关闭并重新打开，而不是清错误位后继续使用；
 *   - reset_epoch 变化表示设备已重建；
 *   - fault_gpuva 只在 FAULT 时有意义。
 */
struct drm_gpgpu_context_status {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_context_status) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 state;            /* 输出：CONTEXT_* 状态 */
        __u32 fault_reason;     /* 输出：errno 或设备 fault_info */
        __aligned_u64 reset_epoch; /* 输出：当前 reset 代次 */
        __aligned_u64 fault_gpuva; /* 输出：出错 GPUVA；0 表示无 */
};

/* ------------------------------------------------------------------------- */
/* userptr / HMM                                                             */
/* ------------------------------------------------------------------------- */

/*
 * 4A-3 userptr 约束：
 *   - 仅支持低于 2 GiB 的匿名私有 VMA；
 *   - READ 必需，WRITE 可选，不支持 EXEC；
 *   - REGISTER 只保存范围和 notifier，不立即 pin；
 *   - handle 独立于 GEM，不能 mmap/PRIME；
 *   - COPY 只准备操作触及的页，最多 1 MiB，并在 ioctl 返回前撤销设备根、
 *     DMA unmap 和 unpin；
 *   - 调用期间 CPU/GPU 数据由应用同步；忙的依赖返回 EBUSY。
 */
#define GPGPU_USERPTR_MAX_BYTES          (1U << 20)
#define GPGPU_USERPTR_MAX_RANGES         64U
#define GPGPU_USERPTR_COPY_TIMEOUT_MS    2000U

/* flags=0 主动准备；DEMAND 在 ABI 1.2 上先提交无效 PTE，由真实缺页补页。 */
#define GPGPU_USERPTR_COPY_DEMAND        (1U << 0)
#define GPGPU_USERPTR_DEMAND_TIMEOUT_MS  6000U

#define GPGPU_USERPTR_TO_GPUVA           0U /* 设备读 userptr，写 GPUVA */
#define GPGPU_USERPTR_TO_USERPTR         1U /* 设备写 userptr，读 GPUVA */

/*
 * USERPTR_REGISTER：
 *   - cpu_va/bytes 描述登记范围；
 *   - perms 使用 GPGPU_ACCEL_PERM_*；
 *   - handle 是输出，独立于 GEM handle。
 */
struct drm_gpgpu_userptr_register {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_userptr_register) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __aligned_u64 cpu_va;   /* 输入：用户 VA 起点 */
        __aligned_u64 bytes;    /* 输入：登记范围长度 */
        __u32 perms;            /* 输入：PERM_READ / PERM_WRITE */
        __u32 handle;           /* 输出：userptr 注册句柄 */
};

/*
 * USERPTR_UNREGISTER：
 *   - 输入注册句柄；
 *   - 解除范围与 notifier，不涉及 GEM 对象。
 */
struct drm_gpgpu_userptr_unregister {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_userptr_unregister) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 handle;           /* 输入：userptr 注册句柄 */
        __u32 reserved2;        /* 输入：必须为 0 */
};

/*
 * USERPTR_COPY：
 *   - 一端是已登记的 userptr 范围，另一端是 GPUVA；
 *   - offset 是 userptr 范围内的字节偏移；
 *   - direction 决定哪一端是 userptr；
 *   - 地址由内核从登记范围得到，不接受用户裸物理地址。
 */
struct drm_gpgpu_userptr_copy {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_userptr_copy) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：0 或 GPGPU_USERPTR_COPY_DEMAND */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 handle;           /* 输入：userptr 注册句柄 */
        __u32 direction;        /* 输入：TO_GPUVA / TO_USERPTR */
        __aligned_u64 offset;   /* 输入：userptr 范围内的字节偏移 */
        __aligned_u64 gpuva;    /* 输入：另一端的 GPUVA */
        __aligned_u64 bytes;    /* 输入：拷贝字节数 */
};

/*
 * USERPTR_QUERY：
 *   - 输入只填 size/version，其他输入字段必须为 0；
 *   - 输出当前 userptr 实现的限制。
 */
struct drm_gpgpu_userptr_query {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_userptr_query) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 max_range_bytes;  /* 输出：单范围最大字节数 */
        __u32 max_ranges;       /* 输出：最大登记范围数 */
        __u32 copy_timeout_ms;  /* 输出：COPY 超时毫秒数 */
        __u32 reserved2;        /* 输出：必须为 0 */
};

/* ------------------------------------------------------------------------- */
/* 特权测试入口（不是通用 SUBMIT/COPY 的替代）                                */
/* ------------------------------------------------------------------------- */

/*
 * 3C 特权验收入口：
 *   - 必须同时开启模块参数 enable_test_submit 并具备 CAP_SYS_ADMIN；
 *   - 地址由内核从 GEM backing 得到，不接受用户裸物理地址；
 *   - NOP 可携带访问表验证同步；COPY 自动把源/目标加入 READ/WRITE 集合。
 *
 * test_flags：
 *   DROP_IRQ  丢弃完成中断，验证轮询/超时路径。
 *   BAD_DESC  提交非法 descriptor。
 *   HANG      让 kernel 进入长循环，验证 timeout/reset。
 *   DELAY     延迟 100 ms 敲门铃，只用于确定性依赖验收。
 */
#define GPGPU_TEST_NOP         0U
#define GPGPU_TEST_COPY        1U
#define GPGPU_TEST_DROP_IRQ    (1U << 0)
#define GPGPU_TEST_BAD_DESC    (1U << 1)
#define GPGPU_TEST_HANG        (1U << 2)
#define GPGPU_TEST_DELAY       (1U << 3)

/*
 * TEST_JOB：
 *   - op 为 NOP 或 COPY；
 *   - src_handle/dst_handle 是 GEM handle；
 *   - src_offset/dst_offset/bytes 描述访问范围；
 *   - accesses_ptr 指向可选的 bo_access 数组；
 *   - in/out syncobj 与 point 语义同 SUBMIT/COPY。
 */
struct drm_gpgpu_test_job {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_test_job) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 op;               /* 输入：NOP 或 COPY */
        __u32 src_handle;       /* 输入：源 GEM handle */
        __u32 dst_handle;       /* 输入：目标 GEM handle */
        __u32 access_count;     /* 输入：accesses_ptr 数组元素数 */

        __aligned_u64 src_offset;  /* 输入：源 BO 内偏移 */
        __aligned_u64 dst_offset;  /* 输入：目标 BO 内偏移 */
        __aligned_u64 bytes;       /* 输入：访问字节数 */
        __aligned_u64 accesses_ptr;/* 输入：bo_access 数组的用户地址 */

        __u32 in_syncobj;       /* 输入：依赖 syncobj；0 表示无 */
        __u32 out_syncobj;      /* 输入：完成 syncobj；0 表示无 */
        __aligned_u64 in_point; /* 输入：依赖 timeline 点 */
        __aligned_u64 out_point;/* 输出：完成 timeline 点 */

        __u32 test_flags;       /* 输入：GPGPU_TEST_* 故障注入位 */
        __u32 reserved2;        /* 输入：必须为 0 */
};

/* ------------------------------------------------------------------------- */
/* DEVICE_PRIVATE / 迁移（实验性、特权）                                     */
/* ------------------------------------------------------------------------- */

/*
 * 4B-0 特权可行性入口，不是通用 DEVICE_PRIVATE managed ABI：
 *   - QUERY 输出驻留页数、真实 CPU 回迁次数和元数据资源字节；
 *   - MIGRATE 只接受一个低地址页；
 *   - XOR32 通过设备维护通道改 VRAM，用于验证 CPU 回迁读到最新内容，
 *     不是 SIMT 算子证明。
 */
#define GPGPU_PRIVATE_QUERY   0U
#define GPGPU_PRIVATE_MIGRATE 1U
#define GPGPU_PRIVATE_XOR32   2U
#define GPGPU_PRIVATE_RETURN  3U
#define GPGPU_PRIVATE_INJECT  4U

struct drm_gpgpu_private_spike {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_private_spike) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 op;               /* 输入：GPGPU_PRIVATE_* */
        __u32 word_offset;      /* 输入：页内 32 位字偏移 */

        __aligned_u64 cpu_va;   /* 输入：用户 VA */
        __aligned_u64 value;    /* 输入/输出：XOR/INJECT 值 */
        __aligned_u64 resident; /* 输出：驻留页数 */
        __aligned_u64 cpu_faults; /* 输出：真实 CPU 回迁次数 */
        __aligned_u64 metadata_bytes; /* 输出：元数据资源字节数 */
};

/*
 * 4B-1/2 批量迁移：
 *   - 独立于单页 spike，仍不代表 SIMT PRIVATE PTE 能力；
 *   - 64 页为一个有界批次，按 CPU VA 升序处理并逐页返回结果；
 *   - ioctl 返回 0 只表示 results 写回成功，各页是否迁移必须检查 status；
 *   - results_ptr 指向 count 个 16 B 结果；输入数组无需初始化；
 *   - XOR 仅是 root 诊断写，要求 INSPECT 得到的 generation，旧代次返回 ESTALE。
 */
#define GPGPU_MIGRATE_MAX_PAGES 64U
#define GPGPU_MIGRATE_ALLOW_SYSTEM (1U << 0) /* flags：允许安全留在系统页 */

#define GPGPU_MIGRATE_QUERY   0U
#define GPGPU_MIGRATE_TO_VRAM 1U
#define GPGPU_MIGRATE_TO_RAM  2U
#define GPGPU_MIGRATE_INSPECT 3U
#define GPGPU_MIGRATE_XOR32   4U
#define GPGPU_MIGRATE_INJECT  5U
#define GPGPU_MIGRATE_PIN     6U /* root 测试：真实 FOLL_PIN，必须 UNPIN 或解绑释放 */
#define GPGPU_MIGRATE_UNPIN   7U

#define GPGPU_PAGE_CPU        0U
#define GPGPU_PAGE_TO_GPU     1U
#define GPGPU_PAGE_GPU        2U
#define GPGPU_PAGE_TO_CPU     3U
#define GPGPU_PAGE_FAULTED    4U
#define GPGPU_PAGE_UNRESOLVED 5U /* 隔离/权限失败时未判明 backing */

/* INJECT 的 value；word_offset 是批次内从 0 开始的页序号，只消费一次。 */
#define GPGPU_MIGRATE_FAIL_MAP     1U
#define GPGPU_MIGRATE_FAIL_COPY    2U
#define GPGPU_MIGRATE_FAIL_RESERVE 3U
#define GPGPU_MIGRATE_BAD_DMA      4U /* 真正向设备提交不可达总线地址 */
#define GPGPU_MIGRATE_FAIL_COMMIT  5U

struct drm_gpgpu_migrate_page {
        __s32 status;           /* 输出：0 成功或已在目标域；负 errno 为该页失败 */
        __u32 state;            /* 输出：GPGPU_PAGE_* 状态 */
        __aligned_u64 generation; /* 输出：非 0 的槽代次，不是 PFN/VRAM 地址 */
};

/*
 * MIGRATE：
 *   - cpu_va 是批次起始 CPU VA；count 是页数，最多 64；
 *   - results_ptr 指向 drm_gpgpu_migrate_page 数组；
 *   - generation 用于 XOR/INSPECT 的代次检查；
 *   - word_offset/value 供 INJECT/XOR32 使用；
 *   - 其余字段为查询/统计输出。
 */
struct drm_gpgpu_migrate {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_migrate) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：GPGPU_MIGRATE_ALLOW_SYSTEM 等 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 op;               /* 输入：GPGPU_MIGRATE_* */
        __u32 count;            /* 输入：批次页数，最多 MAX_PAGES */

        __aligned_u64 cpu_va;      /* 输入：批次起始 CPU VA */
        __aligned_u64 results_ptr; /* 输入：结果数组的用户地址 */
        __aligned_u64 generation;  /* 输入/输出：槽代次 */

        __u32 word_offset;      /* 输入：INJECT/XOR32 的页序号 */
        __u32 value;            /* 输入：INJECT/XOR32 的值 */

        __aligned_u64 migrated;         /* 输出：成功迁移页数 */
        __aligned_u64 resident;         /* 输出：驻留页数 */
        __aligned_u64 quota_bytes;      /* 输出：配额字节数 */
        __aligned_u64 emergency_bytes;  /* 输出：应急保留字节数 */
        __aligned_u64 h2d_bytes;        /* 输出：H2D 字节数 */
        __aligned_u64 d2h_bytes;        /* 输出：D2H 字节数 */
        __aligned_u64 owner_notifications; /* 输出：owner 通知次数 */
};

/* ------------------------------------------------------------------------- */
/* 迁移策略                                                                  */
/* ------------------------------------------------------------------------- */

/*
 * 4B-3 采样策略：
 *   - 仅显式开启采样策略时接受 GPGPU_MIGRATE_ALLOW_SYSTEM；
 *   - status=0、state=CPU 表示已安全留在系统页，不计为 migrated；
 *   - flags=0 仍保持原严格迁入/ENOSPC 语义。
 */
#define GPGPU_POLICY_QUERY  0U
#define GPGPU_POLICY_CONFIG 1U
#define GPGPU_POLICY_INJECT 2U

/* INJECT 参数：禁止后续补充 GFP 目标，不透支已有回迁保底。 */
#define GPGPU_POLICY_REPLENISH_OOM 1U
/* INJECT 参数：下一次 D2H 提交真实不可达 DMA 地址。 */
#define GPGPU_POLICY_D2H_ONCE      2U
/* INJECT 参数：每次 D2H 失败，验证隔离/SIGBUS 和延迟回收。 */
#define GPGPU_POLICY_D2H_STICKY    3U

/*
 * MIGRATE_POLICY：
 *   - op 为 QUERY/CONFIG/INJECT；
 *   - high_percent/low_percent/scan_limit/prefetch_pages/cooldown_ms 是策略参数；
 *   - inject/inject_arg 用于故障注入；
 *   - 其余字段是采样统计输出。
 */
struct drm_gpgpu_migrate_policy {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_migrate_policy) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 op;               /* 输入：GPGPU_POLICY_* */
        __u32 high_percent;     /* 输入：高水位百分比 */
        __u32 low_percent;      /* 输入：低水位百分比 */
        __u32 scan_limit;       /* 输入：单次扫描页数上限 */

        __u32 prefetch_pages;   /* 输入：预取页数 */
        __u32 cooldown_ms;      /* 输入：冷却毫秒数 */
        __u32 inject;           /* 输入：GPGPU_POLICY_* 注入类型 */
        __u32 inject_arg;       /* 输入：注入参数 */

        __aligned_u64 sampled;         /* 输出：采样次数 */
        __aligned_u64 scanned;         /* 输出：扫描页数 */
        __aligned_u64 evicted;         /* 输出：驱逐页数 */
        __aligned_u64 fallback;        /* 输出：回退次数 */
        __aligned_u64 cpu_faults;      /* 输出：CPU 缺页次数 */
        __aligned_u64 bounce_skips;    /* 输出：bounce 跳过次数 */
        __aligned_u64 copy_errors;     /* 输出：拷贝错误次数 */
        __aligned_u64 quarantined;     /* 输出：隔离页数 */
        __aligned_u64 emergency_pages; /* 输出：应急页数 */
        __aligned_u64 resident;        /* 输出：驻留页数 */
        __aligned_u64 pools;           /* 输出：池计数 */
};

/* ------------------------------------------------------------------------- */
/* 容量与计算契约查询                                                        */
/* ------------------------------------------------------------------------- */

/*
 * 5P 独立容量查询；旧 72 B QUERY 布局保持不变。
 * 输入只填 size/version，其他输入字段必须为 0。
 */
struct drm_gpgpu_memory_info {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_memory_info) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __aligned_u64 vram_bytes;  /* 输出：VRAM 总字节数 */
        __aligned_u64 max_vram_bo; /* 输出：单个 VRAM BO 最大字节数 */
        __aligned_u64 file_bytes;  /* 输出：当前 file 已用字节数 */
        __aligned_u64 system_bytes;/* 输出：SYSTEM 域已用字节数 */

        __u32 zero_chunk_bytes; /* 输出：零块字节数 */
        __u32 access_words;     /* 输出：访问字数量 */
};

/*
 * 5A-1 只读计算契约查询；size/version 之外输入必须为 0。
 * builtin_mask/fast_mask 的 bit0 对应 DEMO_ADD1；fast=0 表示未实现，
 * 不是暂时繁忙。
 */
struct drm_gpgpu_compute_info {
        __u32 size;             /* 输入：sizeof(struct drm_gpgpu_compute_info) */
        __u32 version;          /* 输入：GPGPU_ACCEL_UAPI_VERSION */
        __u32 flags;            /* 输入：必须为 0 */
        __u32 reserved;         /* 输入：必须为 0 */

        __u32 kernel_abi;       /* 输出：kernel ABI 版本 */
        __u32 backend;          /* 输出：计算后端类型 */
        __aligned_u64 builtin_mask; /* 输出：内置 kernel 能力位 */
        __aligned_u64 fast_mask;    /* 输出：fast kernel 能力位 */

        __u32 package_limit;    /* 输出：单包大小上限 */
        __u32 scratch_limit;    /* 输出：scratch 上限 */
        __u32 step_bytes;       /* 输出：单步字节数 */
        __u32 step_macs;        /* 输出：单步 MAC 数 */
};

/* ------------------------------------------------------------------------- */
/* ioctl 命令号                                                              */
/* ------------------------------------------------------------------------- */

/*
 * DRM_COMMAND_BASE 之后是驱动私有命令区。
 * DRM_IOWR 把方向、命令号和结构大小编入 ioctl 号；
 * 不要手工拼魔数，也不要在不升级协议时改结构字段顺序。
 */
#define DRM_GPGPU_QUERY             0x00
#define DRM_GPGPU_BO_CREATE         0x01
#define DRM_GPGPU_BO_INFO           0x02
#define DRM_GPGPU_BO_MMAP_OFFSET    0x03
#define DRM_GPGPU_CPU_PREP          0x04
#define DRM_GPGPU_CPU_FINI          0x05
#define DRM_GPGPU_VM_BIND           0x06
#define DRM_GPGPU_SUBMIT            0x07
#define DRM_GPGPU_COPY              0x08
#define DRM_GPGPU_CONTEXT_STATUS    0x09
#define DRM_GPGPU_TEST_JOB          0x0a
#define DRM_GPGPU_USERPTR_REGISTER  0x0b
#define DRM_GPGPU_USERPTR_UNREGISTER 0x0c
#define DRM_GPGPU_USERPTR_COPY      0x0d
#define DRM_GPGPU_USERPTR_QUERY     0x0e
#define DRM_GPGPU_PRIVATE_SPIKE     0x0f
#define DRM_GPGPU_MIGRATE           0x10
#define DRM_GPGPU_MIGRATE_POLICY    0x11
#define DRM_GPGPU_MEMORY_INFO       0x12
#define DRM_GPGPU_COMPUTE_INFO      0x13

#define DRM_IOCTL_GPGPU_QUERY \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_QUERY, struct drm_gpgpu_query)
#define DRM_IOCTL_GPGPU_BO_CREATE \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_BO_CREATE, struct drm_gpgpu_bo_create)
#define DRM_IOCTL_GPGPU_BO_INFO \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_BO_INFO, struct drm_gpgpu_bo_info)
#define DRM_IOCTL_GPGPU_BO_MMAP_OFFSET \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_BO_MMAP_OFFSET, struct drm_gpgpu_bo_mmap_offset)
#define DRM_IOCTL_GPGPU_CPU_PREP \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_CPU_PREP, struct drm_gpgpu_cpu_access)
#define DRM_IOCTL_GPGPU_CPU_FINI \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_CPU_FINI, struct drm_gpgpu_cpu_access)
#define DRM_IOCTL_GPGPU_VM_BIND \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_VM_BIND, struct drm_gpgpu_vm_bind)
#define DRM_IOCTL_GPGPU_SUBMIT \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_SUBMIT, struct drm_gpgpu_submit)
#define DRM_IOCTL_GPGPU_COPY \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_COPY, struct drm_gpgpu_copy)
#define DRM_IOCTL_GPGPU_CONTEXT_STATUS \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_CONTEXT_STATUS, struct drm_gpgpu_context_status)
#define DRM_IOCTL_GPGPU_TEST_JOB \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_TEST_JOB, struct drm_gpgpu_test_job)
#define DRM_IOCTL_GPGPU_USERPTR_REGISTER \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_REGISTER, struct drm_gpgpu_userptr_register)
#define DRM_IOCTL_GPGPU_USERPTR_UNREGISTER \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_UNREGISTER, \
                 struct drm_gpgpu_userptr_unregister)
#define DRM_IOCTL_GPGPU_USERPTR_COPY \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_COPY, struct drm_gpgpu_userptr_copy)
#define DRM_IOCTL_GPGPU_USERPTR_QUERY \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_USERPTR_QUERY, struct drm_gpgpu_userptr_query)
#define DRM_IOCTL_GPGPU_PRIVATE_SPIKE \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_PRIVATE_SPIKE, struct drm_gpgpu_private_spike)
#define DRM_IOCTL_GPGPU_MIGRATE \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_MIGRATE, struct drm_gpgpu_migrate)
#define DRM_IOCTL_GPGPU_MIGRATE_POLICY \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_MIGRATE_POLICY, struct drm_gpgpu_migrate_policy)
#define DRM_IOCTL_GPGPU_MEMORY_INFO \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_MEMORY_INFO, struct drm_gpgpu_memory_info)
#define DRM_IOCTL_GPGPU_COMPUTE_INFO \
        DRM_IOWR(DRM_COMMAND_BASE + DRM_GPGPU_COMPUTE_INFO, struct drm_gpgpu_compute_info)

#endif /* _UAPI_DRM_GPGPU_ACCEL_H_ */
