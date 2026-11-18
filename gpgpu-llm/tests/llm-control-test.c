/* SPDX-License-Identifier: MIT */
/* 复审host控制流测试：直接编入真实层执行器，只替换GPU边界。
 * 不执行/冒称GPU数学；验证剖析区间配对、失败poison、256行分块的范围和
 * 预算。实际浮点、最后position和完整模型另在设备/guest中核对。 */
#include <stdio.h>
#include "../llm.c"
#define CHECK(x) do { if(!(x)){fprintf(stderr,"LLM_CONTROL_FAIL line=%d: %s\n",__LINE__,#x);exit(1);} } while(0)
struct gpgpu_device { unsigned marker; };
struct gpgpu_buffer { unsigned char *data;size_t bytes; };
struct gpgpu_operator_session { unsigned id; };
static struct {
    unsigned enters,exits,active,bucket,calls,norm_rows,rope_rows;
    unsigned norm_calls,rope_calls,fail_norm_call;int reject_budget;
    gpgpu_buffer weight;size_t rope_base[2],norm_base[3][2];unsigned rows;
} trace;
static void observe(void *ctx,unsigned bucket,int enter)
{
    (void)ctx;CHECK(bucket<26);
    if(enter){CHECK(!trace.active);trace.active=1;trace.bucket=bucket;trace.enters++;}
    else{CHECK(trace.active&&trace.bucket==bucket);trace.active=0;trace.exits++;}
}
static gpgpu_status fail_tap(void *ctx,uint32_t layer,uint32_t stage,const float *v,size_t count)
{(void)ctx;(void)layer;(void)v;(void)count;return stage==LLM_K_ROPE?GPGPU_STATUS_IO:GPGPU_STATUS_OK;}
static void check_range(gpgpu_buffer *b,size_t offset,size_t bytes)
{CHECK(b&&offset<=b->bytes&&bytes<=b->bytes-offset);}
/* 只模拟COPY边界，检查范围，job由相同Wait接口消费，不调用CPU矩阵库。 */
gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *b,size_t off,const void *p,size_t n,gpgpu_job *j)
{check_range(b,off,n);memcpy(b->data+off,p,n);j->id=1;return GPGPU_STATUS_OK;}
gpgpu_status gpgpuMemcpyD2H(void *p,gpgpu_buffer *b,size_t off,size_t n,gpgpu_job *j)
{check_range(b,off,n);memcpy(p,b->data+off,n);j->id=1;return GPGPU_STATUS_OK;}
gpgpu_status gpgpuWait(gpgpu_device *d,gpgpu_job j,uint64_t t)
{CHECK(d&&j.id==1&&t==UINT64_MAX);return GPGPU_STATUS_OK;}
gpgpu_status gpgpuGetComputeInfo(gpgpu_device *d,gpgpu_compute_info *out)
{CHECK(d&&out);*out=(gpgpu_compute_info){0};return GPGPU_STATUS_OK;}
gpgpu_status gpgpuMalloc(gpgpu_device *d,size_t n,gpgpu_buffer **out)
{CHECK(d&&n&&out);*out=calloc(1,sizeof(**out));CHECK(*out);(*out)->data=calloc(1,n);CHECK((*out)->data);(*out)->bytes=n;return GPGPU_STATUS_OK;}
static void release(gpgpu_buffer *b){if(b){free(b->data);free(b);}}
gpgpu_status gpgpuOperatorEnqueue(gpgpu_operator_session *s,const gpgpu_operator_params *p)
{
    CHECK(s&&p);trace.calls++;
    if(s->id==GPGPU_KERNEL_RMSNORM){
        unsigned stage=trace.norm_rows/trace.rows,row=trace.norm_rows%trace.rows;
        CHECK(stage<3);
        CHECK(p->binding[0].offset==trace.norm_base[stage][0]+(size_t)row*p->scalar[4]*4);
        CHECK(p->binding[2].offset==trace.norm_base[stage][1]+(size_t)row*p->scalar[4]*4);
        trace.norm_rows+=p->scalar[3];trace.norm_calls++;
        /* 与设备五阶段读/统计/计算/权重/写的成功tick上界对照。 */
        if(trace.reject_budget)CHECK(p->scalar[3]*p->scalar[4]*5<=1000000);
        /* 故意让第二片提交失败：第一片结果不能使会话发布整个prefill。
         * 这里模拟边界错误；真实reset/timeout/fd错误另由guest recovery测。 */
        if(trace.fail_norm_call==trace.norm_calls)return GPGPU_STATUS_IO;
    }
    if(s->id==GPGPU_KERNEL_ROPE){
        unsigned which=trace.rope_rows/trace.rows,row=trace.rope_rows%trace.rows;
        CHECK(which<2&&p->scalar[6]==row);
        trace.rope_rows+=p->scalar[4];trace.rope_calls++;
        uint64_t width=(uint32_t)p->scalar[5]*(p->scalar[5]>>32);
        if(trace.reject_budget)CHECK(p->scalar[4]*width*5<=1000000);
        /* 每片的position必须随row偏移，不可把后半片重新当位置0。 */
        CHECK(p->binding[0].offset==trace.rope_base[which]+p->scalar[6]*width*4);
    }
    if(s->id==GPGPU_KERNEL_ARGMAX){uint32_t token=1;check_range(p->binding[1].buffer,p->binding[1].offset,4);memcpy(p->binding[1].buffer->data+p->binding[1].offset,&token,4);}
    if(s->id==GPGPU_KERNEL_ARGMAX_MERGE){uint32_t token=1;memcpy(p->binding[2].buffer->data+p->binding[2].offset,&token,4);}
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuOperatorFinish(gpgpu_operator_session *s){CHECK(s);return GPGPU_STATUS_OK;}
unsigned gpgpuQwenStoreTiles(const gpgpu_qwen_store *s,unsigned index){(void)s;(void)index;return 1;}
gpgpu_status gpgpuQwenStoreBind(gpgpu_qwen_store *s,unsigned index,unsigned tile,gpgpu_qwen_tile *out)
{(void)s;(void)index;CHECK(tile==0);*out=(gpgpu_qwen_tile){.weight={&trace.weight,0},.n=1,.k=1,.format=GPGPU_WEIGHT_F32};return GPGPU_STATUS_OK;}
gpgpu_qwen_tensor gpgpuQwenTensor(const gpgpu_qwen_archive *a,unsigned i)
{(void)a;CHECK(i==0);return (gpgpu_qwen_tensor){.data=trace.weight.data,.format=GPGPU_WEIGHT_F32};}
void gpgpuQwenStoreGetProfile(const gpgpu_qwen_store *s,gpgpu_qwen_store_profile *p){(void)s;memset(p,0,sizeof(*p));}
/* 初始化最小受控模型以观察控制流，不调用真实Create/Verify，不向用户
 * 宣称这个合成数据就是Qwen资产。实际plan决定arena大小及view offset。 */
static void simulate(unsigned mode,unsigned rows,int fail)
{
    struct gpgpu_device d={0};gpgpu_llm_model m={.dev=&d,.wide=mode!=0,.full=mode==2};
    m.cfg=(gpgpu_llm_config){.layers=1,.capacity=rows,.hidden=rows>16?896:2,
        .intermediate=rows>16?4864:2,.vocab=3,.heads=rows>16?14:1,.kv_heads=1,
        .head_dim=rows>16?64:2,.epsilon_bits=0x358637bd};
    gpgpu_operator_session sessions[20];
    for(unsigned i=0;i<20;i++){sessions[i].id=i;m.op[i]=&sessions[i];}
    gpgpu_buffer shared={.data=calloc(1,8192),.bytes=8192};CHECK(shared.data);
    for(unsigned i=0;i<GPGPU_QWEN_TENSOR_COUNT;i++)m.weight[i]=&shared;
    /* 真实activation布局可能让QR不从0开始，因此RoPE偏移比较保存其原始基址。 */
    CHECK(plan(&m)==GPGPU_STATUS_OK);
    CHECK(gpgpuMalloc(&d,(size_t)rows*4,&m.tokens)==GPGPU_STATUS_OK);
    CHECK(gpgpuMalloc(&d,4,&m.next)==GPGPU_STATUS_OK);
    CHECK(gpgpuMalloc(&d,4096,&m.partial)==GPGPU_STATUS_OK);
    CHECK(gpgpuMalloc(&d,(size_t)rows*m.cfg.hidden*4,&m.embedding)==GPGPU_STATUS_OK);
    CHECK(gpgpuMalloc(&d,(size_t)rows*m.cfg.head_dim*4,&m.key[0])==GPGPU_STATUS_OK);
    CHECK(gpgpuMalloc(&d,(size_t)rows*m.cfg.head_dim*4,&m.value[0])==GPGPU_STATUS_OK);
    m.pack=calloc(1,GPGPU_QWEN_WORK_BYTES);m.tap_capacity=(size_t)rows*m.cfg.intermediate;
    if(m.tap_capacity<8192)m.tap_capacity=8192;
    m.wide_tap=calloc(m.tap_capacity,4);
    CHECK(m.pack&&m.wide_tap);memset(&trace,0,sizeof(trace));trace.weight=shared;trace.reject_budget=rows>16;trace.rows=rows;trace.rope_base[0]=m.activation[QB].offset;trace.rope_base[1]=m.activation[KB].offset;
    trace.fail_norm_call=fail==2?2:0;
    trace.norm_base[0][0]=m.activation[X0].offset;trace.norm_base[0][1]=m.activation[N1].offset;
    trace.norm_base[1][0]=m.activation[R1].offset;trace.norm_base[1][1]=m.activation[N2].offset;
    trace.norm_base[2][0]=m.activation[X1].offset;trace.norm_base[2][1]=m.activation[FINAL].offset;
    CHECK(gpgpuLlmProfileReset(&m,1)==GPGPU_STATUS_OK);CHECK(gpgpuLlmSetProfileObserver(&m,observe,NULL)==GPGPU_STATUS_OK);
    uint32_t input[256]={0},next=UINT32_MAX;float *logits=calloc((size_t)rows*3,4);CHECK(logits);
    gpgpu_status status=append_impl(&m,input,rows,logits,(size_t)rows*3,mode==1?NULL:&next,fail?fail_tap:NULL,NULL);
    CHECK(status==(fail?GPGPU_STATUS_IO:GPGPU_STATUS_OK));CHECK(!trace.active&&trace.enters==trace.exits);
    CHECK(trace.enters==(fail?2U:3U));CHECK(m.stats.poisoned==(unsigned)(fail!=0));
    if(!fail){CHECK(trace.norm_rows==3*rows&&trace.rope_rows==2*rows);CHECK(m.profile.layer_ns[25]>0&&m.stats.valid_tokens==rows);if(mode!=1)CHECK(next==1);}
    else{CHECK(!m.stats.valid_tokens&&next==UINT32_MAX);if(fail==2)CHECK(trace.norm_calls==2&&m.stats.dispatches==2);}
    printf("LLM_CONTROL mode=%u rows=%u fail=%d paired=%u norm_calls=%u rope_calls=%u PASS\n",mode,rows,fail,trace.exits,trace.norm_calls,trace.rope_calls);
    release(m.arena);release(m.tokens);release(m.next);release(m.partial);release(m.embedding);release(m.key[0]);release(m.value[0]);free(m.pack);free(m.wide_tap);free(shared.data);free(logits);
}
int main(int argc,char **argv)
{
    if(argc==2&&!strcmp(argv[1],"--long-only"))simulate(2,256,0);
    else{CHECK(argc==1);for(unsigned mode=0;mode<3;mode++)for(unsigned failure=0;failure<2;failure++)simulate(mode,1,failure);simulate(2,17,0);simulate(2,31,0);simulate(2,256,0);simulate(2,256,2);}
    puts("LLM_CONTROL_TOTAL=PASS");return 0;
}
