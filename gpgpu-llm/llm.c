/* SPDX-License-Identifier: MIT */
/* 层执行器只编排已登记算子，没有CPU矩阵/attention/归约回退。
 * host只做标量配置、token范围检查和bias重复排布；中间张量留在GPU BO。
 * 权重装载与层执行顺序分开，tiny和后续受控真实权重采用相同层语义。 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "include/gpgpu_llm.h"
#include "include/gpgpu_qwen.h"

/* 策略常量：每次最多524288 MAC，低于原1M周期预算；峰值2MiB。 */
enum { QWEN_TILE_N=512, QWEN_TILE_K=1024, QWEN_TILE_BYTES=QWEN_TILE_N*QWEN_TILE_K*4 };
enum activation {
    X0,X1,N1,Q0,K0,V0,QB,KB,QR,SCORE,PROB,ATT,O,R1,N2,G,U,ACT,DOWN,FINAL,LOGITS,NACT
};
struct gpgpu_llm_model {
    gpgpu_device *dev;             /* 借用，由调用方保证Destroy之前有效。 */
    gpgpu_llm_config cfg;          /* 固定值快照，Create之后不借host配置指针。 */
    gpgpu_buffer *weight[GPGPU_LLM_MAX_WEIGHTS];      /* 拥有权重；embedding同时用于LM head。 */
    gpgpu_buffer *key[4],*value[4]; /* 每层独立KV，按token/head/dim连续追加。 */
    gpgpu_buffer *arena,*tokens,*next;
    gpgpu_activation activation[NACT];
    gpgpu_operator_session *op[19];
    gpgpu_llm_stats stats;
    uint32_t scale_bits;
    /* archive权重借用只读映射；model只拥有固定2MiB tile，不把2GB资产
     * 整体塞进单BO。所有中间激活仍留在GPU，host仅复制原始权重字节。 */
    int wide;
    gpgpu_llm_weight source[GPGPU_LLM_MAX_WEIGHTS];
    gpgpu_buffer *tile,*embedding;
    float *pack,*wide_tap;size_t tap_capacity;
    float tap_values[2048];        /* 诊断下载有固定上界，不按不可信shape分配。 */
};
/* arena只有一个物理BO，view携带字节offset；所有算子的精确范围检查
 * 仍由算子库/runtime执行，计划中的逻辑死亡不等于解除GPUVA映射。 */
static gpgpu_arg_binding view(gpgpu_llm_model *m,unsigned index)
{ return (gpgpu_arg_binding){m->arena,m->activation[index].offset}; }
/* 模型张量名/层号只在用户态映射到BO，不传给KMD或让设备猜模型。 */
static gpgpu_arg_binding weight(gpgpu_llm_model *m,unsigned l,unsigned index)
{ return (gpgpu_arg_binding){m->weight[4+l*12+index],0}; }
/* 原COPY/fence路径，CPU只能在Wait收尾后读取D2H目标。 */
static gpgpu_status move(gpgpu_llm_model *m,gpgpu_buffer *b,size_t offset,
                          void *host,size_t bytes,int read)
{
    gpgpu_job j;
    gpgpu_status r=read?gpgpuMemcpyD2H(host,b,offset,bytes,&j):
                        gpgpuMemcpyH2D(b,offset,host,bytes,&j);
    return r==GPGPU_STATUS_OK?gpgpuWait(m->dev,j,UINT64_MAX):r;
}
/* 每个session最多一个在途job。Finish等待原fence并消费结果，下一次
 * 复用args/arena之前已经确认终态；失败不会悄悄切换CPU或重放整个层。 */
static gpgpu_status run(gpgpu_llm_model *m,unsigned id,gpgpu_operator_params *p)
{
    gpgpu_status r=gpgpuOperatorEnqueue(m->op[id],p);
    if(r==GPGPU_STATUS_OK)r=gpgpuOperatorFinish(m->op[id]);
    if(r==GPGPU_STATUS_OK)m->stats.dispatches++;
    return r;
}
/* tap只能观察当前producer输出；复用arena后不会再次读取已死亡的激活。 */
static gpgpu_status tap(gpgpu_llm_model *m,gpgpu_llm_tap fn,void *ctx,
                         uint32_t layer,uint32_t stage,gpgpu_arg_binding b,size_t count)
{
    if(!fn)return GPGPU_STATUS_OK;
    float *values=m->wide?m->wide_tap:m->tap_values;
    size_t capacity=m->wide?m->tap_capacity:sizeof(m->tap_values)/sizeof(float);
    if(count>capacity)return GPGPU_STATUS_INVALID;
    gpgpu_status r=move(m,b.buffer,b.offset,values,count*4,1);
    return r==GPGPU_STATUS_OK?fn(ctx,layer,stage,values,count):r;
}
/* weight_index是用户态策略索引，绝不作为kernel隐式参数。tiny保持ID11
 * 常驻路径；真实模型走同一投影语义的ID14 FP32分块。K轴按顺序累加，
 * 第一个块覆盖C，后续C+=；没有host矩阵运算，也没有激活D2H往返。 */
static gpgpu_status projection(gpgpu_llm_model *m,gpgpu_arg_binding x,
    unsigned weight_index,gpgpu_arg_binding y,uint32_t t,uint32_t n,uint32_t k)
{
    if(!m->wide){
        gpgpu_operator_params p={0};p.binding[0]=x;
        p.binding[1]=(gpgpu_arg_binding){m->weight[weight_index],0};p.binding[2]=y;
        p.scalar[3]=t;p.scalar[4]=n;p.scalar[5]=k;
        return run(m,GPGPU_KERNEL_LM_HEAD,&p);
    }
    const float *w=m->source[weight_index].data;
    if(!w||m->source[weight_index].count!=(size_t)n*k)return GPGPU_STATUS_INVALID;
    /* 上限先定死，2MiB=512*1024*4；每个dispatch <=524288 MAC，
     * 不扩大设备watchdog。M=1让输入/输出view保持连续，不需新stride ABI。
     * 同一W块上传一次，供本次所有token使用；Finish之后才复用tile。 */
    for(uint32_t n0=0;n0<n;n0+=QWEN_TILE_N)for(uint32_t k0=0;k0<k;k0+=QWEN_TILE_K){
        uint32_t tn=n-n0<QWEN_TILE_N?n-n0:QWEN_TILE_N,tk=k-k0<QWEN_TILE_K?k-k0:QWEN_TILE_K;
        for(unsigned row=0;row<tn;row++)memcpy(m->pack+(size_t)row*tk,w+(size_t)(n0+row)*k+k0,tk*4);
        gpgpu_status r=move(m,m->tile,0,m->pack,(size_t)tn*tk*4,0);
        if(r!=GPGPU_STATUS_OK)return r;
        for(unsigned row=0;row<t;row++){
            gpgpu_operator_params p={0};p.binding[0]=x;p.binding[0].offset+=((size_t)row*k+k0)*4;
            p.binding[1]=(gpgpu_arg_binding){m->tile,0};p.binding[3]=y;p.binding[3].offset+=((size_t)row*n+n0)*4;
            p.scalar[4]=(uint64_t)tn<<32|1;
            p.scalar[5]=((uint64_t)GPGPU_WEIGHT_F32<<32)|tk;
            p.scalar[6]=GPGPU_QMAT_CACHE_A|(k0?GPGPU_QMAT_ACCUMULATE:0U);
            r=run(m,GPGPU_KERNEL_QMAT,&p);if(r!=GPGPU_STATUS_OK)return r;
        }
    }
    return GPGPU_STATUS_OK;
}
/* 有界elementwise提交：真实MLP有4864列，超过首版单kernel的4096上限。
 * 只切连续元素，不改变数学/布局；每块结束后才能复用参数快照。 */
static gpgpu_status elementwise(gpgpu_llm_model *m,unsigned id,gpgpu_arg_binding a,
    gpgpu_arg_binding b,gpgpu_arg_binding c,uint32_t n)
{
    uint32_t step=m->wide?4096:n;
    for(uint32_t start=0;start<n;start+=step){
        uint32_t count=n-start<step?n-start:step;gpgpu_operator_params p={0};
        p.binding[0]=a;p.binding[1]=b;p.binding[2]=c;
        for(unsigned i=0;i<3;i++)p.binding[i].offset+=(size_t)start*4;
        p.scalar[3]=count;gpgpu_status r=run(m,id,&p);if(r!=GPGPU_STATUS_OK)return r;
    }
    return GPGPU_STATUS_OK;
}
static gpgpu_status add(gpgpu_llm_model *m,gpgpu_arg_binding a,
    gpgpu_arg_binding b,gpgpu_arg_binding c,uint32_t n)
{return elementwise(m,GPGPU_KERNEL_VECTOR_ADD,a,b,c,n);}
static gpgpu_status norm(gpgpu_llm_model *m,gpgpu_arg_binding x,
    gpgpu_arg_binding w,gpgpu_arg_binding y,uint32_t t)
{
    gpgpu_operator_params p={0};p.binding[0]=x;p.binding[1]=w;p.binding[2]=y;
    p.scalar[3]=t;p.scalar[4]=m->cfg.hidden;p.scalar[5]=m->cfg.epsilon_bits;
    return run(m,GPGPU_KERNEL_RMSNORM,&p);
}
/* position是当前会话已提交的token数。cos/sin从表起点传入，算子按
 * 绝对position取行；decode不能每次从位置0开始旋转。 */
static gpgpu_status rope(gpgpu_llm_model *m,gpgpu_arg_binding x,
    gpgpu_arg_binding y,uint32_t t,uint32_t heads,uint32_t position)
{
    gpgpu_operator_params p={0};p.binding[0]=x;
    p.binding[1]=(gpgpu_arg_binding){m->weight[2],0};
    p.binding[2]=(gpgpu_arg_binding){m->weight[3],0};p.binding[3]=y;
    p.scalar[4]=t;p.scalar[5]=(uint64_t)m->cfg.head_dim<<32|heads;p.scalar[6]=position;
    return run(m,GPGPU_KERNEL_ROPE,&p);
}
/* 静态生命期列表是执行顺序的摘要，closed interval禁止同一op原地覆盖。
 * X0/X1跨整层ping-pong；其余激活按最后消费者释放，KV始终在arena之外。
 * 所有大小按最大context规划，运行时只引用当前T/Tk的精确范围。 */
static gpgpu_status plan(gpgpu_llm_model *m)
{
    uint64_t t=m->cfg.capacity,h=t*m->cfg.hidden*4,kv=t*m->cfg.kv_heads*m->cfg.head_dim*4;
    uint64_t f=t*m->cfg.intermediate*4,score=t*t*m->cfg.heads*4;
    gpgpu_activation a[NACT]={
        {h,0,0,201},{h,0,0,201},{h,0,1,4},
        {h,0,2,5},{kv,0,3,6},{kv,0,4,7},{h,0,5,8},{kv,0,6,9},
        {h,0,8,11},{score,0,11,12},{score,0,12,13},
        {h,0,13,14},{h,0,14,15},{h,0,15,21},{h,0,16,18},
        {f,0,17,19},{f,0,18,19},{f,0,19,20},{h,0,20,21},
        {h,0,201,202},{(m->wide?1:t)*m->cfg.vocab*4,0,202,203}
    };
    uint64_t peak;
    gpgpu_status r=gpgpuPlanActivations(a,NACT,1,m->wide?UINT64_C(64)<<20:UINT64_C(1)<<20,&peak);
    if(r!=GPGPU_STATUS_OK)return r;
    memcpy(m->activation,a,sizeof(a));m->stats.arena_bytes=peak;
    return gpgpuMalloc(m->dev,peak,&m->arena);
}
void gpgpuLlmDestroy(gpgpu_llm_model *m)
{
    if(!m)return;
    /* 先结束session，再释放它可能访问的数据。Create部分失败也走同一路径。 */
    for(unsigned i=0;i<19;i++)gpgpuOperatorClose(m->op[i]);
    for(unsigned i=0;i<GPGPU_LLM_MAX_WEIGHTS;i++)gpgpuFree(m->weight[i]);
    for(unsigned i=0;i<4;i++){gpgpuFree(m->key[i]);gpgpuFree(m->value[i]);}
    gpgpuFree(m->tile);gpgpuFree(m->embedding);free(m->pack);free(m->wide_tap);
    gpgpuFree(m->next);gpgpuFree(m->tokens);gpgpuFree(m->arena);free(m);
}
gpgpu_status gpgpuLlmCreate(gpgpu_device *d,const gpgpu_llm_config *c,
    const gpgpu_llm_weight *weights,uint32_t n,gpgpu_llm_model **out)
{
    size_t counts[GPGPU_LLM_MAX_WEIGHTS];uint32_t expected;
    if(!d||!weights||!out)return GPGPU_STATUS_INVALID;
    *out=NULL;
    if(gpgpuLlmLayout(c,counts,&expected)!=GPGPU_STATUS_OK||n!=expected)return GPGPU_STATUS_INVALID;
    /* 在首次GPU分配前验证全部权重，禁止晚到某一层才发现缺tensor/NaN。 */
    for(unsigned i=0;i<n;i++){
        if(!weights[i].data||weights[i].count!=counts[i])return GPGPU_STATUS_INVALID;
        for(size_t j=0;j<counts[i];j++)if(!isfinite(weights[i].data[j]))return GPGPU_STATUS_INVALID;
    }
    /* 缺cap/旧transport要在上传权重之前明确拒绝，不能部分初始化后猜支持。 */
    gpgpu_compute_info info;
    gpgpu_status capability=gpgpuGetComputeInfo(d,&info);
    if(capability!=GPGPU_STATUS_OK)return capability;
    const uint64_t required=(UINT64_C(1)<<3)|(UINT64_C(1)<<4)|(UINT64_C(1)<<5)|
        (UINT64_C(1)<<6)|(UINT64_C(1)<<7)|(UINT64_C(1)<<9)|(UINT64_C(1)<<10)|
        (UINT64_C(1)<<11)|(UINT64_C(1)<<12)|(UINT64_C(1)<<15);
    if(info.kernel_abi!=0x10000U||(info.builtin_mask&required)!=required)return GPGPU_STATUS_INVALID;
    gpgpu_llm_model *m=calloc(1,sizeof(*m));if(!m)return GPGPU_STATUS_NO_MEMORY;
    m->dev=d;m->cfg=*c;float scale=1.0f/sqrtf(c->head_dim);memcpy(&m->scale_bits,&scale,4);
    gpgpu_status r=GPGPU_STATUS_OK;
    for(unsigned i=0;i<n;i++){
        unsigned slot=i>=4?(i-4)%12:12;
        int bias=i>=4&&(slot==LLM_BQ||slot==LLM_BK||slot==LLM_BV);
        size_t length=counts[i]*(bias?c->capacity:1);
        r=gpgpuMalloc(d,length*4,&m->weight[i]);if(r!=GPGPU_STATUS_OK)goto fail;
        if(bias){
            /* 仅复制bias行的字节作broadcast布局，数值加法仍由GPU vector-add。
             * 最大16*32个float，避免任意shape的VLA/大host临时分配。 */
            float repeated[512];
            for(unsigned row=0;row<c->capacity;row++)memcpy(repeated+row*counts[i],weights[i].data,counts[i]*4);
            r=move(m,m->weight[i],0,repeated,length*4,0);
        }else r=move(m,m->weight[i],0,(void *)weights[i].data,length*4,0);
        if(r!=GPGPU_STATUS_OK)goto fail;
    }
    for(unsigned i=0;i<c->layers;i++){
        size_t bytes=(size_t)c->capacity*c->kv_heads*c->head_dim*4;
        r=gpgpuMalloc(d,bytes,&m->key[i]);if(r!=GPGPU_STATUS_OK)goto fail;
        r=gpgpuMalloc(d,bytes,&m->value[i]);if(r!=GPGPU_STATUS_OK)goto fail;
    }
    r=plan(m);if(r!=GPGPU_STATUS_OK)goto fail;
    r=gpgpuMalloc(d,c->capacity*4,&m->tokens);if(r!=GPGPU_STATUS_OK)goto fail;
    r=gpgpuMalloc(d,4,&m->next);if(r!=GPGPU_STATUS_OK)goto fail;
    const unsigned ids[]={4,5,6,7,8,10,11,12,13,16};
    for(unsigned i=0;i<sizeof(ids)/sizeof(ids[0]);i++){
        r=gpgpuOperatorOpen(d,ids[i],&m->op[ids[i]]);if(r!=GPGPU_STATUS_OK)goto fail;
    }
    *out=m;return GPGPU_STATUS_OK;
fail:
    gpgpuLlmDestroy(m);return r;
}
/* 先完成archive完整性门禁再分配GPU；只有小型norm/bias/RoPE常驻。
 * 大矩阵由archive借用，调用者必须保持archive和底层只读文件稳定。 */
gpgpu_status gpgpuLlmCreateArchive(gpgpu_device *d,gpgpu_qwen_archive *archive,
    unsigned layers,gpgpu_llm_model **out)
{
    if(!d||!archive||!out)return GPGPU_STATUS_INVALID;
    *out=NULL;char error[128];
    if(gpgpuQwenVerify(archive,layers,error,sizeof(error)))return GPGPU_STATUS_INVALID;
    gpgpu_compute_info info;gpgpu_status r=gpgpuGetComputeInfo(d,&info);
    if(r!=GPGPU_STATUS_OK)return r;
    /* 真实尺寸使用fast；builtin的小规模正确性仍由5A三路门禁覆盖。
     * 不在这里把缺cap变成CPU fallback。 */
    const uint64_t required=(UINT64_C(1)<<3)|(UINT64_C(1)<<4)|(UINT64_C(1)<<5)|
        (UINT64_C(1)<<6)|(UINT64_C(1)<<7)|(UINT64_C(1)<<9)|(UINT64_C(1)<<12)|
        (UINT64_C(1)<<13)|(UINT64_C(1)<<15);
    if(info.kernel_abi!=0x10000U||info.backend!=2||(info.fast_mask&required)!=required)return GPGPU_STATUS_INVALID;
    gpgpu_llm_model *m=calloc(1,sizeof(*m));if(!m)return GPGPU_STATUS_NO_MEMORY;
    m->dev=d;m->cfg=*gpgpuQwenConfig(archive);m->cfg.layers=layers;m->wide=1;
    float scale=1.0f/sqrtf(m->cfg.head_dim);memcpy(&m->scale_bits,&scale,4);
    m->tap_capacity=m->cfg.vocab;m->pack=malloc(QWEN_TILE_BYTES);
    m->wide_tap=malloc(m->tap_capacity*4);
    if(!m->pack||!m->wide_tap){r=GPGPU_STATUS_NO_MEMORY;goto fail;}
    r=gpgpuMalloc(d,QWEN_TILE_BYTES,&m->tile);if(r!=GPGPU_STATUS_OK)goto fail;
    r=gpgpuMalloc(d,(size_t)m->cfg.capacity*m->cfg.hidden*4,&m->embedding);if(r!=GPGPU_STATUS_OK)goto fail;
    for(unsigned i=0;i<4+12*layers;i++){
        m->source[i]=gpgpuQwenWeight(archive,i);
        unsigned slot=i>=4?(i-4)%12:12;
        int bias=i>=4&&(slot==LLM_BQ||slot==LLM_BK||slot==LLM_BV);
        int matrix=i==0||(i>=4&&(slot==LLM_WQ||slot==LLM_WK||slot==LLM_WV||slot==LLM_WO||slot==LLM_GATE||slot==LLM_UP||slot==LLM_DOWN));
        if(matrix)continue;
        size_t count=m->source[i].count,length=count*(bias?m->cfg.capacity:1);
        r=gpgpuMalloc(d,length*4,&m->weight[i]);if(r!=GPGPU_STATUS_OK)goto fail;
        if(bias){for(unsigned row=0;row<m->cfg.capacity;row++)memcpy(m->pack+row*count,m->source[i].data,count*4);}
        r=move(m,m->weight[i],0,bias?m->pack:(void *)m->source[i].data,length*4,0);if(r!=GPGPU_STATUS_OK)goto fail;
    }
    for(unsigned i=0;i<layers;i++){
        size_t bytes=(size_t)m->cfg.capacity*m->cfg.kv_heads*m->cfg.head_dim*4;
        r=gpgpuMalloc(d,bytes,&m->key[i]);if(r!=GPGPU_STATUS_OK)goto fail;
        r=gpgpuMalloc(d,bytes,&m->value[i]);if(r!=GPGPU_STATUS_OK)goto fail;
    }
    r=plan(m);if(r!=GPGPU_STATUS_OK)goto fail;
    r=gpgpuMalloc(d,m->cfg.capacity*4,&m->tokens);if(r!=GPGPU_STATUS_OK)goto fail;
    const unsigned ids[]={4,5,6,7,8,10,13,14,16};
    for(unsigned i=0;i<sizeof(ids)/sizeof(ids[0]);i++){
        r=gpgpuOperatorOpen(d,ids[i],&m->op[ids[i]]);if(r!=GPGPU_STATUS_OK)goto fail;
    }
    *out=m;return GPGPU_STATUS_OK;
fail:gpgpuLlmDestroy(m);return r;
}
gpgpu_status gpgpuLlmReset(gpgpu_llm_model *m)
{
    if(!m)return GPGPU_STATUS_INVALID;
    gpgpu_compute_info info;gpgpu_status r=gpgpuGetComputeInfo(m->dev,&info);
    if(r!=GPGPU_STATUS_OK)return r;
    m->stats.valid_tokens=0;m->stats.poisoned=0;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuLlmGetStats(const gpgpu_llm_model *m,gpgpu_llm_stats *out)
{
    if(!m||!out)return GPGPU_STATUS_INVALID;
    *out=m->stats;return GPGPU_STATUS_OK;
}
static gpgpu_status append_impl(gpgpu_llm_model *m,const uint32_t *tokens,uint32_t t,
    float *logits,size_t logits_count,uint32_t *next,gpgpu_llm_tap fn,void *ctx)
{
    if(!m||!tokens||(!m->wide&&!next)||(m->wide&&!logits)||!t)return GPGPU_STATUS_INVALID;
    if(m->stats.poisoned)return GPGPU_STATUS_DEVICE_LOST;
    const gpgpu_llm_config *c=&m->cfg;
    uint32_t pos=m->stats.valid_tokens,h=c->hidden,f=c->intermediate,kv=c->kv_heads*c->head_dim;
    if(t>c->capacity-pos||(logits&&logits_count<(size_t)(m->wide?1:t)*c->vocab))return GPGPU_STATUS_INVALID;
    for(unsigned i=0;i<t;i++)if(tokens[i]>=c->vocab)return GPGPU_STATUS_INVALID;
    uint32_t total=pos+t,which_x=X0,which_next=X1;
    gpgpu_status r;
#define TRY(EXPR) do {r=(EXPR);if(r!=GPGPU_STATUS_OK)goto poison;}while(0)
#define TAP(L,S,B,N) TRY(tap(m,fn,ctx,L,S,B,N))
    if(m->wide){
        /* 这是磁盘权重的行选择/传输，不在CPU计算embedding输出。
         * GPU查表仍用ID10；临时表只含本批原始行，索引映射回[0,T)。 */
        uint32_t indices[GPGPU_LLM_MAX_CONTEXT];
        for(unsigned row=0;row<t;row++){
            indices[row]=row;
            memcpy(m->pack+(size_t)row*h,m->source[0].data+(size_t)tokens[row]*h,h*4);
        }
        TRY(move(m,m->embedding,0,m->pack,(size_t)t*h*4,0));
        TRY(move(m,m->tokens,0,indices,t*4,0));
    }else TRY(move(m,m->tokens,0,(void *)tokens,t*4,0));
    gpgpu_operator_params p={0};p.binding[0]=(gpgpu_arg_binding){m->tokens,0};
    p.binding[1]=(gpgpu_arg_binding){m->wide?m->embedding:m->weight[0],0};p.binding[2]=view(m,which_x);
    p.scalar[3]=t;p.scalar[4]=m->wide?t:c->vocab;p.scalar[5]=h;
    TRY(run(m,GPGPU_KERNEL_EMBEDDING,&p));
    TAP(GPGPU_LLM_GLOBAL_LAYER,LLM_EMBED,view(m,which_x),(size_t)t*h);
    for(unsigned l=0;l<c->layers;l++){
        TRY(norm(m,view(m,which_x),weight(m,l,LLM_NORM1),view(m,N1),t));
        TAP(l,LLM_INPUT_NORM,view(m,N1),(size_t)t*h);
        TRY(projection(m,view(m,N1),4+l*12+LLM_WQ,view(m,Q0),t,h,h));
        TRY(projection(m,view(m,N1),4+l*12+LLM_WK,view(m,K0),t,kv,h));
        TRY(projection(m,view(m,N1),4+l*12+LLM_WV,view(m,V0),t,kv,h));
        TRY(add(m,view(m,Q0),weight(m,l,LLM_BQ),view(m,QB),t*h));
        TAP(l,LLM_Q,view(m,QB),(size_t)t*h);
        TRY(add(m,view(m,K0),weight(m,l,LLM_BK),view(m,KB),t*kv));
        TAP(l,LLM_K,view(m,KB),(size_t)t*kv);
        gpgpu_arg_binding kc={m->key[l],(size_t)pos*kv*4},vc={m->value[l],(size_t)pos*kv*4};
        TRY(add(m,view(m,V0),weight(m,l,LLM_BV),vc,t*kv));
        TAP(l,LLM_V,vc,(size_t)t*kv);
        TRY(rope(m,view(m,QB),view(m,QR),t,c->heads,pos));
        TAP(l,LLM_Q_ROPE,view(m,QR),(size_t)t*h);
        /* K直接写cache的新尾部，V的bias输出也直接落在cache中；
         * 无D2H/H2D搬中间激活，也无需CPU拼接KV。旧有效前缀不被覆盖。 */
        TRY(rope(m,view(m,KB),kc,t,c->kv_heads,pos));
        m->stats.kv_bytes_written+=(uint64_t)t*kv*8;
        TAP(l,LLM_K_ROPE,kc,(size_t)t*kv);
        p=(gpgpu_operator_params){0};p.binding[0]=view(m,QR);
        p.binding[1]=(gpgpu_arg_binding){m->key[l],0};p.binding[2]=view(m,SCORE);
        /* Tq=t仅本次新token，Tk=total覆盖旧KV+本次追加；GQA按
         * Hq/Hkv逻辑分组，不把同一KV头在host复制成多个query头。 */
        p.scalar[3]=(uint64_t)total<<32|t;p.scalar[4]=(uint64_t)c->head_dim<<32|(uint64_t)c->kv_heads<<16|c->heads;
        p.scalar[5]=UINT64_C(1)<<32|m->scale_bits;p.scalar[6]=pos;
        TRY(run(m,GPGPU_KERNEL_QK,&p));
        TAP(l,LLM_SCORE,view(m,SCORE),(size_t)c->heads*t*total);
        p=(gpgpu_operator_params){0};p.binding[0]=view(m,SCORE);p.binding[1]=view(m,PROB);
        /* score是[head,Tq,Tk]，Softmax沿最后Tk维；rows=Hq*Tq。
         * 把rows误写成Tq会漏掉其他head，而总长度看起来仍像合法内存。 */
        p.scalar[2]=(uint64_t)c->heads*t;p.scalar[3]=total;
        TRY(run(m,GPGPU_KERNEL_SOFTMAX,&p));
        TAP(l,LLM_PROB,view(m,PROB),(size_t)c->heads*t*total);
        p=(gpgpu_operator_params){0};p.binding[0]=view(m,PROB);
        p.binding[1]=(gpgpu_arg_binding){m->value[l],0};p.binding[2]=view(m,ATT);
        p.scalar[3]=(uint64_t)total<<32|t;p.scalar[4]=(uint64_t)c->head_dim<<32|(uint64_t)c->kv_heads<<16|c->heads;
        TRY(run(m,GPGPU_KERNEL_PV,&p));TAP(l,LLM_ATTN,view(m,ATT),(size_t)t*h);
        TRY(projection(m,view(m,ATT),4+l*12+LLM_WO,view(m,O),t,h,h));
        TAP(l,LLM_O,view(m,O),(size_t)t*h);
        TRY(add(m,view(m,which_x),view(m,O),view(m,R1),t*h));
        TAP(l,LLM_RESIDUAL1,view(m,R1),(size_t)t*h);
        TRY(norm(m,view(m,R1),weight(m,l,LLM_NORM2),view(m,N2),t));
        TAP(l,LLM_POST_NORM,view(m,N2),(size_t)t*h);
        TRY(projection(m,view(m,N2),4+l*12+LLM_GATE,view(m,G),t,f,h));
        TAP(l,LLM_GATE_PROJ,view(m,G),(size_t)t*f);
        TRY(projection(m,view(m,N2),4+l*12+LLM_UP,view(m,U),t,f,h));
        TAP(l,LLM_UP_PROJ,view(m,U),(size_t)t*f);
        TRY(elementwise(m,GPGPU_KERNEL_GATE,view(m,G),view(m,U),view(m,ACT),t*f));TAP(l,LLM_ACT,view(m,ACT),(size_t)t*f);
        TRY(projection(m,view(m,ACT),4+l*12+LLM_DOWN,view(m,DOWN),t,h,f));
        TAP(l,LLM_DOWN_PROJ,view(m,DOWN),(size_t)t*h);
        TRY(add(m,view(m,R1),view(m,DOWN),view(m,which_next),t*h));
        TAP(l,LLM_RESIDUAL2,view(m,which_next),(size_t)t*h);
        unsigned old=which_x;which_x=which_next;which_next=old;
    }
    TRY(norm(m,view(m,which_x),(gpgpu_arg_binding){m->weight[1],0},view(m,FINAL),t));
    TAP(GPGPU_LLM_GLOBAL_LAYER,LLM_FINAL_NORM,view(m,FINAL),(size_t)t*h);
    gpgpu_arg_binding final=view(m,FINAL);
    if(m->wide)final.offset+=(size_t)(t-1)*h*4;
    TRY(projection(m,final,0,view(m,LOGITS),m->wide?1:t,c->vocab,h));
    TAP(GPGPU_LLM_GLOBAL_LAYER,LLM_LOGITS,view(m,LOGITS),(size_t)(m->wide?1:t)*c->vocab);
    /* 最后位置的greedy选择也由GPU argmax完成；CPU不从下载logits里
     * 另算一个token“补齐”模型。下载logits只给独立对照/诊断使用。 */
    /* token落在词表范围不等于数值健康。有限权重也能在FP32投影中溢出；
     * 在argmax/有效长度提交前检查输出，不让NaN/Inf悄悄变成普通token。
     * 应用请求logits时复用本来就要进行的下载；否则只下载末行至64元素。
     * 这是验证，不用CPU归约/矩阵计算替代任何模型算子。 */
    float last_logits[64];
    float *checked=logits?logits:last_logits;
    size_t check_count=logits?(size_t)(m->wide?1:t)*c->vocab:c->vocab;
    size_t check_offset=m->activation[LOGITS].offset+(logits?0:(size_t)(t-1)*c->vocab*4);
    TRY(move(m,m->arena,check_offset,checked,check_count*4,1));
    for(size_t i=0;i<check_count;i++)if(!isfinite(checked[i])){r=GPGPU_STATUS_IO;goto poison;}
    if(m->wide){
        /* 5B-2的唯一成功提交点：全词表末位置logits已经数值检查。
         * 不执行CPU argmax，不伪造token；完整生成策略留给5B-3。 */
        m->stats.valid_tokens=total;m->stats.append_calls++;
        return GPGPU_STATUS_OK;
    }
    p=(gpgpu_operator_params){0};p.binding[0]=view(m,LOGITS);p.binding[0].offset+=(size_t)(t-1)*c->vocab*4;
    p.binding[1]=(gpgpu_arg_binding){m->next,0};p.scalar[2]=1;p.scalar[3]=c->vocab;
    TRY(run(m,GPGPU_KERNEL_ARGMAX,&p));
    uint8_t raw[4];TRY(move(m,m->next,0,raw,4,1));uint32_t token=gpgpu_kernel_le32(raw);
    if(token>=c->vocab){r=GPGPU_STATUS_IO;goto poison;}
    /* 唯一成功提交点。此前即使某层cache尾部已写也不发布全局valid length。 */
    m->stats.valid_tokens=total;m->stats.append_calls++;*next=token;
#undef TAP
#undef TRY
    return GPGPU_STATUS_OK;
poison:
    m->stats.poisoned=1;return r;
}

/* 两个入口共享同一个层执行器。拒绝混用profile，防止把tiny的64词表
 * argmax误用在151936词表上，或把单末行输出冒充完整生成支持。 */
gpgpu_status gpgpuLlmAppend(gpgpu_llm_model *m,const uint32_t *tokens,uint32_t t,
    float *logits,size_t count,uint32_t *next,gpgpu_llm_tap fn,void *ctx)
{
    if(!m||m->wide)return GPGPU_STATUS_INVALID;
    return append_impl(m,tokens,t,logits,count,next,fn,ctx);
}
gpgpu_status gpgpuLlmEvaluate(gpgpu_llm_model *m,const uint32_t *tokens,uint32_t t,
    float *logits,size_t count,gpgpu_llm_tap fn,void *ctx)
{
    if(!m||!m->wide)return GPGPU_STATUS_INVALID;
    return append_impl(m,tokens,t,logits,count,NULL,fn,ctx);
}
