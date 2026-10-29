// SPDX-License-Identifier: MIT
/* guest真实EMFILE：不是返回失败就算通过，还要证明已接受的bind不会被误当未提交。 */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/resource.h>
#include <unistd.h>
#include "gpgpu.h"

#define REQUIRE(x) do { if (!(x)) { \
    fprintf(stderr, "fd压力测试第%d行失败: %s errno=%d\n", __LINE__, #x, errno); exit(1); \
} } while (0)

int main(void)
{
    gpgpu_device *dev = NULL;
    gpgpu_buffer *buffer = NULL;
    struct rlimit saved, limit;
    int fillers[64];
    unsigned count = 0;

    REQUIRE(gpgpuOpen(&dev) == GPGPU_STATUS_OK);
    /* 必须先成功打开设备，再只降低本测试进程软限制并填满剩余fd；
     * 否则失败可能发生在Open而根本没覆盖“bind已经接受”的危险窗口。 */
    REQUIRE(!getrlimit(RLIMIT_NOFILE, &saved));
    limit = saved;
    if (limit.rlim_cur > 64) limit.rlim_cur = 64;
    REQUIRE(!setrlimit(RLIMIT_NOFILE, &limit));
    while (count < 64) {
        int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (fd < 0) { REQUIRE(errno == EMFILE); break; }
        fillers[count++] = fd;
    }
    REQUIRE(count < 64);
    /* GEM_CREATE和VM_BIND并不分配用户fd；直到导出sync_file才耗尽。
     * 此时内核已接受映射，runtime只能保守标记lost，不能继续复用同一VA。 */
    REQUIRE(gpgpuMalloc(dev, 4096, &buffer) == GPGPU_STATUS_IO);
    REQUIRE(!buffer);
    for (unsigned i = 0; i < count; i++) close(fillers[i]);
    /* fd恢复可分配也不能解除runtime的LOST；旧VM有未记录映射，只能关闭重开。 */
    REQUIRE(!setrlimit(RLIMIT_NOFILE, &saved));
    REQUIRE(gpgpuMalloc(dev, 4096, &buffer) == GPGPU_STATUS_DEVICE_LOST);
    REQUIRE(!buffer);
    gpgpuClose(dev);
    /* 关闭旧file之后，新的独立context仍能分配和释放，不要求整个模块重载。 */
    REQUIRE(gpgpuOpen(&dev) == GPGPU_STATUS_OK);
    REQUIRE(gpgpuMalloc(dev, 4096, &buffer) == GPGPU_STATUS_OK);
    gpgpuFree(buffer);
    gpgpuClose(dev);
    puts("复审 真实EMFILE/bind接受后导出失败/禁止VA复用/重新open恢复通过");
    return 0;
}
