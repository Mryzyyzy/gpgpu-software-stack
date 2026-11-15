// SPDX-License-Identifier: MIT
#include <stddef.h>
#include <stdio.h>
#include <drm/gpgpu_accel.h>

/* 同一文件分别用宿主机和 guest 工具链编译，检查 64 位字段的 ABI 对齐。 */
/* 这些断言在编译期失败，能抓字段增删/隐式padding变化；它们不代表
 * 已执行32位compat ioctl，也不证明设备真的接受该描述符，运行门禁另测。 */
_Static_assert(sizeof(struct drm_gpgpu_query) == 72, "query layout");
_Static_assert(offsetof(struct drm_gpgpu_query, vram_bytes) == 48, "query alignment");
_Static_assert(sizeof(struct drm_gpgpu_bo_create) == 32, "bo create layout");
_Static_assert(sizeof(struct drm_gpgpu_bo_info) == 32, "bo info layout");
_Static_assert(sizeof(struct drm_gpgpu_bo_mmap_offset) == 32, "mmap layout");
_Static_assert(sizeof(struct drm_gpgpu_cpu_access) == 32, "cpu layout");
_Static_assert(sizeof(struct drm_gpgpu_bind_op) == 32, "bind operation layout");
_Static_assert(sizeof(struct drm_gpgpu_vm_bind) == 56, "bind request layout");
_Static_assert(sizeof(struct drm_gpgpu_bo_access) == 8, "access entry layout");
_Static_assert(sizeof(struct drm_gpgpu_private_spike) == 64, "private spike layout");
_Static_assert(offsetof(struct drm_gpgpu_private_spike, cpu_va) == 24, "private VA alignment");
_Static_assert(sizeof(struct drm_gpgpu_migrate) == 112, "batch migration layout");
_Static_assert(sizeof(struct drm_gpgpu_migrate_policy) == 136, "policy layout");
_Static_assert(offsetof(struct drm_gpgpu_migrate_policy, sampled) == 48, "policy statistics alignment");
_Static_assert(sizeof(struct drm_gpgpu_migrate_page) == 16, "migration per-page result");
_Static_assert(offsetof(struct drm_gpgpu_migrate, cpu_va) == 24, "migration VA alignment");
_Static_assert(offsetof(struct drm_gpgpu_migrate, migrated) == 56, "migration output offset");
_Static_assert(sizeof(struct drm_gpgpu_submit) == 96, "submit layout");
_Static_assert(offsetof(struct drm_gpgpu_submit, userptr_handle) == 92, "managed reserved alias");
_Static_assert(GPGPU_SUBMIT_MANAGED == 1 && GPGPU_SUBMIT_PREFETCH_16 == 4, "managed flags");
_Static_assert(sizeof(struct drm_gpgpu_copy) == 64, "copy layout");
_Static_assert(sizeof(struct drm_gpgpu_context_status) == 40, "status layout");

_Static_assert(sizeof(struct drm_gpgpu_userptr_query) == 32, "userptr query");
_Static_assert(sizeof(struct drm_gpgpu_userptr_register) == 40, "userptr register");
_Static_assert(sizeof(struct drm_gpgpu_userptr_unregister) == 24, "userptr unregister");
_Static_assert(sizeof(struct drm_gpgpu_userptr_copy) == 48, "userptr copy");
_Static_assert(offsetof(struct drm_gpgpu_userptr_copy, offset) == 24, "userptr aligned offset");

_Static_assert(sizeof(struct drm_gpgpu_compute_info)==56,"compute info ABI");
_Static_assert(offsetof(struct drm_gpgpu_compute_info,builtin_mask)==24,"compute mask alignment");
_Static_assert(sizeof(struct drm_gpgpu_memory_info)==56,"memory info ABI");
int main(void)
{
    _Static_assert(sizeof(struct drm_gpgpu_test_job) == 96, "3C test job size");
    _Static_assert(offsetof(struct drm_gpgpu_test_job, out_point) == 80, "3C timeline offset");
    puts("GPGPU UAPI 布局检查通过");
    return 0;
}
