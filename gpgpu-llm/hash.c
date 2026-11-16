/* SPDX-License-Identifier: MIT */
/* 标准SHA-256压缩函数。guest不依赖OpenSSL/模型Python库；权重映射只读。
 * 算法的常量/大端字编码来自SHA-256定义，模型容器字段仍是小端。 */
#include <string.h>
#include "include/gpgpu_sha256.h"
static const uint32_t k[64]={
0x428a2f98,0x71374491,0xb5c0fbcf,0xe9b5dba5,0x3956c25b,0x59f111f1,0x923f82a4,0xab1c5ed5,
0xd807aa98,0x12835b01,0x243185be,0x550c7dc3,0x72be5d74,0x80deb1fe,0x9bdc06a7,0xc19bf174,
0xe49b69c1,0xefbe4786,0x0fc19dc6,0x240ca1cc,0x2de92c6f,0x4a7484aa,0x5cb0a9dc,0x76f988da,
0x983e5152,0xa831c66d,0xb00327c8,0xbf597fc7,0xc6e00bf3,0xd5a79147,0x06ca6351,0x14292967,
0x27b70a85,0x2e1b2138,0x4d2c6dfc,0x53380d13,0x650a7354,0x766a0abb,0x81c2c92e,0x92722c85,
0xa2bfe8a1,0xa81a664b,0xc24b8b70,0xc76c51a3,0xd192e819,0xd6990624,0xf40e3585,0x106aa070,
0x19a4c116,0x1e376c08,0x2748774c,0x34b0bcb5,0x391c0cb3,0x4ed8aa4a,0x5b9cca4f,0x682e6ff3,
0x748f82ee,0x78a5636f,0x84c87814,0x8cc70208,0x90befffa,0xa4506ceb,0xbef9a3f7,0xc67178f2};
static uint32_t rotr(uint32_t x,unsigned n){return x>>n|x<<(32-n);}
static void compress(gpgpu_sha256 *s,const uint8_t b[64])
{
    /* message schedule：把16个大端输入字扩展成64个字。加法按u32
     * 自然模2^32溢出，这是算法要求，不是模型尺寸溢出可以照搬的做法。 */
    uint32_t w[64];
    for(unsigned i=0;i<16;i++)w[i]=(uint32_t)b[i*4]<<24|(uint32_t)b[i*4+1]<<16|(uint32_t)b[i*4+2]<<8|b[i*4+3];
    for(unsigned i=16;i<64;i++){
        uint32_t x=w[i-15],y=w[i-2];
        w[i]=w[i-16]+(rotr(x,7)^rotr(x,18)^(x>>3))+w[i-7]+(rotr(y,17)^rotr(y,19)^(y>>10));
    }
    /* 每块在局部工作状态上做64轮，再加回链接状态；摘要不依赖文件如何
     * 分段read，只依赖字节序列。b0避免与函数参数block名字混淆。 */
    uint32_t a=s->h[0],b0=s->h[1],c=s->h[2],d=s->h[3],e=s->h[4],f=s->h[5],g=s->h[6],h=s->h[7];
    for(unsigned i=0;i<64;i++){
        uint32_t t=h+(rotr(e,6)^rotr(e,11)^rotr(e,25))+((e&f)^(~e&g))+k[i]+w[i];
        uint32_t u=(rotr(a,2)^rotr(a,13)^rotr(a,22))+((a&b0)^(a&c)^(b0&c));
        h=g;g=f;f=e;e=d+t;d=c;c=b0;b0=a;a=t+u;
    }
    s->h[0]+=a;s->h[1]+=b0;s->h[2]+=c;s->h[3]+=d;s->h[4]+=e;s->h[5]+=f;s->h[6]+=g;s->h[7]+=h;
}
void gpgpuSha256Init(gpgpu_sha256 *s)
{
    *s=(gpgpu_sha256){.h={0x6a09e667,0xbb67ae85,0x3c6ef372,0xa54ff53a,0x510e527f,0x9b05688c,0x1f83d9ab,0x5be0cd19}};
}
void gpgpuSha256Update(gpgpu_sha256 *s,const void *data,size_t n)
{
    /* 不要求输入64B对齐：跨调用保留最后未满的一块。bytes只计原文，
     * Final追加的padding不能混入末尾的原文bit长度。 */
    const uint8_t *p=data;s->bytes+=n;
    while(n){size_t count=n<64-s->used?n:64-s->used;memcpy(s->block+s->used,p,count);s->used+=count;p+=count;n-=count;
        if(s->used==64){compress(s,s->block);s->used=0;}}
}
void gpgpuSha256Final(gpgpu_sha256 *s,uint8_t out[32])
{
    /* 追加1bit、0填充和64位大端原文bit长度。空间不够时多压缩一块；
     * SHA摘要本身也按大端字输出，不能套模型容器的小端序规则。 */
    uint64_t bits=s->bytes*8;s->block[s->used++]=0x80;
    if(s->used>56){memset(s->block+s->used,0,64-s->used);compress(s,s->block);s->used=0;}
    memset(s->block+s->used,0,56-s->used);
    for(unsigned i=0;i<8;i++)s->block[63-i]=(uint8_t)(bits>>(i*8));
    compress(s,s->block);
    for(unsigned i=0;i<8;i++)for(unsigned j=0;j<4;j++)out[i*4+j]=(uint8_t)(s->h[i]>>(24-j*8));
}
