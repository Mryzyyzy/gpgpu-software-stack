/* SPDX-License-Identifier: MIT */
/* host 错误路径回归：编入真实 runtime 和真实 storage/window 实现。
 * 仅将 runtime 的 ioctl 重定向到本进程的错误注入器；不打开 accel、不模拟
 * GPU 完成，也不重写 gpgpuStorageUnmap/Free/Close 的所有权规则。
 * Python 驱动强制开启 ASan/UBSan，默认附加泄漏检查；所有权断言始终执行。
 */
#include <stdio.h>
#include <stdarg.h>
#include <errno.h>
#define ioctl lifetime_ioctl
#include "../../gpgpu-runtime/gpgpu_runtime.c"
#undef ioctl
#include "../qwen_storage.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "UNMAP FAIL line=%d: %s\n", __LINE__, #x); exit(1); \
} } while (0)

static unsigned creates, destroys, unmaps, closes;
static int unmap_errno;

/* CREATE 成功后明确在 VM_BIND(UNMAP) 注入错误，确保覆盖实际解除映射路径，
 * 而不是仅靠第一个任意 ioctl 失败就宣称验证了 UNMAP。所有其他设备操作
 * 都拒绝：若产品代码新添了路径，测试必须先审查其语义，不能泛化返回成功。
 */
int lifetime_ioctl(int fd, unsigned long command, ...)
{
    CHECK(fd == -1);
    va_list ap; va_start(ap, command); void *arg = va_arg(ap, void *); va_end(ap);
    if (command == DRM_IOCTL_SYNCOBJ_CREATE) {
        struct drm_syncobj_create *a = arg; a->handle = 7; creates++; return 0;
    }
    if (command == DRM_IOCTL_SYNCOBJ_DESTROY) {
        CHECK(((struct drm_syncobj_destroy *)arg)->handle == 7); destroys++; return 0;
    }
    if (command == DRM_IOCTL_GPGPU_VM_BIND) {
        struct drm_gpgpu_vm_bind *a = arg;
        struct drm_gpgpu_bind_op *op = (void *)(uintptr_t)a->ops_ptr;
        CHECK(a->op_count == 1 && op->op == GPGPU_ACCEL_BIND_UNMAP);
        CHECK(op->bytes == 4096 && !op->handle && !op->perms);
        unmaps++; errno = unmap_errno; return -1;
    }
    CHECK(command == DRM_IOCTL_GEM_CLOSE);
    CHECK(((struct drm_gem_close *)arg)->handle == 23);
    closes++; return 0;
}

static gpgpu_device *make_device(gpgpu_qwen_store **out)
{
    gpgpu_device *d = calloc(1, sizeof(*d)); CHECK(d);
    d->fd = -1; d->tail = &d->jobs;
    CHECK(!pthread_mutex_init(&d->lock, NULL));
    gpgpu_storage *p = calloc(1, sizeof(*p)); CHECK(p);
    p->dev = d; p->bytes = 8192; p->views = 1; p->handle = 23;
    d->storages = p;
    /* 与真实 storage 分配相同地记账，避免 Free 计数下溢掩盖所有权错误。 */
    account(d, GPGPU_ACCEL_DOMAIN_VRAM, p->bytes, true);
    gpgpu_buffer *b = calloc(1, sizeof(*b)); CHECK(b);
    b->dev = d; b->storage = p; b->handle = p->handle;
    b->rounded = b->size = 4096; b->va = VA_BEGIN; b->domain = GPGPU_ACCEL_DOMAIN_VRAM;
    d->buffers = b;
    gpgpu_qwen_store *s = calloc(1, sizeof(*s)); CHECK(s);
    s->device = d; s->storage = p; s->window = b;
    s->window_bytes = 4096; s->bytes = 8192;
    s->window_limit = GPGPU_QWEN_WINDOW_BYTES;
    *out = s;
    creates = destroys = unmaps = closes = 0;
    return d;
}

static void consumed_view(int error)
{
    gpgpu_qwen_store *s;
    gpgpu_device *d = make_device(&s);
    unmap_errno = error;
    struct location next = {.offset = 4096, .span = 4096};
    gpgpu_arg_binding binding = {0};
    CHECK(window(s, &next, &binding) == GPGPU_STATUS_DEVICE_LOST);
    /* runtime 的 buffer_delete 已消费 view，但失败结果仍为 DEVICE_LOST。
     * window 必须先断开旧指针；旧实现会在 Destroy 再次读已释放对象，ASan
     * 在 gpgpuStorageUnmap 的 b->storage 检查处准确报 heap-use-after-free。
     */
    bool detached = !s->window;
    CHECK(!d->buffers && d->lost);
    CHECK(d->storages && d->storages->views == 0);
    CHECK(creates == 1 && destroys == 1 && unmaps == 1 && !closes);
    /* 先实际执行 Destroy，再断言 detached；若回退了先清 NULL 的修复，
     * 应让 ASan 抓到原始 UAF，而非被一个提前的 NULL 断言截断错误路径。
     */
    gpgpuQwenStoreDestroy(s);
    CHECK(detached);
    CHECK(!d->buffers && !d->storages && !d->memory.vram);
    CHECK(closes == 1 && unmaps == 1); /* 错误清理不得重试已消费的 view。 */
    gpgpuClose(d);
    CHECK(closes == 1);
}

static void retained_view(void)
{
    gpgpu_qwen_store *s;
    gpgpu_device *d = make_device(&s);
    gpgpu_buffer *owned_by_runtime = d->buffers;
    d->lost = true;
    struct location next = {.offset = 4096, .span = 4096};
    gpgpu_arg_binding binding = {0};
    CHECK(window(s, &next, &binding) == GPGPU_STATUS_DEVICE_LOST);
    /* 这次 synchronize_locked 在 buffer_delete 之前失败，view 未被消费。
     * model 放弃自己的指针，runtime 链表仍保活对象；StorageFree 返回 BUSY，
     * 最终真实 gpgpuClose 负责 view→storage 顺序回收。不能手工 free 来掩盖泄漏。
     */
    CHECK(!s->window && d->buffers == owned_by_runtime);
    CHECK(d->storages && d->storages->views == 1);
    gpgpuQwenStoreDestroy(s);
    CHECK(d->buffers == owned_by_runtime && d->storages->views == 1);
    CHECK(!creates && !destroys && !unmaps && !closes);
    gpgpuClose(d);
    CHECK(closes == 1 && !unmaps);
}

int main(void)
{
    consumed_view(EIO);
    consumed_view(EINVAL);
    consumed_view(ENOMEM);
    retained_view();
    puts("QWEN_UNMAP_HOST=PASS cases=4 real_runtime=1");
    return 0;
}
