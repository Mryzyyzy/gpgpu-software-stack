/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_ACCEL_VM_H
#define GPGPU_ACCEL_VM_H
#include <drm/drm_gpuvm.h>
#include <linux/refcount.h>
#include "gpgpu_gem.h"
#include "../include/uapi/drm/gpgpu_accel.h"
#include "../include/hw/gpgpu_abi_v2.h"

#define GPGPU_VM_MAX_MAPPINGS 256U
#define GPGPU_VM_PT_BUDGET (64ULL << 20)
struct gpgpu_mapping {
    /* 框架维护 VA 区间及 BO/offset；额外权限是本设备页表格式需要的属性。 */
    struct drm_gpuva va;
    u16 perms;
};
struct gpgpu_pt_page {
    refcount_t *refs; /* L2共享的独立所有权；image析构仅put，最后一份才free coherent。 */
    __le64 *cpu; /* CPU 只用这个指针填表，不能把它交给设备。 */
    dma_addr_t dma; /* 设备只看 DMA 地址；每张表8KiB，不同于4KiB数据页。 */
};
struct gpgpu_vm_image {
    /* 普通快照发布后不可变；planned、active及每个job各自持引用。
     * DEMAND临时根绝不进入planned；仅同一暂停任务在lease_lock/ring_lock下
     * 补叶PTE，再INSTALL_ROOT递增物理代次/清TLB，普通BO元数据仍不可变。 */
    struct kref ref;
    struct drm_gpuvm vm; /* CPU侧区间元数据；设备不会遍历这个内核RB树。 */
    struct gpgpu_accel *gpu; /* image额外持有DRM引用，覆盖最后一页coherent释放。 */
    bool userptr_revoked; /* ring_lock保护；超时后排队job不得安装该临时根。 */
    bool userptr_demand; /* 独占租期根，run_job必须验证仍存在的范围/代次。 */
    unsigned mappings; /* 本版本区间节点数；部分UNMAP拆分也消耗限额。 */
    struct gpgpu_pt_page root, l2[GPGPU_V2_ENTRIES]; /* 二级仅为覆盖区间分配。 */
};

int gpgpu_vm_file_init(struct gpgpu_file *ctx);
void gpgpu_vm_file_fini(struct gpgpu_file *ctx);
struct gpgpu_vm_image *gpgpu_vm_get(struct gpgpu_vm_image *image);
void gpgpu_vm_put(struct gpgpu_vm_image *image);
/* 从planned克隆未发布副本；返回值由调用者持有，失败不改变原VM。
 * 元数据修改和PTE构建都成功后，仍需经过scheduler发布/安装才对设备可见。 */
struct gpgpu_vm_image *gpgpu_vm_batch(struct gpgpu_file *, struct drm_file *,
                                    const struct drm_gpgpu_bind_op *, unsigned);
/* 检查范围被连续映射覆盖且每段权限满足要求，不只检查首地址。 */
struct gpgpu_vm_image *gpgpu_vm_userptr(struct gpgpu_file *, struct drm_file *,
                                      u64, u64, u32, const dma_addr_t *);
void gpgpu_vm_revoke_userptr(struct gpgpu_file *, struct gpgpu_vm_image *, bool entered);
void gpgpu_vm_userptr_page(struct gpgpu_vm_image *, u64, dma_addr_t, bool);
void gpgpu_vm_userptr_private(struct gpgpu_vm_image *, u64, u64, bool);
void gpgpu_vm_userptr_clear(struct gpgpu_vm_image *, u64, u64);
int gpgpu_vm_range(struct gpgpu_vm_image *, u64, u64, unsigned);
bool gpgpu_vm_copy_overlap(struct gpgpu_vm_image *, u64, u64, u64);
/* 调用方已持有 ring_lock；返回被替换的 active 引用，由可睡眠路径回收。 */
int gpgpu_vm_install(struct gpgpu_file *, struct gpgpu_vm_image *,
                      void *bind_payload, u8 *opcode,
                      struct gpgpu_vm_image **retired);
struct gpgpu_vm_image *gpgpu_vm_hw_clear(struct gpgpu_accel *gpu);
#endif
