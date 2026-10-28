// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <stdio.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include <drm/gpgpu_accel.h>

static int expect_bad(int fd, struct drm_gpgpu_query *query)
{
    errno = 0;
    return ioctl(fd, DRM_IOCTL_GPGPU_QUERY, query) == -1 && errno == EINVAL;
}

int main(int argc, char **argv)
{
    struct drm_gpgpu_query query = {
        .size = sizeof(query), .version = GPGPU_ACCEL_UAPI_VERSION,
    };
    const char *node = argc > 1 ? argv[1] : NULL;
    glob_t nodes = { 0 };
    int fd, ok = 1;

    if (!node) {
        if (glob("/dev/accel/accel*", 0, NULL, &nodes) || !nodes.gl_pathc) {
            fprintf(stderr, "没有 /dev/accel/accel* 节点\n");
            return 1;
        }
        node = nodes.gl_pathv[0];
    }
    fd = open(node, O_RDWR | O_CLOEXEC);
    if (fd < 0) {
        perror(node);
        globfree(&nodes);
        return 1;
    }
    if (ioctl(fd, DRM_IOCTL_GPGPU_QUERY, &query) < 0) {
        perror("GPGPU_QUERY");
        ok = 0;
        goto out;
    }
    printf("节点=%s ABI=%u.%u caps=0x%x accel_caps=0x%x VRAM=%llu MiB context=%llu\n",
           node, query.device_abi >> 16, query.device_abi & 0xffff,
           query.device_caps, query.accel_caps,
           (unsigned long long)(query.vram_bytes >> 20),
           (unsigned long long)query.context_id);
    ok &= query.device_abi == 0x00010000 && query.vram_bytes == 64ULL << 20;
    ok &= query.accel_caps == 0 && query.gpuva_bits == 0;
    /* 两次 open 各有自己的逻辑 context，仍都不具备硬件 GPUVM 能力。 */
    {
        struct drm_gpgpu_query other = {
            .size = sizeof(other), .version = GPGPU_ACCEL_UAPI_VERSION,
        };
        int second = open(node, O_RDWR | O_CLOEXEC);
        if (second < 0) {
            perror("第二次 open");
            ok = 0;
        } else {
            ok &= ioctl(second, DRM_IOCTL_GPGPU_QUERY, &other) == 0;
            ok &= other.context_id != query.context_id;
            close(second);
        }
    }

    /* 每个坏请求单独改变一个字段，未知版本、长度、标志与 reserved 均应拒绝。 */
    {
        struct drm_gpgpu_query bad = {
            .size = sizeof(bad), .version = GPGPU_ACCEL_UAPI_VERSION,
        };
        bad.version++;
        ok &= expect_bad(fd, &bad);
        bad.version--;
        bad.size--;
        ok &= expect_bad(fd, &bad);
        bad.size++;
        bad.flags = 1;
        ok &= expect_bad(fd, &bad);
        bad.flags = 0;
        bad.reserved = 1;
        ok &= expect_bad(fd, &bad);
        bad.reserved = 0;
        bad.device_abi = 1;
        ok &= expect_bad(fd, &bad);
    }

    /* 3B 才注册 BO_CREATE；3A 不允许用户通过未实现接口创建资源。 */
    {
        struct drm_gpgpu_bo_create bo = {
            .size = sizeof(bo), .version = GPGPU_ACCEL_UAPI_VERSION,
            .bytes = 4096, .domain = GPGPU_ACCEL_DOMAIN_SYSTEM,
        };
        ok &= ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bo) == -1;
    }
out:
    close(fd);
    globfree(&nodes);
    puts(ok ? "阶段 3A QUERY/负向验收通过" : "阶段 3A QUERY/负向验收失败");
    return !ok;
}
