/* SPDX-License-Identifier: MIT */
/* 纯host规划算法验证，不把容量估计当设备性能证据。构造闭区间相交、
 * 无交集、乱序、预算不足及溢出，确认失败不发布半成品offset。 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../include/gpgpu_stream.h"
int main(void)
{
    gpgpu_stream_options o= {
        .buffers=1,.cache=1
    };
    gpgpu_tile_plan p;
    for (unsigned fmt=1;fmt<=6;fmt++)for (unsigned buffers=1;buffers<=2;buffers++) {
        o.buffers=buffers;
        assert(!gpgpuPlanTiles(fmt,1,4097,4097,64U<<20,64U<<20,64U<<20,32U<<20,&o,&p));
        assert(p.m==1&&p.n<=32&&p.k%32==0&&p.device_workspace<1U<<20);
        assert(p.buffers==buffers&&p.host_workspace<1U<<20);
        assert(!gpgpuPlanTiles(fmt,7,65,259,64U<<20,64U<<20,64U<<20,32U<<20,&o,&p));
        assert(p.m<=4&&p.n<=8);
    }
    assert(gpgpuPlanTiles(6,1,4097,4097,1U<<20,64U<<20,64U<<20,32U<<20,&o,&p)==GPGPU_STATUS_NO_MEMORY);
    assert(gpgpuPlanTiles(0,1,1,1,64U<<20,64U<<20,64U<<20,32U<<20,&o,&p)==GPGPU_STATUS_INVALID);
    o.buffers=3;
    assert(gpgpuPlanTiles(1,1,1,1,64U<<20,64U<<20,64U<<20,32U<<20,&o,&p)==GPGPU_STATUS_INVALID);
    gpgpu_activation a[]= {
       {
            128,99,0,1
        }, {
            640,99,1,2
        }, {
            128,99,2,3
        }
    };
    uint64_t peak;
    assert(!gpgpuPlanActivations(a,3,0,4096,&peak)&&peak==896);
    assert(!gpgpuPlanActivations(a,3,1,4096,&peak)&&peak==768&&a[2].offset==0&&a[1].offset==128);
    gpgpu_activation old[3];
    memcpy(old,a,sizeof(a));
    assert(gpgpuPlanActivations(a,3,1,767,&peak)==GPGPU_STATUS_NO_MEMORY&&!memcmp(old,a,sizeof(a)));
    a[0].bytes=UINT64_MAX;
    assert(gpgpuPlanActivations(a,3,1,UINT64_MAX,&peak)==GPGPU_STATUS_INVALID);
    a[0]=(gpgpu_activation) {
        128,0,4,3
    };
    assert(gpgpuPlanActivations(a,3,1,4096,&peak)==GPGPU_STATUS_INVALID);
    puts("5A56_PLAN=PASS tile-budget/tail/overflow/closed-lifetime/atomic-failure");
}
