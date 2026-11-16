/* SPDX-License-Identifier: MIT */
/* 解析顺序是安全边界：文件长度 -> 固定头 -> metadata摘要 -> tensor目录
 * -> 每个offset/shape/范围 -> 选用权重摘要。决不先根据文件里的地址解引用。
 * mmap只读且只在64位小端host/guest支持；不允许把文件内容当本机struct。 */
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "include/gpgpu_qwen.h"
#include "include/gpgpu_sha256.h"
#define QWEN_HEADER 160U
#define QWEN_ENTRY 192U
#define QWEN_TENSORS (4U+24U*12U)
_Static_assert(sizeof(gpgpu_llm_config)==48,"配置快照必须由12个紧邻u32组成");
struct gpgpu_qwen_archive {
    uint8_t *map;size_t bytes;gpgpu_llm_config cfg;
    gpgpu_llm_weight tensor[QWEN_TENSORS];
    uint8_t verified[QWEN_TENSORS];
};
/* 显式逐字节解码避免未对齐访问。只有Open先证明字段范围有效后才能用；
 * 它们本身不替调用者查界，也不信任本机struct padding来解释wire格式。 */
static uint32_t u32(const uint8_t *p){return (uint32_t)p[0]|(uint32_t)p[1]<<8|(uint32_t)p[2]<<16|(uint32_t)p[3]<<24;}
static uint64_t u64(const uint8_t *p){return u32(p)|(uint64_t)u32(p+4)<<32;}
static int zeros(const uint8_t *p,size_t n){while(n--)if(*p++)return 0;return 1;}
static int bad(char *e,size_t n,const char *why){if(e&&n)snprintf(e,n,"%s",why);return -1;}
/* fd在mmap成功后就可关闭；映射拥有自己的文件引用。Close释放映射而非
 * tensor单项，所有返回的weight view同时失效，调用方必须先销毁model。 */
void gpgpuQwenClose(gpgpu_qwen_archive *a){if(a){munmap(a->map,a->bytes);free(a);}}
const gpgpu_llm_config *gpgpuQwenConfig(const gpgpu_qwen_archive *a){return a?&a->cfg:NULL;}
const uint8_t *gpgpuQwenMetadataHash(const gpgpu_qwen_archive *a){return a?a->map+104:NULL;}
gpgpu_llm_weight gpgpuQwenWeight(const gpgpu_qwen_archive *a,unsigned i)
{return a&&i<QWEN_TENSORS?a->tensor[i]:(gpgpu_llm_weight){0};}
int gpgpuQwenOpen(const char *path,gpgpu_qwen_archive **out,char *error,size_t n)
{
    const uint16_t endian=1;
    if(!out||!path||sizeof(size_t)!=8||*(const uint8_t *)&endian!=1)return bad(error,n,"要求64位小端进程");
    *out=NULL;int fd=open(path,O_RDONLY|O_CLOEXEC);struct stat st;
    if(fd<0)return bad(error,n,"不能打开模型资产");
    if(fstat(fd,&st)||!S_ISREG(st.st_mode)||st.st_size<QWEN_HEADER||st.st_size>INT64_C(8589934592)){
        close(fd);return bad(error,n,"模型文件长度/类型错误");}
    gpgpu_qwen_archive *a=calloc(1,sizeof(*a));
    if(!a){close(fd);return bad(error,n,"metadata内存不足");}
    a->bytes=st.st_size;a->map=mmap(NULL,a->bytes,PROT_READ,MAP_PRIVATE,fd,0);close(fd);
    if(a->map==MAP_FAILED){free(a);return bad(error,n,"模型mmap失败");}
#define CHECK(C,WHY) do {if(!(C)){gpgpuQwenClose(a);return bad(error,n,WHY);}}while(0)
    const uint8_t *p=a->map;
    CHECK(!memcmp(p,"GPGQWN1\0",8)&&u32(p+8)==1&&u32(p+12)==0x01020304&&u32(p+16)==QWEN_HEADER&&u32(p+20)==QWEN_ENTRY,"容器magic/version/endian错误");
    CHECK(u32(p+24)==QWEN_TENSORS&&u32(p+28)==48&&u64(p+80)==QWEN_HEADER,"缺失/多余tensor或目录错误");
    uint64_t data=u64(p+88),last=data;
    CHECK(data==((QWEN_HEADER+QWEN_ENTRY*QWEN_TENSORS+63)&~UINT64_C(63))&&data<=a->bytes&&u64(p+96)==a->bytes,"metadata长度/截断错误");
    CHECK(zeros(p+136,24),"header reserved非零");
    uint8_t digest[32],zero[32]={0};gpgpu_sha256 sh;gpgpuSha256Init(&sh);
    gpgpuSha256Update(&sh,p,104);gpgpuSha256Update(&sh,zero,32);gpgpuSha256Update(&sh,p+136,data-136);gpgpuSha256Final(&sh,digest);
    CHECK(!memcmp(digest,p+104,32),"metadata SHA256错误");
    /* 固定受支持模型，而非让不可信config决定无上限的循环/分配。
     * epsilon/theta也纳入身份核对；tensor元素个数随后用u64推导。 */
    /* 先解码成host整数，再按字节写入已静态断言的配置快照；不把struct
     * 强转为u32数组做跨成员指针运算，避免依赖C别名/数组边界的假设。 */
    for(unsigned i=0;i<12;i++){
        uint32_t value=u32(p+32+i*4);
        memcpy((uint8_t *)&a->cfg+i*4,&value,4);
    }
    CHECK(a->cfg.layers==24&&a->cfg.hidden==896&&a->cfg.intermediate==4864&&a->cfg.vocab==151936&&a->cfg.heads==14&&a->cfg.kv_heads==2&&a->cfg.head_dim==64&&a->cfg.capacity>=1&&a->cfg.capacity<=16&&!a->cfg.flags&&!a->cfg.reserved,"非固定Qwen2.5-0.5B配置");
    float eps=1e-6f,theta=1e6f;uint32_t eb,tb;memcpy(&eb,&eps,4);memcpy(&tb,&theta,4);
    CHECK(a->cfg.epsilon_bits==eb&&a->cfg.theta_bits==tb,"RMS/RoPE参数错误");
    const char *fields[]={"input_layernorm.weight","self_attn.q_proj.weight","self_attn.q_proj.bias","self_attn.k_proj.weight","self_attn.k_proj.bias","self_attn.v_proj.weight","self_attn.v_proj.bias","self_attn.o_proj.weight","post_attention_layernorm.weight","mlp.gate_proj.weight","mlp.up_proj.weight","mlp.down_proj.weight"};
    const char *common[]={"model.embed_tokens.weight","model.norm.weight","aux.rope.cos","aux.rope.sin"};
    const uint32_t shapes[12][2]={{896,0},{896,896},{896,0},{128,896},{128,0},{128,896},{128,0},{896,896},{896,0},{4864,896},{4864,896},{896,4864}};
    /* 不接受“目录中任意同shape tensor”。逐项核对规范名字/顺序，能抓住
     * Q与O同shape却串位、漏bias、重复项等仅靠总字节数发现不了的问题。 */
    for(unsigned i=0;i<QWEN_TENSORS;i++){
        const uint8_t *e=p+QWEN_HEADER+i*QWEN_ENTRY;char name[96]={0};uint32_t rows,cols;
        if(i<4){snprintf(name,sizeof(name),"%s",common[i]);rows=i==0?151936:i==1?896:a->cfg.capacity;cols=i==0?896:i==1?0:32;}
        else{snprintf(name,sizeof(name),"model.layers.%u.%s",(i-4)/12,fields[(i-4)%12]);rows=shapes[(i-4)%12][0];cols=shapes[(i-4)%12][1];}
        CHECK(!memcmp(name,e,96),"tensor名字/顺序错误");
        CHECK(u32(e+96)==1&&u32(e+100)==(cols?2U:1U)&&u32(e+104)==rows&&u32(e+108)==cols&&zeros(e+112,16)&&zeros(e+176,16),"tensor dtype/shape/reserved错误");
        /* count由已核对的固定shape推导，不使用未验证维度相乘。
         * 使用len<=bytes-off查界，避免先算off+len造成u64溢出后绕过。 */
        uint64_t off=u64(e+128),len=u64(e+136),count=(uint64_t)rows*(cols?cols:1);
        CHECK(!(off&63)&&off>=last&&off<=a->bytes&&len==count*4&&len<=a->bytes-off,"tensor越界/重叠/长度错误");
        CHECK(off-last<64&&zeros(p+last,off-last),"非法padding");
        a->tensor[i]=(gpgpu_llm_weight){(const float *)(p+off),count};last=off+len;
    }
    CHECK(last==a->bytes&&zeros(p+QWEN_HEADER+QWEN_ENTRY*QWEN_TENSORS,data-QWEN_HEADER-QWEN_ENTRY*QWEN_TENSORS),"尾部/目录padding错误");
#undef CHECK
    *out=a;return 0;
}
int gpgpuQwenVerify(gpgpu_qwen_archive *a,unsigned layers,char *error,size_t n)
{
    if(!a||(layers!=1&&layers!=2&&layers!=4))return bad(error,n,"仅支持真实前1/2/4层验证");
    /* 所有选用tensor在GPU创建前检查；缓存仅对这个只读映射有效。
     * host还须核对整个文件hash并通过只读盘部署，未执行层不冒称已guest验证。 */
    for(unsigned i=0;i<4+12*layers;i++)if(!a->verified[i]){
        uint8_t digest[32];gpgpu_sha256 sh;gpgpuSha256Init(&sh);
        gpgpuSha256Update(&sh,a->tensor[i].data,a->tensor[i].count*4);gpgpuSha256Final(&sh,digest);
        if(memcmp(digest,a->map+QWEN_HEADER+i*QWEN_ENTRY+144,32))return bad(error,n,"tensor SHA256错误");
        for(size_t j=0;j<a->tensor[i].count;j++)if(!isfinite(a->tensor[i].data[j]))return bad(error,n,"非有限权重");
        a->verified[i]=1;
    }
    return 0;
}
