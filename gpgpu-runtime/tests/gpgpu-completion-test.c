// SPDX-License-Identifier: MIT
/* 无设备单测：替换系统调用，确定性区分“还没完成的等待超时”和“已完成的错误fence”。 */
#define poll mock_poll
#define ioctl mock_ioctl
#define close mock_close
#define clock_gettime mock_clock_gettime
#include "../gpgpu_runtime.c"
#undef poll
#undef ioctl
#undef close
#undef clock_gettime
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>

static int polls, closes, mode, leaf_status, infos, leaf_count = 1, accepted;
/* mode是测试脚本而非runtime模式：0等待超时、1立即完成、2先EINTR、
 * 3先耗尽一段INT_MAX毫秒、5模拟bind接受后导出EMFILE。计数器验证系统调用
 * 次数/资源是否保留；mock并不证明真实设备DMA，guest另有对应回归。 */
static uint64_t mock_time;
static int poll_timeouts[4];

int mock_clock_gettime(clockid_t clock, struct timespec *time)
{
    (void)clock;
    time->tv_sec = mock_time / 1000000000ULL;
    time->tv_nsec = mock_time % 1000000000ULL;
    return 0;
}

int mock_poll(struct pollfd *fds, nfds_t n, int timeout)
{
    /* 不真实睡眠；人为推进单调时间，确定性覆盖24天以上分段等待边界。 */
    (void)fds; (void)n;
    if (polls < 4) poll_timeouts[polls] = timeout;
    polls++;
    if (mode == 2 && polls == 1) { errno = EINTR; return -1; }
    if (mode == 3 && polls == 1) {
        mock_time += (uint64_t)INT_MAX * 1000000ULL;
        return 0;
    }
    return mode ? 1 : 0;
}

int mock_ioctl(int fd, unsigned long request, ...)
{
    /* 模拟当前内核FILE_INFO的容量协议：数组太小时EINVAL，先查数量可重试。
     * 最后一叶放错误，防止实现只检查容器或第一个叶就误报成功。 */
    (void)fd;
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    if (mode == 5) {
        /* 真实buffer_new顺序：CREATE成功、VM_BIND已接受，但导出fd因EMFILE失败。
         * 必须禁止下一次分配，不能把丢失完成凭据的映射VA当空洞继续使用。 */
        switch (request) {
        case DRM_IOCTL_GPGPU_BO_CREATE:
            ((struct drm_gpgpu_bo_create *)arg)->handle = 99; return 0;
        case DRM_IOCTL_SYNCOBJ_CREATE:
            ((struct drm_syncobj_create *)arg)->handle = 1; return 0;
        case DRM_IOCTL_GPGPU_VM_BIND: accepted++; return 0;
        case DRM_IOCTL_SYNCOBJ_HANDLE_TO_FD: errno = EMFILE; return -1;
        case DRM_IOCTL_SYNCOBJ_DESTROY: case DRM_IOCTL_GEM_CLOSE: return 0;
        default: assert(0);
        }
    }
    assert(request == SYNC_IOC_FILE_INFO);
    struct sync_file_info *info = arg;
    infos++;
    if (info->num_fences && info->num_fences < (unsigned)leaf_count) {
        errno = EINVAL; return -1;
    }
    if (info->num_fences) {
        struct sync_fence_info *leaf = (void *)(uintptr_t)info->sync_fence_info;
        for (int i = 0; i < leaf_count; i++) leaf[i].status = 1;
        leaf[leaf_count - 1].status = leaf_status;
    }
    info->num_fences = leaf_count;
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
    /* 常见单叶只查询一次；容器最后一叶出错也不能漏报。 */
    infos=0;mode=1;leaf_count=1;
    assert(fence_status(10)==GPGPU_STATUS_OK && infos==1);
    infos=0;leaf_count=3;leaf_status=-EIO;
    assert(fence_status(10)==GPGPU_STATUS_DEVICE_LOST && infos==3);
    leaf_count=1;leaf_status=1;
    /* INT_MAX毫秒只是poll的一段等待，不是u64调用预算的全部。 */
    mode=3;polls=0;mock_time=0;bool completed=false;
    assert(fence_wait(10,(uint64_t)INT_MAX*1000000ULL+1000000000ULL,&completed)==GPGPU_STATUS_OK);
    assert(completed && polls==2 && poll_timeouts[0]==INT_MAX && poll_timeouts[1]==1000);
    mode=5;d.lost=false;gpgpu_buffer *buffer=NULL;
    assert(buffer_new(&d,4096,GPGPU_ACCEL_DOMAIN_VRAM,&buffer)==GPGPU_STATUS_IO);
    assert(!buffer && d.lost && !d.buffers && accepted==1);
    assert(buffer_new(&d,4096,GPGPU_ACCEL_DOMAIN_VRAM,&buffer)==GPGPU_STATUS_DEVICE_LOST);
    assert(accepted==1);
    struct pending failed={.done=true,.status=GPGPU_STATUS_TIMEOUT};
    d.jobs=&failed; d.lost=true;
    assert(gpgpuDeviceSynchronize(&d)==GPGPU_STATUS_TIMEOUT);
    d.jobs=NULL;
    assert(gpgpuDeviceSynchronize(&d)==GPGPU_STATUS_DEVICE_LOST);
    puts("runtime完成单测通过：超时/EINTR/缓存、单叶快路径/多叶错误、长等待与导出失败");
    return 0;
}
