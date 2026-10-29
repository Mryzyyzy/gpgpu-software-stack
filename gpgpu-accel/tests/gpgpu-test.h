#ifndef GPGPU_TEST_HELPERS_H
#define GPGPU_TEST_HELPERS_H
// SPDX-License-Identifier: MIT
/* 正式 UAPI 验收：不使用 TEST_JOB、不提交 DMA 地址，不用 CPU memcpy 冒充设备 COPY。 */
#include <errno.h>
#include <fcntl.h>
#include <linux/sync_file.h>
#include <poll.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>
#include <drm/gpgpu_accel.h>

#define INIT(a) .size = sizeof(a), .version = GPGPU_ACCEL_UAPI_VERSION
#define RW (GPGPU_ACCEL_PERM_READ | GPGPU_ACCEL_PERM_WRITE)
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "第 %d 行失败: %s (errno=%d)\n", __LINE__, #x, errno); exit(1); } } while (0)
/* 轻量测试视图：h是GEM handle、map是CPU VA、bytes是对象字节数。
 * GPUVA不存这里，因为同一BO可以有多个映射，VA属于测试明确建立的VM布局。 */
struct bo { uint32_t h; unsigned char *map; size_t bytes; };

/* SYSTEM BO的handle只在此fd内有效；map是CPU映射，不是提交给设备的GPUVA。 */
static inline struct bo create(int fd, size_t n)
{
    struct drm_gpgpu_bo_create a = { INIT(a), .bytes = n, .domain = GPGPU_ACCEL_DOMAIN_SYSTEM };
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &a));
    struct drm_gpgpu_bo_mmap_offset m = { INIT(m), .handle = a.handle };
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_BO_MMAP_OFFSET, &m));
    void *p = mmap(NULL, n, PROT_READ | PROT_WRITE, MAP_SHARED, fd, m.offset);
    REQUIRE(p != MAP_FAILED);
    return (struct bo) {a.handle, p, n};
}
/* CPU访问必须成对PREP/FINI；PREP等待设备使用者并处理cache一致性。 */
static inline void cpu(int fd, struct bo b, bool fini)
{
    struct drm_gpgpu_cpu_access a = { INIT(a), .handle = b.h,
        .access = GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE,
        .timeout_ns = fini ? 0 : 5000000000ULL };
    REQUIRE(!ioctl(fd, fini ? DRM_IOCTL_GPGPU_CPU_FINI : DRM_IOCTL_GPGPU_CPU_PREP, &a));
}
/* 每个测试job使用独立binary syncobj，避免timeline旧点GC丢失错误证据。 */
static inline uint32_t sync_new(int fd)
{
    struct drm_syncobj_create a = {0};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_CREATE, &a)); return a.handle;
}
/* poll只保证终态；再看sync_file叶fence的负errno，最后回收syncobj句柄。 */
static inline int wait_sync(int fd, uint32_t h)
{
    struct drm_syncobj_handle a = {.handle=h, .flags=DRM_SYNCOBJ_HANDLE_TO_FD_FLAGS_EXPORT_SYNC_FILE};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD, &a));
    struct pollfd p = {.fd=a.fd, .events=POLLIN};
    REQUIRE(poll(&p, 1, 10000) == 1);
    struct sync_fence_info leaf[8];
    struct sync_file_info info = {.num_fences=8, .sync_fence_info=(uintptr_t)leaf};
    REQUIRE(!ioctl(a.fd, SYNC_IOC_FILE_INFO, &info));
    int result = 0;
    for (unsigned i=0; i<info.num_fences; i++) if (leaf[i].status < 0) result = leaf[i].status;
    close(a.fd);
    struct drm_syncobj_destroy d = {.handle=h};
    REQUIRE(!ioctl(fd, DRM_IOCTL_SYNCOBJ_DESTROY, &d)); return result;
}
/* 提交的只是VA/BO映射元数据；页表DMA地址由内核分配，应用无法指定。 */
static inline uint32_t bind_async(int fd, struct drm_gpgpu_bind_op *ops, unsigned n)
{
    uint32_t h = sync_new(fd);
    struct drm_gpgpu_vm_bind a = {INIT(a), .ops_ptr=(uintptr_t)ops, .op_count=n, .out_syncobj=h};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_VM_BIND, &a)); return h;
}
static inline void bind_wait(int fd, struct drm_gpgpu_bind_op *op, unsigned n)
{ REQUIRE(!wait_sync(fd, bind_async(fd, op, n))); }
/* 正式COPY通过两端GPUVA翻译；异步返回时BO/页表仍必须保有引用。 */
static inline uint32_t copy_async(int fd, uint64_t src, uint64_t dst, size_t bytes)
{
    uint32_t h=sync_new(fd);
    struct drm_gpgpu_copy a = {INIT(a), .src_gpuva=src, .dst_gpuva=dst, .bytes=bytes, .out_syncobj=h};
    REQUIRE(!ioctl(fd, DRM_IOCTL_GPGPU_COPY, &a)); return h;
}
/* 只构造MAP请求，不发送ioctl；调用者可以组合batch或改为REMAP测试事务。 */
static inline struct drm_gpgpu_bind_op mapping(struct bo b, uint64_t va, unsigned perms)
{ return (struct drm_gpgpu_bind_op) {.gpuva=va, .bytes=b.bytes, .handle=b.h, .op=GPGPU_ACCEL_BIND_MAP, .perms=perms}; }
/* 正常设备路径先munmap再关闭handle；unplug后的清理由生命周期测试单独处理。 */
static inline void destroy(int fd, struct bo b)
{
    struct drm_gem_close a = {.handle=b.h};
    munmap(b.map, b.bytes); REQUIRE(!ioctl(fd, DRM_IOCTL_GEM_CLOSE, &a));
}
#endif
