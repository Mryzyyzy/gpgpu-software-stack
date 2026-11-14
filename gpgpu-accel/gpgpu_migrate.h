/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_MIGRATE_H
#define GPGPU_MIGRATE_H
#include "gpgpu_drv.h"
#include <drm/drm_file.h>

/* 多页迁移与4B-0是互斥的显式模式。init在发布minor前，stop在BAR仍有效时，
 * fini在unplug排空ioctl后。没有驻留页仍须拆pgmap/预算/应急页，不用devm缩短寿命。 */
int gpgpu_migrate_init(struct gpgpu_accel *gpu);
void gpgpu_migrate_stop(struct gpgpu_accel *gpu);
void gpgpu_migrate_fini(struct gpgpu_accel *gpu);
bool gpgpu_migrate_enabled(struct gpgpu_accel *gpu);
int gpgpu_migrate_ioctl(struct drm_device *, void *, struct drm_file *);
bool gpgpu_migrate_policy_enabled(struct gpgpu_accel *gpu);
int gpgpu_migrate_policy_ioctl(struct drm_device *, void *, struct drm_file *);
/* HMM在lease_lock下通过序号检查后调用：只查稳定PFN身份，不取迁移gate。
 * 返回VRAM字节偏移；PRIVATE PFN既不是CPU可读内存，也不是DMA总线地址。 */
int gpgpu_migrate_page_offset(struct gpgpu_accel *, struct page *, u64 *);
/* fault worker在所有lease/ring/mmap锁之外调用；只尝试一页、不主动淘汰。
 * mm来自注册范围而非worker的current->mm；容量/隔离冲突允许SYSTEM回退。 */
int gpgpu_migrate_fault_page(struct gpgpu_accel *, struct mm_struct *, unsigned long, bool);
struct seq_file;
void gpgpu_migrate_debug(struct seq_file *, struct gpgpu_accel *);
/* full reset的锁必须覆盖检查到清VRAM；不能检查完即解锁，留下迁入竞态。 */
int gpgpu_migrate_reset_lock(struct gpgpu_accel *gpu);
void gpgpu_migrate_reset_unlock(struct gpgpu_accel *gpu);
#endif
