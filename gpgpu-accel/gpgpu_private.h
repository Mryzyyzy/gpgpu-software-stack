/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef GPGPU_PRIVATE_H
#define GPGPU_PRIVATE_H
#include "gpgpu_drv.h"
#include <drm/drm_file.h>
/* 4B-0是显式启用的单页可行性实验，不发布通用managed迁移能力。 */
int gpgpu_private_init(struct gpgpu_accel *gpu);
void gpgpu_private_stop(struct gpgpu_accel *gpu);
void gpgpu_private_fini(struct gpgpu_accel *gpu);
bool gpgpu_private_enabled(struct gpgpu_accel *gpu);
int gpgpu_private_ioctl(struct drm_device *, void *, struct drm_file *);
/* full reset必须与迁入串行，驻留时拒绝清VRAM；engine reset不清VRAM。 */
int gpgpu_private_reset_lock(struct gpgpu_accel *gpu);
void gpgpu_private_reset_unlock(struct gpgpu_accel *gpu);
#endif
