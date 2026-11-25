/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_PRIVATE_H
#define GPGPU_PRIVATE_H

#include "gpgpu_drv.h"
#include <drm/drm_file.h>

/* 4B-0 是显式启用的单页可行性实验，不发布通用 managed 迁移能力。 */

/* 初始化/停止/销毁单页 PRIVATE 实验资源。 */
int gpgpu_private_init(struct gpgpu_accel *gpu);
void gpgpu_private_stop(struct gpgpu_accel *gpu);
void gpgpu_private_fini(struct gpgpu_accel *gpu);
bool gpgpu_private_enabled(struct gpgpu_accel *gpu);

/* 特权实验 ioctl；参数和权限由 gpgpu_migrate.c 的入口统一校验。 */
int gpgpu_private_ioctl(struct drm_device *, void *, struct drm_file *);

/* full reset 必须与迁入串行；驻留时拒绝清 VRAM，engine reset 不清 VRAM。 */
int gpgpu_private_reset_lock(struct gpgpu_accel *gpu);
void gpgpu_private_reset_unlock(struct gpgpu_accel *gpu);

#endif   /* GPGPU_PRIVATE_H */
