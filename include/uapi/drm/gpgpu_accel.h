/* SPDX-License-Identifier: MIT */
#ifndef _UAPI_DRM_GPGPU_ACCEL_H_
#define _UAPI_DRM_GPGPU_ACCEL_H_

#include <drm/drm.h>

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
    __aligned_u64 context_id;
    __aligned_u64 reset_epoch;
};

#define GPGPU_ACCEL_DOMAIN_SYSTEM 1U
#define GPGPU_ACCEL_DOMAIN_VRAM   2U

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

struct drm_gpgpu_bo_mmap_offset {
    __u32 size, version, flags, reserved;
    __u32 handle, reserved2;
    __aligned_u64 offset;
};

#define GPGPU_ACCEL_CPU_READ  (1U << 0)
#define GPGPU_ACCEL_CPU_WRITE (1U << 1)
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
struct drm_gpgpu_bind_op {
    __aligned_u64 gpuva;
    __aligned_u64 bo_offset;
    __aligned_u64 bytes;
    __u32 handle;
    __u16 op;
    __u16 perms;
};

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
struct drm_gpgpu_bo_access {
    __u32 handle;
    __u32 access;
};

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
    __u32 access_count, reserved2;
};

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
struct drm_gpgpu_context_status {
    __u32 size, version, flags, reserved;
    __u32 state, fault_reason;
    __aligned_u64 reset_epoch, fault_gpuva;
};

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

#endif
