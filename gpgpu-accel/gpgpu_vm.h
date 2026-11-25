/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_ACCEL_VM_H
#define GPGPU_ACCEL_VM_H

#include <drm/drm_gpuvm.h>
#include <linux/refcount.h>
#include "gpgpu_gem.h"
#include "../include/uapi/drm/gpgpu_accel.h"
#include "../include/hw/gpgpu_abi_v2.h"

#define GPGPU_VM_MAX_MAPPINGS 256U   /* 单快照最大区间节点数 */
#define GPGPU_VM_PT_BUDGET (64ULL << 20)   /* 全设备页表内存预算 */

/* 一个 GPUVA 区间：drm_gpuvm 管 VA/BO/offset，本设备额外记录权限。 */
struct gpgpu_mapping {
    struct drm_gpuva va;   /* 框架维护的 VA 区间和 GEM 对象 */
    u16 perms;   /* GPGPU_ACCEL_PERM_* */
};

/* 一张 8 KiB 页表页；L2 可被多个 image 共享。 */
struct gpgpu_pt_page {
    refcount_t *refs;   /* 共享所有权；image 析构只 put，最后一份才 free coherent */
    __le64 *cpu;   /* CPU 填表用；不能交给设备 */
    dma_addr_t dma;   /* 设备只看 DMA 地址；每张表 8 KiB，不是 4 KiB 数据页 */
};

/*
 * VM 快照：
 *   - 普通快照发布后不可变；planned、active 及每个 job 各持引用；
 *   - DEMAND 临时根绝不进入 planned；只有同一暂停任务在 lease_lock/ring_lock
 *     下补叶 PTE，再 INSTALL_ROOT 递增物理代次/清 TLB；
 *   - 普通 BO 元数据仍不可变。
 */
struct gpgpu_vm_image {
    struct kref ref;   /* 快照引用计数 */
    struct drm_gpuvm vm;   /* CPU 侧区间元数据；设备不会遍历这棵内核 RB 树 */
    struct gpgpu_accel *gpu;   /* image 额外持 DRM 引用，覆盖最后一页 coherent 释放 */
    bool userptr_revoked;   /* ring_lock 保护；超时后排队 job 不得安装该临时根 */
    bool userptr_demand;   /* 独占租期根；run_job 必须验证范围/代次仍存在 */
    unsigned mappings;   /* 本版本区间节点数；部分 UNMAP 拆分也消耗限额 */
    struct gpgpu_pt_page root, l2[GPGPU_V2_ENTRIES];   /* 根表 + 按需分配的 L2 */
};

/* file 的 VM 元数据生命周期。 */
int gpgpu_vm_file_init(struct gpgpu_file *ctx);
void gpgpu_vm_file_fini(struct gpgpu_file *ctx);
struct gpgpu_vm_image *gpgpu_vm_get(struct gpgpu_vm_image *image);
void gpgpu_vm_put(struct gpgpu_vm_image *image);

/*
 * 从 planned 克隆未发布副本；返回值由调用者持有，失败不改变原 VM。
 * 元数据修改和 PTE 构建都成功后，仍需 scheduler 发布/安装才对设备可见。
 */
struct gpgpu_vm_image *gpgpu_vm_batch(struct gpgpu_file *, struct drm_file *,
                                      const struct drm_gpgpu_bind_op *, unsigned);

/* 检查范围被连续映射覆盖且每段权限满足要求，不只检查首地址。 */
struct gpgpu_vm_image *gpgpu_vm_userptr(struct gpgpu_file *, struct drm_file *,
                                        u64, u64, u32, const dma_addr_t *);

/* userptr 临时根的撤销和按页补 PTE。 */
void gpgpu_vm_revoke_userptr(struct gpgpu_file *, struct gpgpu_vm_image *, bool entered);
void gpgpu_vm_userptr_page(struct gpgpu_vm_image *, u64, dma_addr_t, bool);
void gpgpu_vm_userptr_private(struct gpgpu_vm_image *, u64, u64, bool);
void gpgpu_vm_userptr_clear(struct gpgpu_vm_image *, u64, u64);

/* 范围/重叠检查。 */
int gpgpu_vm_range(struct gpgpu_vm_image *, u64, u64, unsigned);
bool gpgpu_vm_copy_overlap(struct gpgpu_vm_image *, u64, u64, u64);

/* 调用方已持有 ring_lock；返回被替换的 active 引用，由可睡眠路径回收。 */
int gpgpu_vm_install(struct gpgpu_file *, struct gpgpu_vm_image *,
                     void *bind_payload, u8 *opcode,
                     struct gpgpu_vm_image **retired);

/* 撤掉硬件根并返回原 active 引用；调用方负责最终 put。 */
struct gpgpu_vm_image *gpgpu_vm_hw_clear(struct gpgpu_accel *gpu);

#endif   /* GPGPU_ACCEL_VM_H */
