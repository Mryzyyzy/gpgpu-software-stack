// SPDX-License-Identifier: MIT
/*
 * 3B guest 行为测试。这里不提交 GPU job：先单独验证 GEM/PRIME 所有权，
 * 避免把尚未实现的 scheduler/GPUVM 当作对象生命周期的前提。
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <linux/dma-buf.h>
#include <drm/gpgpu_accel.h>

#define PAGE_BYTES 4096U
#define HEADER(type) .size = sizeof(type), .version = GPGPU_ACCEL_UAPI_VERSION
#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s 失败，errno=%d (%s)\n", \
            __func__, __LINE__, #expr, errno, strerror(errno)); exit(1); \
} } while (0)

/* domain选SYSTEM或VRAM；返回file-local handle，尚无CPU或GPUVA映射。 */
static uint32_t create_bo(int fd, uint32_t domain, uint64_t bytes)
{
    struct drm_gpgpu_bo_create req = {
        HEADER(struct drm_gpgpu_bo_create), .bytes = bytes, .domain = domain,
    };
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &req) == 0);
    CHECK(req.handle != 0);
    return req.handle;
}

/* 关闭对象名字，不等同于释放仍被VMA/dma-buf/job引用的backing。 */
static void close_bo(int fd, uint32_t handle)
{
    struct drm_gem_close req = { .handle = handle };
    CHECK(ioctl(fd, DRM_IOCTL_GEM_CLOSE, &req) == 0);
}

/* 获取DRM文件中的fake offset供mmap使用；不能拿这个值给GPU kernel当指针。 */
static uint64_t mmap_offset(int fd, uint32_t handle)
{
    struct drm_gpgpu_bo_mmap_offset req = {
        HEADER(struct drm_gpgpu_bo_mmap_offset), .handle = handle,
    };
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_MMAP_OFFSET, &req) == 0);
    return req.offset;
}

/* skip是BO内字节偏移；在fake offset上加skip测试子范围，返回值才是CPU VA。 */
static void *map_bo(int fd, uint32_t handle, size_t bytes, size_t skip)
{
    void *ptr = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED,
                     fd, (off_t)(mmap_offset(fd, handle) + skip));
    CHECK(ptr != MAP_FAILED);
    return ptr;
}

/* begin=1做PREP等待/接管，begin=0做FINI交还；access必须前后一致。
 * 这份helper只用于对象ioctl，dma-buf fd使用下面的标准SYNC协议。 */
static void cpu_access(int fd, uint32_t handle, int begin, uint32_t access)
{
    struct drm_gpgpu_cpu_access req = {
        HEADER(struct drm_gpgpu_cpu_access), .handle = handle,
        .access = access, .timeout_ns = begin ? 1000000000ULL : 0,
    };
    CHECK(ioctl(fd, begin ? DRM_IOCTL_GPGPU_CPU_PREP :
                DRM_IOCTL_GPGPU_CPU_FINI, &req) == 0);
}

/* fd是共享dma-buf，不是设备节点；START/END与READ/WRITE共同表达CPU访问方向。 */
static void dmabuf_sync(int fd, uint64_t flags)
{
    struct dma_buf_sync sync = { .flags = flags };
    CHECK(ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync) == 0);
}

/* 将当前file的GEM handle转换为可传递fd，另一进程必须接收fd后再import。 */
static int export_bo(int fd, uint32_t handle)
{
    struct drm_prime_handle req = {
        .handle = handle, .flags = DRM_CLOEXEC | DRM_RDWR, .fd = -1,
    };
    CHECK(ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &req) == 0);
    return req.fd;
}

/* prime是dma-buf fd，结果是接收file自己的handle；数字相同不代表同一授权域。 */
static uint32_t import_bo(int fd, int prime)
{
    struct drm_prime_handle req = { .fd = prime };
    CHECK(ioctl(fd, DRM_IOCTL_PRIME_FD_TO_HANDLE, &req) == 0);
    return req.handle;
}

static void check_zero(const unsigned char *ptr, size_t bytes)
{
    for (size_t i = 0; i < bytes; i++)
        CHECK(ptr[i] == 0);
}

/* SYSTEM和VRAM复用相同数据断言，但各自通过正确的CPU访问协议。
 * 两页不同填充值抓子范围偏移错误；fork/提前close抓backing提前释放；
 * 最后重新分配检查清零，防止新owner读到旧对象数据。 */
static void domain_test(const char *node, uint32_t domain)
{
    int fd = open(node, O_RDWR | O_CLOEXEC);
    uint32_t handle;
    unsigned char *ptr, *sub;
    pid_t child;
    int status;
    CHECK(fd >= 0);
    handle = create_bo(fd, domain, 2 * PAGE_BYTES);
    ptr = map_bo(fd, handle, 2 * PAGE_BYTES, 0);
    if (domain == GPGPU_ACCEL_DOMAIN_SYSTEM)
        cpu_access(fd, handle, 1, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);
    check_zero(ptr, 2 * PAGE_BYTES);
    memset(ptr, 0x5a, PAGE_BYTES);
    memset(ptr + PAGE_BYTES, 0xa5, PAGE_BYTES);
    sub = map_bo(fd, handle, PAGE_BYTES, PAGE_BYTES);
    CHECK(sub[0] == 0xa5);
    CHECK(munmap(sub, PAGE_BYTES) == 0);
    if (domain == GPGPU_ACCEL_DOMAIN_SYSTEM)
        cpu_access(fd, handle, 0, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);

    /* 子进程继承 VMA；handle/file 关闭不应提前释放其 backing。 */
    if (domain == GPGPU_ACCEL_DOMAIN_SYSTEM)
        cpu_access(fd, handle, 1, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(fd);
        CHECK(ptr[0] == 0x5a && ptr[PAGE_BYTES] == 0xa5);
        ptr[PAGE_BYTES] = 0x79;
        CHECK(munmap(ptr, 2 * PAGE_BYTES) == 0);
        _exit(0);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(ptr[PAGE_BYTES] == 0x79);
    if (domain == GPGPU_ACCEL_DOMAIN_SYSTEM)
        cpu_access(fd, handle, 0, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);
    close_bo(fd, handle);
    close(fd);
    CHECK(ptr[0] == 0x5a);
    ptr[0] = 0x37;
    CHECK(ptr[0] == 0x37);
    CHECK(munmap(ptr, 2 * PAGE_BYTES) == 0);

    /* 重复分配释放，尤其验证 VRAM 不向下一个 owner 泄露旧内容。 */
    fd = open(node, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    for (unsigned int n = 0; n < 8; n++) {
        handle = create_bo(fd, domain, 2 * PAGE_BYTES);
        ptr = map_bo(fd, handle, 2 * PAGE_BYTES, 0);
        if (domain == GPGPU_ACCEL_DOMAIN_SYSTEM)
            cpu_access(fd, handle, 1, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);
        check_zero(ptr, 2 * PAGE_BYTES);
        memset(ptr, 0xee, 2 * PAGE_BYTES);
        if (domain == GPGPU_ACCEL_DOMAIN_SYSTEM)
            cpu_access(fd, handle, 0, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);
        CHECK(munmap(ptr, 2 * PAGE_BYTES) == 0);
        close_bo(fd, handle);
    }
    close(fd);
    printf("GEM domain=%u：清零/子范围/fork/handle及fd先关闭/复用通过\n", domain);
}

/* 分开验证长度/溢出/domain与映射权限：fake offset不能跨file授权，
 * CPU映射不能越界、私有或可执行；未实现的VRAM PRIME必须明确拒绝。
 * 失败后再建小BO，防止测试只检查“拒绝”而漏掉资源状态被损坏。 */
static void negative_test(const char *node)
{
    int fd = open(node, O_RDWR | O_CLOEXEC);
    int other = open(node, O_RDWR | O_CLOEXEC);
    struct drm_gpgpu_bo_create bad = {
        HEADER(struct drm_gpgpu_bo_create), .bytes = PAGE_BYTES,
        .domain = GPGPU_ACCEL_DOMAIN_SYSTEM,
    };
    uint32_t handle;
    uint64_t offset;
    void *ptr;
    CHECK(fd >= 0 && other >= 0);
    bad.bytes = 0;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bad) == -1);
    bad.bytes = PAGE_BYTES + 1;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bad) == -1);
    bad.bytes = UINT64_MAX - (PAGE_BYTES - 1);
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bad) == -1);
    bad.bytes = PAGE_BYTES;
    bad.domain = 999;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bad) == -1);
    bad.domain = GPGPU_ACCEL_DOMAIN_SYSTEM;
    bad.reserved = 1;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bad) == -1 && errno == EINVAL);
    bad.reserved = 0;
    bad.flags = 1;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bad) == -1 && errno == EINVAL);

    handle = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, PAGE_BYTES);
    offset = mmap_offset(fd, handle);
    /* 同一个 offset 并不是全局授权；未持有 handle 的另一个 file 不能 mmap。 */
    ptr = mmap(NULL, PAGE_BYTES, PROT_READ, MAP_SHARED, other, (off_t)offset);
    CHECK(ptr == MAP_FAILED);
    ptr = mmap(NULL, 2 * PAGE_BYTES, PROT_READ, MAP_SHARED, fd, (off_t)offset);
    CHECK(ptr == MAP_FAILED);
    ptr = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_EXEC, MAP_SHARED, fd, (off_t)offset);
    CHECK(ptr == MAP_FAILED);
    ptr = mmap(NULL, PAGE_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, (off_t)offset);
    CHECK(ptr == MAP_FAILED);
    ptr = map_bo(fd, handle, PAGE_BYTES, 0);
    CHECK(mprotect(ptr, PAGE_BYTES, PROT_READ | PROT_EXEC) == -1);
    CHECK(munmap(ptr, PAGE_BYTES) == 0);
    {
        struct drm_gpgpu_bo_info info = {
            HEADER(struct drm_gpgpu_bo_info), .handle = handle,
        };
        CHECK(ioctl(other, DRM_IOCTL_GPGPU_BO_INFO, &info) == -1);
        CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_INFO, &info) == 0);
        CHECK(info.bytes == PAGE_BYTES && info.domain == GPGPU_ACCEL_DOMAIN_SYSTEM);
    }
    close_bo(fd, handle);
    handle = create_bo(fd, GPGPU_ACCEL_DOMAIN_VRAM, PAGE_BYTES);
    {
        struct drm_prime_handle prime = { .handle = handle, .flags = DRM_RDWR };
        CHECK(ioctl(fd, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime) == -1);
    }
    close_bo(fd, handle);
    /* 整块显存分配一定超出扣除 guard 后的可用区，失败后小对象仍应可创建。 */
    bad = (struct drm_gpgpu_bo_create) {
        HEADER(struct drm_gpgpu_bo_create), .bytes = 64ULL << 20,
        .domain = GPGPU_ACCEL_DOMAIN_VRAM,
    };
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &bad) == -1);
    handle = create_bo(fd, GPGPU_ACCEL_DOMAIN_VRAM, PAGE_BYTES);
    close_bo(fd, handle);
    close(other);
    close(fd);
    puts("负向：参数/配额/跨file权限/越界mmap/VRAM导出拒绝通过");
}

/* 两个真实64MiB SYSTEM对象达到file预算，第三个小对象应失败；
 * 关闭前两者后小对象应成功，验证计费可回收而不只是常量写对。 */
static void quota_test(const char *node)
{
    int fd = open(node, O_RDWR | O_CLOEXEC);
    uint32_t handles[2];
    struct drm_gpgpu_bo_create req = {
        HEADER(struct drm_gpgpu_bo_create), .bytes = PAGE_BYTES,
        .domain = GPGPU_ACCEL_DOMAIN_SYSTEM,
    };
    CHECK(fd >= 0);
    /* 当前策略：单BO 64MiB、每file 128MiB。对象实际驻留，不靠虚假成功计费。 */
    handles[0] = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, 64ULL << 20);
    handles[1] = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, 64ULL << 20);
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &req) == -1);
    close_bo(fd, handles[0]);
    close_bo(fd, handles[1]);
    handles[0] = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, PAGE_BYTES);
    close_bo(fd, handles[0]);
    close(fd);
    puts("配额：达到每file上限后拒绝，释放后恢复分配通过");
}

static void bad_header(int fd, unsigned long command, const void *request, size_t bytes)
{
    uint32_t *copy = malloc(bytes);
    CHECK(copy != NULL);
    for (unsigned int word = 0; word < 4; word++) {
        memcpy(copy, request, bytes);
        /* 分别破坏 size/version/flags/reserved，不能把别的字段错误当作证据。 */
        copy[word]++;
        CHECK(ioctl(fd, command, copy) == -1 && errno == EINVAL);
    }
    free(copy);
}

/* 用合法对象分别破坏公共头字段与CPU_PREP/FINI配对条件，
 * 每次只改变一个条件，避免本想测reserved却因为坏handle提前失败。 */
static void uapi_test(const char *node)
{
    int fd = open(node, O_RDWR | O_CLOEXEC);
    uint32_t handle;
    struct drm_gpgpu_bo_create create = {
        HEADER(struct drm_gpgpu_bo_create), .bytes = PAGE_BYTES,
        .domain = GPGPU_ACCEL_DOMAIN_SYSTEM,
    };
    struct drm_gpgpu_bo_info info = { HEADER(struct drm_gpgpu_bo_info) };
    struct drm_gpgpu_bo_mmap_offset offset = {
        HEADER(struct drm_gpgpu_bo_mmap_offset),
    };
    struct drm_gpgpu_cpu_access cpu = {
        HEADER(struct drm_gpgpu_cpu_access), .access = GPGPU_ACCEL_CPU_READ,
    };
    CHECK(fd >= 0);
    handle = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, PAGE_BYTES);
    info.handle = offset.handle = cpu.handle = handle;
    bad_header(fd, DRM_IOCTL_GPGPU_BO_CREATE, &create, sizeof(create));
    bad_header(fd, DRM_IOCTL_GPGPU_BO_INFO, &info, sizeof(info));
    bad_header(fd, DRM_IOCTL_GPGPU_BO_MMAP_OFFSET, &offset, sizeof(offset));
    bad_header(fd, DRM_IOCTL_GPGPU_CPU_PREP, &cpu, sizeof(cpu));
    bad_header(fd, DRM_IOCTL_GPGPU_CPU_FINI, &cpu, sizeof(cpu));
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_CPU_FINI, &cpu) == -1);
    cpu.access = 0;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_CPU_PREP, &cpu) == -1);
    cpu.access = 0x80;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_CPU_PREP, &cpu) == -1);
    cpu.access = GPGPU_ACCEL_CPU_READ;
    cpu.timeout_ns = UINT64_MAX;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_CPU_PREP, &cpu) == -1);
    cpu.timeout_ns = 1000000000ULL;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_CPU_PREP, &cpu) == 0);
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_CPU_PREP, &cpu) == -1);
    cpu.timeout_ns = 0;
    CHECK(ioctl(fd, DRM_IOCTL_GPGPU_CPU_FINI, &cpu) == 0);
    close_bo(fd, handle);
    close(fd);
    puts("UAPI：五个ioctl的长度/版本/标志/reserved及CPU配对负向通过");
}

/* UNIX socket 用 SCM_RIGHTS 传 fd，而不是把仅在发送进程有效的整数传过去。 */
static void send_fd(int sock, int fd)
{
    char byte = 1;
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes) };
    struct cmsghdr *cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(fd));
    memcpy(CMSG_DATA(cmsg), &fd, sizeof(fd));
    CHECK(sendmsg(sock, &msg, 0) == 1);
}

static int receive_fd(int sock)
{
    char byte;
    int fd;
    union { struct cmsghdr align; char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct iovec iov = { .iov_base = &byte, .iov_len = 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes) };
    struct cmsghdr *cmsg;
    CHECK(recvmsg(sock, &msg, MSG_CMSG_CLOEXEC) == 1);
    CHECK(!(msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)));
    cmsg = CMSG_FIRSTHDR(&msg);
    CHECK(cmsg && cmsg->cmsg_level == SOL_SOCKET && cmsg->cmsg_type == SCM_RIGHTS);
    CHECK(cmsg->cmsg_len == CMSG_LEN(sizeof(fd)));
    memcpy(&fd, CMSG_DATA(cmsg), sizeof(fd));
    return fd;
}

/* 先验证同设备自导入快路径，再向子进程传fd并由另两块设备导入。
 * 提前关原handle、最后保留VMA，分别检查fd/attachment/VMA独立保活，
 * 不能把复制一份数据或仅同设备自导入当成跨设备共享。 */
static void prime_test(const char *node, const char *second_node, const char *third_node)
{
    int fd = open(node, O_RDWR | O_CLOEXEC), sockets[2], prime, status;
    uint32_t handle;
    unsigned char *ptr;
    pid_t child;
    CHECK(fd >= 0);
    handle = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, 2 * PAGE_BYTES);
    prime = export_bo(fd, handle);
    /* 同设备重复导入应重用同一个 GEM handle，不能重复计费或多释放一次。 */
    CHECK(import_bo(fd, prime) == handle);
    CHECK(import_bo(fd, prime) == handle);
    close_bo(fd, handle);
    close(fd);
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
    fflush(NULL);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        int received, first, second;
        uint32_t a, b;
        close(prime);
        close(sockets[0]);
        received = receive_fd(sockets[1]);
        first = open(second_node, O_RDWR | O_CLOEXEC);
        second = open(third_node, O_RDWR | O_CLOEXEC);
        CHECK(first >= 0 && second >= 0);
        a = import_bo(first, received);
        b = import_bo(second, received);
        /* 设备0导出、设备1/2导入，确实产生两个不同设备的 attachment。
         * 若向设备0自导入，DRM 快路径仅增加原对象引用，不会创建 attachment。
         */
        ptr = map_bo(second, b, 2 * PAGE_BYTES, 0);
        cpu_access(second, b, 1, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);
        check_zero(ptr, 2 * PAGE_BYTES);
        memset(ptr, 0x6d, 2 * PAGE_BYTES);
        cpu_access(second, b, 0, GPGPU_ACCEL_CPU_READ | GPGPU_ACCEL_CPU_WRITE);
        {
            unsigned char *sub = map_bo(second, b, PAGE_BYTES, PAGE_BYTES);
            unsigned char *shared = map_bo(first, a, 2 * PAGE_BYTES, 0);
            cpu_access(first, a, 1, GPGPU_ACCEL_CPU_READ);
            CHECK(sub[0] == 0x6d && shared[0] == 0x6d);
            CHECK(shared[2 * PAGE_BYTES - 1] == 0x6d);
            cpu_access(first, a, 0, GPGPU_ACCEL_CPU_READ);
            CHECK(munmap(sub, PAGE_BYTES) == 0);
            CHECK(munmap(shared, 2 * PAGE_BYTES) == 0);
        }
        close_bo(first, a);
        close_bo(second, b);
        close(first);
        close(second);
        close(received);
        CHECK(ptr[0] == 0x6d && ptr[2 * PAGE_BYTES - 1] == 0x6d);
        CHECK(munmap(ptr, 2 * PAGE_BYTES) == 0);
        close(sockets[1]);
        _exit(0);
    }
    close(sockets[1]);
    send_fd(sockets[0], prime);
    close(sockets[0]);
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    /* dma-buf CPU访问协议检查缓存可见性；没有GPU fence时不虚构异步冲突测试。 */
    dmabuf_sync(prime, DMA_BUF_SYNC_START | DMA_BUF_SYNC_READ);
    ptr = mmap(NULL, 2 * PAGE_BYTES, PROT_READ, MAP_SHARED, prime, 0);
    CHECK(ptr != MAP_FAILED);
    for (size_t i = 0; i < 2 * PAGE_BYTES; i++)
        CHECK(ptr[i] == 0x6d);
    CHECK(munmap(ptr, 2 * PAGE_BYTES) == 0);
    dmabuf_sync(prime, DMA_BUF_SYNC_END | DMA_BUF_SYNC_READ);
    close(prime);
    puts("PRIME：SCM_RIGHTS/原handle关闭/双设备导入/CPU sync/引用延长通过");
}

static void inject_once(const char *parameter)
{
    char path[160];
    int fd;
    CHECK(snprintf(path, sizeof(path), "/sys/module/gpgpu_accel/parameters/%s",
                   parameter) < (int)sizeof(path));
    fd = open(path, O_WRONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(write(fd, "0\n", 2) == 2);
    close(fd);
}

/* 一次性分配失败后立刻重试必须恢复；PRIME故意在attach/map后失败，
 * 才能检查已建立资源的unmap/detach退回，而不只是失败于第一个kzalloc。 */
static void failure_test(const char *node, const char *import_node)
{
    int fd = open(node, O_RDWR | O_CLOEXEC);
    int importer = open(import_node, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0 && importer >= 0);
    for (uint32_t domain = GPGPU_ACCEL_DOMAIN_SYSTEM;
         domain <= GPGPU_ACCEL_DOMAIN_VRAM; domain++) {
        struct drm_gpgpu_bo_create req = {
            HEADER(struct drm_gpgpu_bo_create), .bytes = PAGE_BYTES, .domain = domain,
        };
        uint32_t handle;
        inject_once("fail_alloc_after");
        CHECK(ioctl(fd, DRM_IOCTL_GPGPU_BO_CREATE, &req) == -1 && errno == ENOMEM);
        handle = create_bo(fd, domain, PAGE_BYTES);
        close_bo(fd, handle);
    }
    for (unsigned int attempt = 0; attempt < 8; attempt++) {
        uint32_t handle = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, PAGE_BYTES);
        int prime = export_bo(fd, handle);
        struct drm_prime_handle req = { .fd = prime };
        unsigned char *ptr;
        close_bo(fd, handle);
        /* 失败注入点在 attach/map 之后：必须撤销已建立的 DMA 映射和引用。 */
        inject_once("fail_import_after");
        CHECK(ioctl(importer, DRM_IOCTL_PRIME_FD_TO_HANDLE, &req) == -1 && errno == ENOMEM);
        handle = import_bo(importer, prime);
        ptr = map_bo(importer, handle, PAGE_BYTES, 0);
        cpu_access(importer, handle, 1, GPGPU_ACCEL_CPU_READ);
        check_zero(ptr, PAGE_BYTES);
        cpu_access(importer, handle, 0, GPGPU_ACCEL_CPU_READ);
        CHECK(munmap(ptr, PAGE_BYTES) == 0);
        close_bo(importer, handle);
        close(prime);
    }
    close(importer);
    close(fd);
    puts("故障注入：SYSTEM/VRAM分配、attach/map后导入失败及恢复通过");
}

static void binding_write(const char *operation, const char *bdf)
{
    char path[160];
    int fd;
    CHECK(snprintf(path, sizeof(path), "/sys/bus/pci/drivers/gpgpu_accel/%s",
                   operation) < (int)sizeof(path));
    fd = open(path, O_WRONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    CHECK(write(fd, bdf, strlen(bdf)) == (ssize_t)strlen(bdf));
    close(fd);
}

/* 从accel class符号链接发现真实BDF，不按设备编号猜PCI地址。
 * exporter解绑时importer仍PREP、VRAM VMA仍在：FINI不能假成功，旧BAR
 * 访问必须SIGBUS；释放最后引用后rebind并创建新BO证明恢复。 */
static void unplug_test(const char *node, const char *import_node)
{
    char path[256], target[1024], bdf[32];
    const char *name = strrchr(node, '/');
    ssize_t length;
    int fd = open(node, O_RDWR | O_CLOEXEC);
    int importer = open(import_node, O_RDWR | O_CLOEXEC);
    int prime, status;
    uint32_t system, vram, imported;
    volatile unsigned char *ptr;
    pid_t child;
    struct drm_gpgpu_cpu_access fini = {
        HEADER(struct drm_gpgpu_cpu_access), .access = GPGPU_ACCEL_CPU_WRITE,
    };
    CHECK(fd >= 0 && importer >= 0 && name != NULL);
    CHECK(snprintf(path, sizeof(path), "/sys/class/accel/%s/device", name + 1)
          < (int)sizeof(path));
    length = readlink(path, target, sizeof(target) - 1);
    CHECK(length > 0 && length < (ssize_t)sizeof(target) - 1);
    target[length] = 0;
    name = strrchr(target, '/');
    CHECK(name != NULL && strlen(name + 1) < sizeof(bdf));
    strcpy(bdf, name + 1);

    system = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, PAGE_BYTES);
    vram = create_bo(fd, GPGPU_ACCEL_DOMAIN_VRAM, PAGE_BYTES);
    prime = export_bo(fd, system);
    imported = import_bo(importer, prime);
    ptr = map_bo(fd, vram, PAGE_BYTES, 0);
    CHECK(ptr[0] == 0);
    cpu_access(importer, imported, 1, GPGPU_ACCEL_CPU_WRITE);

    /* exporter 消失但 importer/prime/VMA 还活着；不能让 FINI 假报同步完成。 */
    binding_write("unbind", bdf);
    fini.handle = imported;
    CHECK(ioctl(importer, DRM_IOCTL_GPGPU_CPU_FINI, &fini) == -1 && errno == ENODEV);
    fflush(NULL);
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        volatile unsigned char value = ptr[0];
        (void)value;
        _exit(1);
    }
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGBUS);
    close_bo(importer, imported);
    close(importer);
    close(prime);
    close(fd);
    CHECK(munmap((void *)ptr, PAGE_BYTES) == 0);
    binding_write("bind", bdf);
    fd = open(node, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    system = create_bo(fd, GPGPU_ACCEL_DOMAIN_SYSTEM, PAGE_BYTES);
    close_bo(fd, system);
    close(fd);
    puts("解绑：exporter FINI拒绝假成功/旧VRAM VMA SIGBUS/最后引用回收/重新绑定通过");
}

int main(int argc, char **argv)
{
    if (argc != 4) {
        fprintf(stderr, "用法: %s 导出节点 导入节点1 导入节点2\n", argv[0]);
        return 2;
    }
    CHECK(strcmp(argv[1], argv[2]) != 0);
    CHECK(strcmp(argv[1], argv[3]) != 0 && strcmp(argv[2], argv[3]) != 0);
    domain_test(argv[1], GPGPU_ACCEL_DOMAIN_SYSTEM);
    domain_test(argv[1], GPGPU_ACCEL_DOMAIN_VRAM);
    negative_test(argv[1]);
    uapi_test(argv[1]);
    quota_test(argv[1]);
    prime_test(argv[1], argv[2], argv[3]);
    failure_test(argv[1], argv[2]);
    unplug_test(argv[1], argv[2]);
    puts("阶段 3B GEM/PRIME 验收通过");
    return 0;
}
