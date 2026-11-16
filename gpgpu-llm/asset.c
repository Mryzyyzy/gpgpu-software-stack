/* SPDX-License-Identifier: MIT */
/* 小格式只为tiny测试提供可靠输入。解析完整结束之后才可创建GPU对象；
 * CRC不是鉴权，文件身份由外部SHA256 manifest记录。 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "include/gpgpu_tiny_asset.h"
static uint32_t crc32(const unsigned char *p,size_t n)
{
    uint32_t crc=UINT32_MAX;
    for(size_t i=0;i<n;i++){
        crc^=p[i];
        for(unsigned bit=0;bit<8;bit++)crc=(crc>>1)^(0xedb88320U&(0U-(crc&1)));
    }
    return ~crc;
}
void gpgpuTinyFree(gpgpu_tiny_asset *a)
{
    if(!a)return;
    for(unsigned i=0;i<GPGPU_LLM_MAX_WEIGHTS;i++)free((void *)a->weights[i].data);
    free(a);
}
gpgpu_status gpgpuTinyParse(const void *data,size_t bytes,gpgpu_tiny_asset **out)
{
    if(!data||!out)return GPGPU_STATUS_INVALID;
    *out=NULL;
    const unsigned char *p=data;
    if(bytes<76||bytes>(1U<<20)||memcmp(p,"GPGTNY1\0",8)||gpgpu_kernel_le32(p+8)!=1||
       gpgpu_kernel_le32(p+12)!=bytes||gpgpu_kernel_le32(p+20)||
       gpgpu_kernel_le32(p+16)!=crc32(p+24,bytes-24))return GPGPU_STATUS_INVALID;
    gpgpu_tiny_asset *a=calloc(1,sizeof(*a));if(!a)return GPGPU_STATUS_NO_MEMORY;
    /* 不直接memcpy native struct：逐字段从小端读取，不假设host端序或padding。 */
    uint32_t words[12];for(unsigned i=0;i<12;i++)words[i]=gpgpu_kernel_le32(p+24+i*4);
    a->config=(gpgpu_llm_config){words[0],words[1],words[2],words[3],words[4],words[5],
        words[6],words[7],words[8],words[9],words[10],words[11]};
    size_t counts[GPGPU_LLM_MAX_WEIGHTS];uint32_t expected;
    if(gpgpuLlmLayout(&a->config,counts,&expected)!=GPGPU_STATUS_OK)goto invalid;
    a->nweights=gpgpu_kernel_le32(p+72);
    if(a->nweights!=expected)goto invalid;
    size_t cursor=76;
    for(unsigned i=0;i<expected;i++){
        if(cursor>bytes||bytes-cursor<4)goto invalid;
        uint32_t count=gpgpu_kernel_le32(p+cursor);cursor+=4;
        if(count!=counts[i]||count>(bytes-cursor)/4)goto invalid;
        float *values=malloc((size_t)count*4);if(!values){gpgpuTinyFree(a);return GPGPU_STATUS_NO_MEMORY;}
        a->weights[i]=(gpgpu_llm_weight){values,count};
        for(unsigned j=0;j<count;j++){
            uint32_t raw=gpgpu_kernel_le32(p+cursor+j*4);memcpy(values+j,&raw,4);
            if(!isfinite(values[j]))goto invalid;
        }
        cursor+=(size_t)count*4;
    }
    if(cursor!=bytes)goto invalid;
    *out=a;return GPGPU_STATUS_OK;
invalid:
    gpgpuTinyFree(a);return GPGPU_STATUS_INVALID;
}
