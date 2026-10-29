// SPDX-License-Identifier: MIT
/* 无设备单测：替换系统调用，确定性区分“还没完成的等待超时”和“已完成的错误fence”。 */
#define poll mock_poll
#define ioctl mock_ioctl
#define close mock_close
#include "../gpgpu_runtime.c"
#undef poll
#undef ioctl
#undef close
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>

static int polls, closes, mode, leaf_status;

int mock_poll(struct pollfd *fds, nfds_t n, int timeout)
{
    (void)fds; (void)n; (void)timeout;
    polls++;
    if (mode == 2 && polls == 1) { errno = EINTR; return -1; }
    return mode ? 1 : 0;
}

int mock_ioctl(int fd, unsigned long request, ...)
{
    (void)fd;
    assert(request == SYNC_IOC_FILE_INFO);
    va_list ap;
    va_start(ap, request);
    struct sync_file_info *info = va_arg(ap, struct sync_file_info *);
    va_end(ap);
    if (info->num_fences) {
        struct sync_fence_info *leaf = (void *)(uintptr_t)info->sync_fence_info;
        leaf->status = leaf_status;
    }
    info->num_fences = 1;
    return 0;
}

int mock_close(int fd)
{ (void)fd; closes++; return 0; }

int main(void)
{
    gpgpu_device d = {0};
    struct pending job = {.id=1, .fence=7};
    /* poll超时后，即使下一瞬间硬件完成，也不能重新poll后沿用上一次TIMEOUT当终态。 */
    mode=0; polls=closes=0;
    assert(finish_job(&d,&job,0)==GPGPU_STATUS_TIMEOUT);
    assert(!job.done && job.fence==7 && !d.lost && !closes && polls==1);
    /* 同一job稍后正常完成，可继续等待，不丢fd/状态。 */
    mode=1; leaf_status=1;
    assert(finish_job(&d,&job,0)==GPGPU_STATUS_OK);
    assert(job.done && job.fence==-1 && !d.lost && closes==1);
    assert(finish_job(&d,&job,0)==GPGPU_STATUS_OK && closes==1);
    /* 真正的 -ETIMEDOUT 错误fence已经signaled，必须收尾而不是永远保留临时BO。 */
    job=(struct pending){.id=2,.fence=8}; d.lost=false; leaf_status=-ETIMEDOUT;
    assert(finish_job(&d,&job,UINT64_MAX)==GPGPU_STATUS_TIMEOUT);
    assert(job.done && d.lost && closes==2);
    /* 可重试的信号中断不当作设备错误。 */
    job=(struct pending){.id=3,.fence=9};d.lost=false;mode=2;polls=0;leaf_status=1;
    assert(finish_job(&d,&job,UINT64_MAX)==GPGPU_STATUS_OK && polls==2);
    assert(job.done && !d.lost && closes==3);
    puts("runtime完成单测通过：等待超时保留、成功重试、错误超时回收、EINTR与完成缓存");
    return 0;
}
