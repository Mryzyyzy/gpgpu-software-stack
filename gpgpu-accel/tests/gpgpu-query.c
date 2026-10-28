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
    ok &= (query.device_abi == 0x00010000 || query.device_abi == 0x00010001);
    ok &= query.vram_bytes == 64ULL << 20;
    /* 3B 已提供对象和共享能力；GPUVM 与调度尚未开放给用户。 */
    ok &= query.accel_caps == (GPGPU_ACCEL_CAP_BO | GPGPU_ACCEL_CAP_PRIME);
    ok &= query.gpuva_bits == 0;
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

    /* 对象可用不等于计算可用；SUBMIT 仍未注册，防止提前暴露裸地址。 */
    {
        struct drm_gpgpu_submit submit = {
            .size = sizeof(submit), .version = GPGPU_ACCEL_UAPI_VERSION,
        };
        ok &= ioctl(fd, DRM_IOCTL_GPGPU_SUBMIT, &submit) == -1;
    }
out:
    close(fd);
    globfree(&nodes);
    puts(ok ? "阶段 3A QUERY/负向验收通过" : "阶段 3A QUERY/负向验收失败");
    return !ok;
}
