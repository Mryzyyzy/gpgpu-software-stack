/* SPDX-License-Identifier: MIT */
/* 真guest验证：只使用公开QUERY与runtime，不读设备内部结构或宿主指针。
 * 每个错误用例独立open，避免一次故障后的LOST状态污染下一题。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <drm/gpgpu_accel.h>
#include "gpgpu.h"
#include "../../include/compute/gpgpu_kernel_abi.h"
#define HDR(x) .size=sizeof(x),.version=GPGPU_ACCEL_UAPI_VERSION
#define REQUIRE(x) do{if(!(x)){fprintf(stderr,"5A1 line %d: %s\n",__LINE__,#x);exit(1);}}while(0)
#define OK(x) REQUIRE((x)==GPGPU_STATUS_OK)
static void wait_ok(gpgpu_device *d,gpgpu_job j){OK(gpgpuWait(d,j,UINT64_MAX));}
static void probe(int only)
{
    int fd=open("/dev/accel/accel0",O_RDWR);REQUIRE(fd>=0);
    struct drm_gpgpu_query q={HDR(q)};
    struct drm_gpgpu_memory_info m={HDR(m)};
    struct drm_gpgpu_compute_info c={HDR(c)};
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_QUERY,&q));
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_MEMORY_INFO,&m));
    printf("5A1_MEMORY vram=%llu max_bo=%llu file=%llu system=%llu gpuva_bits=%u runtime_window=2147483648 managed_max=1048576\n",
        (unsigned long long)m.vram_bytes,(unsigned long long)m.max_vram_bo,
        (unsigned long long)m.file_bytes,(unsigned long long)m.system_bytes,q.gpuva_bits);
    if(!(q.accel_caps&GPGPU_ACCEL_CAP_KERNEL_CONTRACT)) {
        REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_COMPUTE_INFO,&c)<0);
        puts("5A1_CAPABILITY=UNSUPPORTED");close(fd);REQUIRE(only);return;
    }
    REQUIRE(!ioctl(fd,DRM_IOCTL_GPGPU_COMPUTE_INFO,&c));
    REQUIRE(c.kernel_abi==0x10000 && (c.backend==1 || c.backend==2) && c.builtin_mask==GPGPU_KERNEL_BUILTIN_MASK && c.fast_mask==GPGPU_KERNEL_FAST_MASK);
    REQUIRE(c.package_limit==4096 && c.scratch_limit==262144);
    printf("5A1_COMPUTE abi=%#x builtin=%llu fast=%llu package=%u scratch=%u\n",c.kernel_abi,
        (unsigned long long)c.builtin_mask,(unsigned long long)c.fast_mask,c.package_limit,c.scratch_limit);
    c.reserved=1;REQUIRE(ioctl(fd,DRM_IOCTL_GPGPU_COMPUTE_INFO,&c)<0);
    close(fd);
}
static void run_case(unsigned which)
{
    gpgpu_device *d;gpgpu_buffer *code,*args,*data;gpgpu_job j;
    uint8_t package[84];uint64_t slots[8]={0};uint32_t value=41;
    OK(gpgpuOpen(&d));OK(gpgpuMalloc(d,4096,&code));OK(gpgpuMalloc(d,4096,&args));OK(gpgpuMalloc(d,4096,&data));
    gpgpu_kernel_add1_package(package);
    /* 独立的设备负例，不只运行共享C校验器：坏头/坏正文实际进入GPU队列。 */
    if(which==1)package[8]=2;
    if(which==2)package[20]=99;
    if(which==3)package[32]=1;
    if(which==4)gpgpu_kernel_put32(package+16,UINT32_MAX);
    if(which==5)package[68]^=1;
    if(which==6)slots[1]=1;
    if(which==7)slots[0]=UINT64_C(0x100000000);
    /* case8不含头，证明开启契约后普通RV32仍由builtin运行。 */
    OK(gpgpuMemcpyH2D(code,0,package+(which==8?64:0),which==8?20:84,&j));wait_ok(d,j);
    OK(gpgpuMemcpyH2D(args,0,slots,64,&j));wait_ok(d,j);
    OK(gpgpuMemcpyH2D(data,0,&value,4,&j));wait_ok(d,j);
    gpgpu_launch_info launch={.kernel=code,.args=args,.args_size=64,.grid={1,1,1},.block={1,1,1},.address_arg_mask=which==7?0:1};
    launch.arg_bindings[0].buffer=data;
    if(which==7)launch.arg_bindings[0].buffer=NULL;
    gpgpu_status status=gpgpuLaunchKernel(d,&launch,&j);
    if(status==GPGPU_STATUS_OK)status=gpgpuWait(d,j,UINT64_MAX);
    if(which==0 || which==8) {
        REQUIRE(status==GPGPU_STATUS_OK);
        OK(gpgpuMemcpyD2H(&value,data,0,4,&j));wait_ok(d,j);REQUIRE(value==42);
    } else REQUIRE(status!=GPGPU_STATUS_OK);
    gpgpuClose(d);printf("5A1_CASE %u PASS\n",which);
}
int main(int argc,char **argv)
{
    int only=argc==2&&!strcmp(argv[1],"--probe-only");probe(only);
    if(only)return 0;
    for(unsigned i=0;i<9;i++)run_case(i);
    puts("5A1_GUEST=PASS");return 0;
}
