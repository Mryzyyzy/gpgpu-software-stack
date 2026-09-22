/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_GPGPU_H
#define _UAPI_LINUX_GPGPU_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define GPGPU_UAPI_VERSION 0 /* cdev UAPI 版本，与设备 ABI 版本独立。 */
#define GPGPU_IOCTL_BASE 'G' /* Linux ioctl 编码中的类型字符。 */

#define GPGPU_MEMCPY_H2D 1 /* 用户页 -> BO/VRAM；驱动从用户页读取。 */
#define GPGPU_MEMCPY_D2H 2 /* BO/VRAM -> 用户页；驱动会在 unpin 时标记脏页。 */
#define GPGPU_KERNEL_ARGS_SLOTS 8

/*
 * 所有 ioctl 的结构体都是本机字节序；只有写入设备 command ring 的字段才使用
 * little-endian。v0 不做向前兼容的部分结构体复制，调用者必须传入完整 size。
 */
struct gpgpu_ioctl_get_info {
	/* 打开后首先调用，返回能力和 ring/参数大小。 */
	__u32 size;             /* 调用者传 sizeof(struct)，驱动以此拒绝错布局。 */
	__u32 flags;            /* 当前必须为 0。 */
	__u32 uapi_version;     /* 输入期望版本，输出实际支持版本。 */
	__u32 device_abi;       /* QEMU 硬件 ABI 的 major/minor。 */
	__u32 caps;             /* 从 BAR0 读取到的设备能力位。 */
	__u32 queue_entries;    /* coherent command ring 的 descriptor 槽位数。 */
	__u32 kernel_args_bytes;/* COMPUTE 固定参数块大小。 */
	__u32 reserved0;        /* 必须为 0。 */
	__u64 vram_bytes;       /* BAR2 总容量，不等于当前 file 可分配总量。 */
};

struct gpgpu_ioctl_bo_create {
	/* 创建当前 file 私有的 VRAM BO，并返回 mmap token。 */
	__u32 size;             /* 输入：完整结构体大小。 */
	__u32 flags;            /* 当前必须为 0。 */
	__u64 bytes;            /* 输入：请求的页对齐 BO 大小。 */
	__u32 handle;           /* 输出：当前 fd 私有的 capability。 */
	__u32 reserved0;        /* 必须为 0。 */
	__u64 mmap_offset;      /* 输出：只能传回同一 fd 的 mmap 偏移 token。 */
};

struct gpgpu_ioctl_bo_destroy {
	/* 撤销当前 file 的 BO capability；在途引用仍由内核保留。 */
	__u32 size;             /* 输入：完整结构体大小。 */
	__u32 handle;           /* 输入：待撤销的当前 file 私有 handle。 */
	__u64 reserved0;        /* 必须为 0。 */
};

struct gpgpu_ioctl_memcpy {
	/* 把用户页与 BO 区间绑定为异步 H2D/D2H job。 */
	__u32 size;             /* 输入：完整结构体大小。 */
	__u32 flags;            /* 当前必须为 0。 */
	__u32 direction;        /* H2D 或 D2H。 */
	__u32 handle;           /* 输入：目标 BO 的 capability。 */
	__u64 bo_offset;        /* 输入：BO 内起点，不暴露绝对 VRAM 地址。 */
	__u64 user_ptr;         /* 输入：用户虚拟地址；驱动会 pin 对应页面。 */
	__u64 bytes;            /* 输入：精确字节数，可不页对齐。 */
	__u64 job_id;           /* 输出：用于 WAIT/REAP 的当前 file 私有 ID。 */
	__u64 reserved0;        /* 必须为 0。 */
};

/* 一个参数槽位的 capability 绑定；KMD 将其转换为内部 VRAM offset。 */
struct gpgpu_ioctl_arg_binding {
	__u32 handle;           /* 输入：某个地址参数指向的 BO capability。 */
	__u32 reserved0;        /* 必须为 0。 */
	__u64 offset;           /* 输入：该 BO 内的相对偏移。 */
};

struct gpgpu_ioctl_submit {
	/* 提交 COMPUTE；用户传 capability，KMD 才生成硬件 descriptor。 */
	__u32 size;             /* 输入：完整结构体大小。 */
	__u32 flags;            /* 当前必须为 0。 */
	__u32 kernel_handle;    /* 输入：保存 RV32 kernel 指令的 BO。 */
	__u32 args_handle;      /* 输入：保存固定 64 B 参数块的 BO；无参数时为 0。 */
	__u64 kernel_offset;    /* 输入：kernel BO 内入口，必须 4 字节对齐。 */
	__u64 args_offset;      /* 输入：参数块在 args BO 内的位置，必须 8 字节对齐。 */
	__u32 args_size;        /* 输入：0 或固定的 GPGPU_KERNEL_ARGS_SLOTS * 8。 */
	__u32 max_cycles;       /* 输入：每 warp 最大解释器周期；0 让设备用默认超时。 */
	__u16 grid[3];          /* 输入：线程块数量 grid.x/y/z，每一维不可为 0。 */
	__u16 block[3];         /* 输入：每线程块线程数 block.x/y/z，每一维不可为 0。 */
	__u64 job_id;           /* 输出：用于 WAIT/REAP 的异步 COMPUTE ID。 */
	__u64 reserved0;        /* 必须为 0。 */
	__u32 address_arg_mask; /* 输入：8 个参数槽中哪些被 KMD 改写为 VRAM 地址。 */
	__u32 reserved1;        /* 必须为 0。 */
	struct gpgpu_ioctl_arg_binding bindings[GPGPU_KERNEL_ARGS_SLOTS];
};

struct gpgpu_ioctl_wait {
	/* 查询指定 job 的终态，不从 KMD 完成 FIFO 删除它。 */
	__u32 size;             /* 输入：完整结构体大小。 */
	__u32 flags;            /* 当前必须为 0。 */
	__u64 job_id;           /* 输入：本 fd 此前得到的 job ID。 */
	__s64 timeout_ns;       /* 输入：-1 无限等待，0 只查询，正数为超时纳秒数。 */
	__s32 status;           /* 输出：job 的最终 0 或负 errno。 */
	__u32 reserved0;        /* 必须为 0。 */
	__u64 terminal_seqno;   /* 输出：该 job 最后一个 descriptor 的硬件完成序号。 */
};

struct gpgpu_ioctl_reap {
	/* 按当前 file 的完成 FIFO 取走 job 并释放其内核对象。 */
	__u32 size;             /* 输入：完整结构体大小。 */
	__u32 flags;            /* 当前必须为 0。 */
	__u64 job_id;           /* 输出：按完成 FIFO 取出的 job ID。 */
	__s32 status;           /* 输出：job 最终状态。 */
	__u32 reserved0;        /* 必须为 0。 */
	__u64 terminal_seqno;   /* 输出：对应的设备完成序号。 */
};

/* 受控 reset：KMD 中止在途 job、重建 ring，成功后返回新的 generation。 */
struct gpgpu_ioctl_reset {
	__u32 size;             /* 输入：完整结构体大小。 */
	__u32 flags;            /* 当前必须为 0。 */
	__u64 generation;       /* 输出：成功重建 ring 后的新 reset generation。 */
	__u64 reserved0;        /* 必须为 0。 */
};

#define GPGPU_IOCTL_GET_INFO _IOWR(GPGPU_IOCTL_BASE, 0x00, struct gpgpu_ioctl_get_info)
#define GPGPU_IOCTL_BO_CREATE _IOWR(GPGPU_IOCTL_BASE, 0x01, struct gpgpu_ioctl_bo_create)
#define GPGPU_IOCTL_BO_DESTROY _IOW(GPGPU_IOCTL_BASE, 0x02, struct gpgpu_ioctl_bo_destroy)
#define GPGPU_IOCTL_MEMCPY _IOWR(GPGPU_IOCTL_BASE, 0x03, struct gpgpu_ioctl_memcpy)
#define GPGPU_IOCTL_SUBMIT _IOWR(GPGPU_IOCTL_BASE, 0x04, struct gpgpu_ioctl_submit)
#define GPGPU_IOCTL_WAIT _IOWR(GPGPU_IOCTL_BASE, 0x05, struct gpgpu_ioctl_wait)
#define GPGPU_IOCTL_REAP _IOWR(GPGPU_IOCTL_BASE, 0x06, struct gpgpu_ioctl_reap)
#define GPGPU_IOCTL_RESET _IOWR(GPGPU_IOCTL_BASE, 0x07, struct gpgpu_ioctl_reset)

#endif /* _UAPI_LINUX_GPGPU_H */
