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
 * 这些结构体是阶段 2 应用与 /dev/gpgpu0 之间的 ioctl 参数，使用 Guest CPU 本机字节序。
 * 有 size 的请求须填写完整结构体的 sizeof，flags 和 reserved 字段清零。
 * handle、mmap_offset 和 job_id 都由驱动按本次打开实例分配。
 * 设备 ring 的小端序描述符由 KMD 另行构造。
 */

/*
 * GET_INFO：打开设备后查询驱动版本、能力和容量。
 * 应用先填 uapi_version，校验通过后由驱动回填设备和队列信息。
 */
struct gpgpu_ioctl_get_info {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 flags;              /* 输入，填 0。 */
	__u32 uapi_version;       /* 输入，填 GPGPU_UAPI_VERSION，成功后原样回传。 */
	__u32 device_abi;         /* 输出，KMD 使用的设备 ABI，高 16 位主版本。 */
	__u32 caps;               /* 输出，BAR0 中的设备能力位图。 */
	__u32 queue_entries;      /* 输出，硬件 ring 的总槽位数。 */
	__u32 kernel_args_bytes;  /* 输出，COMPUTE 参数块的固定字节数。 */
	__u32 reserved0;          /* 输入，填 0。 */
	__u64 vram_bytes;         /* 输出，设备的 VRAM 总容量。 */
};

/*
 * BO_CREATE：申请一块显存缓冲区。handle 供后续 ioctl 引用这个 BO，
 * mmap_offset 则作为 mmap() 的偏移参数，用来建立 CPU 映射。
 */
struct gpgpu_ioctl_bo_create {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 flags;              /* 输入，填 0。 */
	__u64 bytes;              /* 输入，申请的字节数，非零且按页对齐。 */
	__u32 handle;             /* 输出，本次打开实例的 BO 编号。 */
	__u32 reserved0;          /* 输入，填 0。 */
	__u64 mmap_offset;        /* 输出，传给同一次打开实例的 mmap()。 */
};

/*
 * BO_DESTROY：撤销 BO 的 handle 和 mmap token。已有映射和在途任务
 * 仍持有 BO 引用，最后一个引用释放后才归还显存。
 */
struct gpgpu_ioctl_bo_destroy {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 handle;             /* 输入，待销毁的 BO 编号。 */
	__u64 reserved0;          /* 输入，填 0。 */
};

/*
 * MEMCPY：在用户缓冲区与显存 BO 之间提交异步搬运。驱动在任务期间
 * 固定并 DMA 映射用户页。成功返回 job_id 后可用 WAIT 查询终态。
 */
struct gpgpu_ioctl_memcpy {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 flags;              /* 输入，填 0。 */
	__u32 direction;          /* 输入，H2D 上传或 D2H 下载。 */
	__u32 handle;             /* 输入，H2D 的目标 BO 或 D2H 的源 BO。 */
	__u64 bo_offset;          /* 输入，从该 BO 起点算的字节偏移。 */
	__u64 user_ptr;           /* 输入，用户缓冲区的虚拟地址。 */
	__u64 bytes;              /* 输入，实际搬运字节数，可不按页对齐。 */
	__u64 job_id;             /* 输出，后续 WAIT 使用的任务编号。 */
	__u64 reserved0;          /* 输入，填 0。 */
};

/*
 * SUBMIT 的一个地址参数绑定。用 BO 编号和 BO 内偏移指定参数指向哪里，
 * 由 KMD 校验并写入设备可用的 VRAM 偏移。
 */
struct gpgpu_ioctl_arg_binding {
	__u32 handle;             /* 输入，地址参数指向的 BO 编号。 */
	__u32 reserved0;          /* 输入，填 0。 */
	__u64 offset;             /* 输入，目标在该 BO 内的字节偏移。 */
};

/*
 * SUBMIT：指定 RV32 kernel、可选参数块和启动维度，异步提交一次计算。
 * KMD 根据 BO 编号查找和引用显存对象，再生成 COMPUTE 描述符。
 */
struct gpgpu_ioctl_submit {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 flags;              /* 输入，填 0。 */
	__u32 kernel_handle;      /* 输入，保存 RV32 kernel 指令的 BO 编号。 */
	__u32 args_handle;        /* 输入，参数块所在 BO 的编号，无参数时填 0。 */
	__u64 kernel_offset;      /* 输入，kernel 入口在 BO 内的偏移，4 字节对齐。 */
	__u64 args_offset;        /* 输入，参数块在 BO 内的偏移，8 字节对齐。 */
	__u32 args_size;          /* 输入，参数块字节数，无参数为 0，有参数为 64。 */
	__u32 max_cycles;         /* 输入，每 warp 的执行预算，0 时用设备默认值。 */
	__u16 grid[3];            /* 输入，X/Y/Z 方向的线程块数，各维非零。 */
	__u16 block[3];           /* 输入，X/Y/Z 方向的块内线程数，各维非零。 */
	__u64 job_id;             /* 输出，后续 WAIT 使用的任务编号。 */
	__u64 reserved0;          /* 输入，填 0。 */
	__u32 address_arg_mask;   /* 输入，bit i 表示第 i 个参数槽是地址参数。 */
	__u32 reserved1;          /* 输入，填 0。 */
	/* 第 i 位为 1 时，bindings[i] 指定对应地址。其他槽填 0。 */
	struct gpgpu_ioctl_arg_binding bindings[GPGPU_KERNEL_ARGS_SLOTS];
};

/*
 * WAIT：按 job_id 等待并读取指定任务的结果，完成记录留给 REAP。
 * ioctl 成功时才能读 status。status 为负值表示任务以错误结束。
 */
struct gpgpu_ioctl_wait {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 flags;              /* 输入，填 0。 */
	__u64 job_id;             /* 输入，MEMCPY 或 SUBMIT 返回的任务编号。 */
	__s64 timeout_ns;         /* 输入，-1 无限等，0 立即查，正数为超时纳秒数。 */
	__s32 status;             /* 输出，任务结果，0 成功，负值为错误码。 */
	__u32 reserved0;          /* 输入，填 0。 */
	__u64 terminal_seqno;     /* 输出，任务最后一条设备命令的序号。 */
};

/*
 * REAP：取走本次打开实例的完成 FIFO 第一条记录并回收任务编号。
 * job_id 是输出字段。完成队列为空时返回 -EAGAIN。
 */
struct gpgpu_ioctl_reap {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 flags;              /* 输入，填 0。 */
	__u64 job_id;             /* 输出，被取走的任务编号。 */
	__s32 status;             /* 输出，任务结果，0 成功，负值为错误码。 */
	__u32 reserved0;          /* 输入，填 0。 */
	__u64 terminal_seqno;     /* 输出，任务最后一条设备命令的序号。 */
};

/*
 * RESET：请求设备级队列恢复。KMD 中止共享 ring 上的在途任务并重配 ring，
 * 重配成功后回填当前的恢复代数。
 */
struct gpgpu_ioctl_reset {
	__u32 size;               /* 输入，完整结构体大小。 */
	__u32 flags;              /* 输入，填 0。 */
	__u64 generation;         /* 输出，当前设备的恢复代数。 */
	__u64 reserved0;          /* 输入，填 0。 */
};

/*
 * ioctl 命令号由 _IOWR/_IOW 编码：类型字符 'G'、序号、参数结构体大小和方向位。
 * 方向位告诉内核“参数是只读、只写还是双向”，但不代替 size/flags 校验；
 * 每个分支仍要先 copy_from_user() 再检查字段。
 */
#define GPGPU_IOCTL_GET_INFO _IOWR(GPGPU_IOCTL_BASE, 0x00, struct gpgpu_ioctl_get_info)
#define GPGPU_IOCTL_BO_CREATE _IOWR(GPGPU_IOCTL_BASE, 0x01, struct gpgpu_ioctl_bo_create)
#define GPGPU_IOCTL_BO_DESTROY _IOW(GPGPU_IOCTL_BASE, 0x02, struct gpgpu_ioctl_bo_destroy)
#define GPGPU_IOCTL_MEMCPY _IOWR(GPGPU_IOCTL_BASE, 0x03, struct gpgpu_ioctl_memcpy)
#define GPGPU_IOCTL_SUBMIT _IOWR(GPGPU_IOCTL_BASE, 0x04, struct gpgpu_ioctl_submit)
#define GPGPU_IOCTL_WAIT _IOWR(GPGPU_IOCTL_BASE, 0x05, struct gpgpu_ioctl_wait)
#define GPGPU_IOCTL_REAP _IOWR(GPGPU_IOCTL_BASE, 0x06, struct gpgpu_ioctl_reap)
#define GPGPU_IOCTL_RESET _IOWR(GPGPU_IOCTL_BASE, 0x07, struct gpgpu_ioctl_reset)

#endif /* _UAPI_LINUX_GPGPU_H */
