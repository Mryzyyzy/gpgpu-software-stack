/* SPDX-License-Identifier: MIT */
/* 真实Linux guest验收：普通runtime -> SUBMIT -> 原syncobj/fence -> WAIT。
 * 不调用设备内部函数；reference使用double标量运算/libm，独立于RV32代码。
 * 每项重新open，所有代码/参数/数据BO的生存期覆盖异步job完成。 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <math.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "gpgpu.h"
#include "../../include/uapi/drm/gpgpu_accel.h"
#include "../../include/compute/gpgpu_kernel_abi.h"
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr,"5A23 line %d: %s\n",__LINE__,#x); exit(1); } } while (0)
#define OK(x) REQUIRE((x)==GPGPU_STATUS_OK)

static void wait_job(gpgpu_device *d, gpgpu_job j)
{
    /* 用既有WAIT而不是轮询设备私有完成位，证明fast沿用原fence。 */
    OK(gpgpuWait(d,j,UINT64_MAX));
}
static void upload(gpgpu_device *d, gpgpu_buffer *b, const void *data, size_t size)
{
    gpgpu_job j;
    OK(gpgpuMemcpyH2D(b,0,data,size,&j)); wait_job(d,j);
}
static void probe(void)
{
    int fd=open("/dev/accel/accel0",O_RDWR);
    struct drm_gpgpu_compute_info info={.size=sizeof(info),.version=1};
    REQUIRE(fd>=0 && !ioctl(fd,DRM_IOCTL_GPGPU_COMPUTE_INFO,&info));
    REQUIRE(info.kernel_abi==0x10000 && (info.builtin_mask&0x1007)==0x1007 && (info.fast_mask&0x1006)==0x1006);
    REQUIRE(info.backend==1 || info.backend==2);
    printf("5A23_BACKEND=%u builtin=%llx fast=%llx\n",info.backend,
        (unsigned long long)info.builtin_mask,(unsigned long long)info.fast_mask);
    close(fd);
}

static void matrix(unsigned id, unsigned m, unsigned n, unsigned k)
{
    gpgpu_device *d;
    gpgpu_buffer *code,*args,*a,*b,*c;
    gpgpu_job job;
    uint8_t blob[GPGPU_KERNEL_MAX_PACKAGE_BYTES];
    unsigned as=id==13?m:m*k, bs=id==13?m:k*n, cs=id==13?m:m*n;
    float av[1024],bv[1024],out[1024];
    uint64_t slots[8]={0,0,0,m,n,k,0,0};
    REQUIRE(as<=1024 && bs<=1024 && cs<=1024);
    /* 非整齐尺寸和有符号输入，避免全1矩阵/常量输出掩盖索引错误。 */
    for (unsigned i=0;i<as;i++) av[i]=((int)(i%13)-6)*0.125f;
    for (unsigned i=0;i<bs;i++) bv[i]=((int)(i%11)-5)*0.25f;
    OK(gpgpuOpen(&d));
    OK(gpgpuMalloc(d,4096,&code));OK(gpgpuMalloc(d,4096,&args));
    OK(gpgpuMalloc(d,4096,&a));OK(gpgpuMalloc(d,4096,&b));OK(gpgpuMalloc(d,4096,&c));
    unsigned length=gpgpu_kernel_package(id,blob);REQUIRE(length);
    upload(d,code,blob,length);upload(d,args,slots,64);
    upload(d,a,av,as*4);upload(d,b,bv,bs*4);
    gpgpu_launch_info launch={.kernel=code,.args=args,.args_size=64,
        .grid={1,1,1},.block={1,1,1},.max_cycles=1000000,.address_arg_mask=7};
    /* 地址通过runtime BO绑定重定位，绝不把guest CPU指针直接塞给GPU。 */
    launch.arg_bindings[0].buffer=a;launch.arg_bindings[1].buffer=b;launch.arg_bindings[2].buffer=c;
    OK(gpgpuLaunchKernel(d,&launch,&job));wait_job(d,job);
    OK(gpgpuMemcpyD2H(out,c,0,cs*4,&job));wait_job(d,job);
    double max_error=0;
    for (unsigned i=0;i<cs;i++) {
        double reference=0;
        if (id==13) reference=(double)av[i]+bv[i];
        else for (unsigned z=0;z<k;z++) reference+=(double)av[(i/n)*k+z]*bv[z*n+i%n];
        double error=fabs((double)out[i]-reference);
        REQUIRE(isfinite(out[i]) && error<=1e-5+1e-4*fabs(reference));
        if(error>max_error)max_error=error;
    }
    printf("5A23_CASE id=%u shape=%u,%u,%u error=%.9g PASS\n",id,m,n,k,max_error);
    gpgpuClose(d);
}

static void math_case(void)
{
    gpgpu_device *d;gpgpu_buffer *code,*args,*input,*output,*stack;gpgpu_job job;
    uint8_t binary[4096];uint64_t slots[8]={0,0,0,7,0,0,0,0};
    float in[]={-10,-3,-1,0,0.5f,3,10},out[15];
    FILE *f=fopen("/gpgpu-math.bin","rb");REQUIRE(f);
    size_t bytes=fread(binary,1,sizeof(binary),f);REQUIRE(bytes && bytes<sizeof(binary));fclose(f);
    OK(gpgpuOpen(&d));OK(gpgpuMalloc(d,4096,&code));OK(gpgpuMalloc(d,4096,&args));
    OK(gpgpuMalloc(d,4096,&input));OK(gpgpuMalloc(d,4096,&output));OK(gpgpuMalloc(d,4096,&stack));
    upload(d,code,binary,bytes);upload(d,args,slots,64);upload(d,input,in,sizeof(in));
    gpgpu_launch_info launch={.kernel=code,.args=args,.args_size=64,
        .grid={1,1,1},.block={1,1,1},.max_cycles=1000000,.address_arg_mask=7};
    launch.arg_bindings[0].buffer=input;launch.arg_bindings[1].buffer=output;launch.arg_bindings[2].buffer=stack;
    OK(gpgpuLaunchKernel(d,&launch,&job));wait_job(d,job);
    OK(gpgpuMemcpyD2H(out,output,0,sizeof(out),&job));wait_job(d,job);
    double sum=0;
    for(unsigned i=0;i<7;i++) {
        double e=exp((double)in[i]),s=in[i]/(1+exp(-(double)in[i]));sum+=in[i];
        REQUIRE(fabs(out[2*i]-e)<=5e-5+5e-4*fabs(e));
        REQUIRE(fabs(out[2*i+1]-s)<=5e-5+5e-4*fabs(s));
    }
    REQUIRE(fabs(out[14]-sum)<1e-5);
    puts("5A23_MATH exp/silu/sum PASS (fast模式显式fallback)");
    gpgpuClose(d);
}
int main(void)
{
    probe();matrix(13,37,0,0);matrix(3,5,1,7);matrix(2,8,8,8);math_case();
    puts("5A23_GUEST=PASS");return 0;
}
