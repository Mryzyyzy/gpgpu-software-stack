/* SPDX-License-Identifier: MIT */
/* 真parser的host契约测试：截断、坏CRC、非法配置、数量/范围、NaN、
 * 尾随垃圾。没有GPU时不把这些检查叫作模型执行成功。 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/gpgpu_tiny_asset.h"
static uint32_t crc32(const unsigned char *p,size_t n)
{
    uint32_t c=~0U;
    while(n--){c^=*p++;for(unsigned b=0;b<8;b++)c=(c>>1)^(0xedb88320U&(0U-(c&1)));}
    return ~c;
}
static void checksum(unsigned char *p,size_t n)
{ gpgpu_kernel_put32(p+16,crc32(p+24,n-24)); }
int main(int argc,char **argv)
{
    assert(argc==2);FILE *f=fopen(argv[1],"rb");assert(f);
    assert(!fseek(f,0,SEEK_END));long length=ftell(f);assert(length>76&&length<1048576);
    rewind(f);unsigned char *data=malloc(length+4),*bad=malloc(length+4);assert(data&&bad);
    assert(fread(data,1,length,f)==(size_t)length);fclose(f);
    gpgpu_tiny_asset *a=NULL;assert(!gpgpuTinyParse(data,length,&a));
    assert(a&&a->config.layers==1&&a->nweights==16);gpgpu_llm_config config=a->config;gpgpuTinyFree(a);
    unsigned checks=1;
    for(size_t n=0;n<(size_t)length;n+=31){a=(void *)1;assert(gpgpuTinyParse(data,n,&a)==GPGPU_STATUS_INVALID&&!a);checks++;}
    /* 修改payload后重算CRC，确保不是所有非法配置都被CRC那一关遮住。 */
    const unsigned offsets[]={8,20,24,28,36,40,44,48,52,56,60,64,68,72,76,80};
    for(unsigned i=0;i<sizeof(offsets)/sizeof(offsets[0]);i++){
        memcpy(bad,data,length);gpgpu_kernel_put32(bad+offsets[i],i==15?0x7fc00000U:UINT32_MAX);
        if(offsets[i]>=24)checksum(bad,length);
        assert(gpgpuTinyParse(bad,length,&a)==GPGPU_STATUS_INVALID&&!a);checks++;
    }
    memcpy(bad,data,length);bad[length-1]^=1;assert(gpgpuTinyParse(bad,length,&a)==GPGPU_STATUS_INVALID);checks++;
    memcpy(bad,data,length);memset(bad+length,0,4);gpgpu_kernel_put32(bad+12,length+4);checksum(bad,length+4);
    assert(gpgpuTinyParse(bad,length+4,&a)==GPGPU_STATUS_INVALID);checks++;
    size_t counts[52];uint32_t nweights;
    for(unsigned i=0;i<12;i++){
        gpgpu_llm_config c=config;uint32_t fields[12]={c.layers,c.hidden,c.intermediate,c.vocab,c.heads,c.kv_heads,c.head_dim,c.capacity,c.epsilon_bits,c.theta_bits,c.flags,c.reserved};
        fields[i]=i>=10?1:0;
        c=(gpgpu_llm_config){fields[0],fields[1],fields[2],fields[3],fields[4],fields[5],fields[6],fields[7],fields[8],fields[9],fields[10],fields[11]};
        assert(gpgpuLlmLayout(&c,counts,&nweights)==GPGPU_STATUS_INVALID);checks++;
    }
    free(data);free(bad);printf("5A78_ASSET=PASS checks=%u\n",checks);return 0;
}
