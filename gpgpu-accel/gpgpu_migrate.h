/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_MIGRATE_H
#define GPGPU_MIGRATE_H

#include "gpgpu_drv.h"
#include <drm/drm_file.h>

/*
 * 多页迁移与 4B-0 是互斥的显式模式。
 * 生命周期：
 *   - init 在发布 minor 前；
 *   - stop 在 BAR 仍有效时；
 *   - fini 在 unplug 排空 ioctl 后；
 *   - 没有驻留页仍须拆 pgmap/预算/应急页，不用 devm 缩短寿命。
 */

/* 初始化/停止/销毁迁移池；stop 与 fini 的调用时机不同。 */
int gpgpu_migrate_init(struct gpgpu_accel *gpu);
void gpgpu_migrate_stop(struct gpgpu_accel *gpu);
void gpgpu_migrate_fini(struct gpgpu_accel *gpu);
bool gpgpu_migrate_enabled(struct gpgpu_accel *gpu);

/* 迁移 ioctl 与策略 ioctl。 */
int gpgpu_migrate_ioctl(struct drm_device *, void *, struct drm_file *);
bool gpgpu_migrate_policy_enabled(struct gpgpu_accel *gpu);
int gpgpu_migrate_policy_ioctl(struct drm_device *, void *, struct drm_file *);

/*
 * HMM 在 lease_lock 下通过序号检查后调用：只查稳定 PFN 身份，不取迁移 gate。
 * 返回 VRAM 字节偏移；PRIVATE PFN 既不是 CPU 可读内存，也不是 DMA 总线地址。
 */
int gpgpu_migrate_page_offset(struct gpgpu_accel *, struct page *, u64 *);

/*
 * fault worker 在所有 lease/ring/mmap 锁之外调用；只尝试一页，不主动淘汰。
 * mm 来自注册范围而不是 worker 的 current->mm；容量/隔离冲突允许 SYSTEM 回退。
 */
int gpgpu_migrate_fault_page(struct gpgpu_accel *, struct mm_struct *, unsigned long, bool);

struct seq_file;
void gpgpu_migrate_debug(struct seq_file *, struct gpgpu_accel *);

/* full reset 的锁必须覆盖“检查到清 VRAM”，不能检查完即解锁留下迁入竞态。 */
int gpgpu_migrate_reset_lock(struct gpgpu_accel *gpu);
void gpgpu_migrate_reset_unlock(struct gpgpu_accel *gpu);

#endif   /* GPGPU_MIGRATE_H */
