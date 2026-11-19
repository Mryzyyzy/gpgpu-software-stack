// SPDX-License-Identifier: MIT
/* 无设备链接契约：共用头文件的新增API在legacy也必须有符号，且明确
 * 返回INVALID。这里不运行GPU、不把拒绝路径当成旧cdev功能验收。 */
#include "gpgpu.h"
#include <assert.h>
#include <stdio.h>

int main(void)
{
    uint64_t args[8]={0};
    gpgpu_launch_info info={0};
    gpgpu_job job={0};
    gpgpu_runtime_profile profile={0};
    assert(gpgpuLaunchValues(NULL,&info,args,&job)==GPGPU_STATUS_INVALID);
    assert(gpgpuLaunchManagedStart(NULL,&info,args,GPGPU_MANAGED_SYSTEM,&job)==GPGPU_STATUS_INVALID);
    assert(gpgpuGetRuntimeProfile(NULL,&profile)==GPGPU_STATUS_INVALID);
    assert(gpgpuSetLaunchCache(NULL,1)==GPGPU_STATUS_INVALID);
    puts("5B56_LEGACY_EXTENSIONS=PASS symbols=4 unsupported=explicit");
    return 0;
}
