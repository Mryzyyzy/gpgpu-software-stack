/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_GPGPU_H
#define _UAPI_LINUX_GPGPU_H

#include <linux/ioctl.h>
#include <linux/types.h>

#define GPGPU_UAPI_VERSION 0 /* cdev UAPI 版本，与设备 ABI 版本独立。 */
#define GPGPU_IOCTL_BASE 'G'

#define GPGPU_MEMCPY_H2D 1
#define GPGPU_MEMCPY_D2H 2
#define GPGPU_KERNEL_ARGS_SLOTS 8

/*
 * 所有 ioctl 的结构体都是本机字节序；只有写入设备 command ring 的字段才使用
 * little-endian。v0 不做向前兼容的部分结构体复制，调用者必须传入完整 size。
 */
struct gpgpu_ioctl_get_info {
	/* 打开后首先调用，返回能力和 ring/参数大小。 */
	__u32 size;
	__u32 flags;
	__u32 uapi_version;
	__u32 device_abi;
	__u32 caps;
	__u32 queue_entries;
	__u32 kernel_args_bytes;
	__u32 reserved0;
	__u64 vram_bytes;
};

struct gpgpu_ioctl_bo_create {
	/* 创建当前 file 私有的 VRAM BO，并返回 mmap token。 */
	__u32 size;
	__u32 flags;
	__u64 bytes;
	__u32 handle;
	__u32 reserved0;
	__u64 mmap_offset;
};

struct gpgpu_ioctl_bo_destroy {
	/* 撤销当前 file 的 BO capability；在途引用仍由内核保留。 */
	__u32 size;
	__u32 handle;
	__u64 reserved0;
};

struct gpgpu_ioctl_memcpy {
	/* 把用户页与 BO 区间绑定为异步 H2D/D2H job。 */
	__u32 size;
	__u32 flags;
	__u32 direction;
	__u32 handle;
	__u64 bo_offset;
	__u64 user_ptr;
	__u64 bytes;
	__u64 job_id;
	__u64 reserved0;
};

/* 一个参数槽位的 capability 绑定；KMD 将其转换为内部 VRAM offset。 */
struct gpgpu_ioctl_arg_binding {
	__u32 handle;
	__u32 reserved0;
	__u64 offset;
};

struct gpgpu_ioctl_submit {
	/* 提交 COMPUTE；用户传 capability，KMD 才生成硬件 descriptor。 */
	__u32 size;
	__u32 flags;
	__u32 kernel_handle;
	__u32 args_handle;
	__u64 kernel_offset;
	__u64 args_offset;
	__u32 args_size;
	__u32 max_cycles;
	__u16 grid[3];
	__u16 block[3];
	__u64 job_id;
	__u64 reserved0;
	__u32 address_arg_mask;
	__u32 reserved1;
	struct gpgpu_ioctl_arg_binding bindings[GPGPU_KERNEL_ARGS_SLOTS];
};

struct gpgpu_ioctl_wait {
	/* 查询指定 job 的终态，不从 KMD 完成 FIFO 删除它。 */
	__u32 size;
	__u32 flags;
	__u64 job_id;
	__s64 timeout_ns;
	__s32 status;
	__u32 reserved0;
	__u64 terminal_seqno;
};

struct gpgpu_ioctl_reap {
	/* 按当前 file 的完成 FIFO 取走 job 并释放其内核对象。 */
	__u32 size;
	__u32 flags;
	__u64 job_id;
	__s32 status;
	__u32 reserved0;
	__u64 terminal_seqno;
};

/* 受控 reset：KMD 中止在途 job、重建 ring，成功后返回新的 generation。 */
struct gpgpu_ioctl_reset {
	__u32 size;
	__u32 flags;
	__u64 generation;
	__u64 reserved0;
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
