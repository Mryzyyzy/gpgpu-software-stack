// SPDX-License-Identifier: MIT
/* 5P真实guest：大storage不全量映射；高位offset通过view交给原有COPY/COMPUTE。
 * 本测试没有用CPU修改显存替代GPU计算，期望42来自真实RV32加一程序。 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <drm/gpgpu_accel.h>
#include "gpgpu.h"
#define HEADER(x) .size=sizeof(x), .version=GPGPU_ACCEL_UAPI_VERSION
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"5P失败 line=%d: %s\n",__LINE__,#x); exit(1); } } while(0)
#define OK(x) CHECK((x)==GPGPU_STATUS_OK)
#define P 4096U
static const uint32_t add_one[]={0x00052283,0x0002a303,0x00130313,0x0062a023,0x00100073};
static void wait_job(gpgpu_device *d, gpgpu_job j) { OK(gpgpuWait(d,j,UINT64_MAX)); }

int main(int argc, char **argv)
{
    int fd=open("/dev/accel/accel0",O_RDWR); CHECK(fd>=0);
    struct drm_gpgpu_memory_info info={HEADER(info)};
    CHECK(!ioctl(fd,DRM_IOCTL_GPGPU_MEMORY_INFO,&info));
    CHECK(info.zero_chunk_bytes==(2U<<20));
    CHECK(info.access_words==info.vram_bytes/P/32);
    /* QUERY输出不能反向作为输入，SYSTEM限额不随显存容量无限放大。 */
    struct drm_gpgpu_memory_info bad={HEADER(bad),.vram_bytes=1};
    CHECK(ioctl(fd,DRM_IOCTL_GPGPU_MEMORY_INFO,&bad)<0);
    struct drm_gpgpu_bo_create huge={HEADER(huge),.bytes=(64U<<20)+P,
        .domain=GPGPU_ACCEL_DOMAIN_SYSTEM};
    CHECK(ioctl(fd,DRM_IOCTL_GPGPU_BO_CREATE,&huge)<0 && !huge.handle);
    printf("5P_CAPACITY bytes=%llu words=%u\n",(unsigned long long)info.vram_bytes,info.access_words);
    close(fd);
    gpgpu_device *d; gpgpu_storage *s; gpgpu_buffer *v,*code,*args; gpgpu_job j;
    OK(gpgpuOpen(&d));
    if (argc == 2 && !strcmp(argv[1], "--zero-failure")) {
        /* 宿主设置x-vram-zero-fail-after=1：第二段失败，不能发布半初始化BO。
         * 随后重新分配成功，证明失败节点与配额可回收，一次性注入被消费。 */
        s = (gpgpu_storage *)(uintptr_t)1;
        CHECK(gpgpuStorageAlloc(d,8U<<20,&s)==GPGPU_STATUS_DEVICE_LOST && !s);
        gpgpuClose(d); OK(gpgpuOpen(&d));
        OK(gpgpuStorageAlloc(d,8U<<20,&s));
        OK(gpgpuStorageMap(s,0,P,&v)); uint32_t zero=999;
        OK(gpgpuMemcpyD2H(&zero,v,0,4,&j)); wait_job(d,j); CHECK(!zero);
        OK(gpgpuStorageUnmap(v)); OK(gpgpuStorageFree(s)); gpgpuClose(d);
        puts("5P_ZERO_FAILURE=PASS"); return 0;
    }
    /* 给code/args/staging留余量；8/16GiB配置实际分配大于4GiB的BO。 */
    uint64_t size=info.vram_bytes> (1ULL<<30) ? info.vram_bytes-(32ULL<<20) : info.vram_bytes/2;
    OK(gpgpuStorageAlloc(d,size,&s));
    OK(gpgpuMalloc(d,P,&code)); OK(gpgpuMalloc(d,P,&args));
    OK(gpgpuMemcpyH2D(code,0,add_one,sizeof(add_one),&j)); wait_job(d,j);
    uint64_t positions[]={0,(64ULL<<20), (4ULL<<30), size-P};
    for(unsigned i=0;i<4;i++) {
        uint64_t offset=positions[i]; if(offset>=size) continue;
        OK(gpgpuStorageMap(s,offset,P,&v));
        CHECK(gpgpuStorageFree(s)==GPGPU_STATUS_BUSY);
        uint32_t value=999;
        OK(gpgpuMemcpyD2H(&value,v,0,4,&j)); wait_job(d,j); CHECK(value==0);
        value=41; OK(gpgpuMemcpyH2D(v,0,&value,4,&j)); wait_job(d,j);
        uint64_t zeros[8]={0}; OK(gpgpuMemcpyH2D(args,0,zeros,sizeof(zeros),&j)); wait_job(d,j);
        gpgpu_launch_info launch={.kernel=code,.args=args,.args_size=64,
            .grid={1,1,1},.block={1,1,1},.address_arg_mask=1};
        launch.arg_bindings[0].buffer=v;
        OK(gpgpuLaunchKernel(d,&launch,&j)); wait_job(d,j);
        OK(gpgpuMemcpyD2H(&value,v,0,4,&j)); wait_job(d,j); CHECK(value==42);
        OK(gpgpuStorageUnmap(v));
        /* 重用VA后重绑同片段读42，不能读旧TLB的其他物理页或凭空清零。 */
        OK(gpgpuStorageMap(s,offset,P,&v));
        OK(gpgpuMemcpyD2H(&value,v,0,4,&j)); wait_job(d,j); CHECK(value==42);
        OK(gpgpuStorageUnmap(v));
        printf("5P_HIGH offset=%llu PASS\n",(unsigned long long)offset);
    }
    OK(gpgpuStorageFree(s));
    /* 另开DRM file（独立context/权限），复用物理位置仍必须读零，不能泄漏42。 */
    gpgpu_device *other; OK(gpgpuOpen(&other));
    OK(gpgpuStorageAlloc(other,size,&s));
    OK(gpgpuStorageMap(s,size-P,P,&v)); uint32_t value=999;
    OK(gpgpuMemcpyD2H(&value,v,0,4,&j)); wait_job(other,j); CHECK(!value);
    OK(gpgpuStorageUnmap(v)); OK(gpgpuStorageFree(s));
    gpgpuClose(other);
    gpgpuFree(args); gpgpuFree(code);
    if (argc == 2 && !strcmp(argv[1], "--unbind")) {
        /* view保持引用时解绑，软件对象不能再访问已拆除的BAR。 */
        OK(gpgpuStorageAlloc(d,8U<<20,&s)); OK(gpgpuStorageMap(s,0,P,&v));
        int unbind=open("/sys/bus/pci/drivers/gpgpu_accel/unbind",O_WRONLY);
        CHECK(unbind>=0); CHECK(write(unbind,"0000:00:04.0",12)==12); close(unbind);
        CHECK(gpgpuMemcpyH2D(v,0,&value,4,&j)==GPGPU_STATUS_DEVICE_LOST);
        puts("5P_UNBIND=PASS");
    }
    gpgpuClose(d);
    puts("5P_RUNTIME=PASS");
    return 0;
}
