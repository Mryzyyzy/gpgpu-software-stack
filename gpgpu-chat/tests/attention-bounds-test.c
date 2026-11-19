/* SPDX-License-Identifier: MIT */
/* 直接测试产品LLM编排，只替换GPU提交/下载边界，不执行或冒称GPU数学。
 * 覆盖非零历史位置、256尾部、策略关闭、tap原形状和中途提交失败。
 * 真正的浮点等价由独立Instruct全词表/长输入guest另验。 */
#include <stdio.h>
#include "../../gpgpu-llm/llm.c"
#define CHECK(x) do{if(!(x)){fprintf(stderr,"ATTENTION_BOUNDS_FAIL line=%d %s\n",__LINE__,#x);exit(1);}}while(0)
#define TEST_SCALE_RSQRT64 UINT32_C(0x3e000000) /* FP32的1/sqrt(64)=0.125。 */
struct gpgpu_device {unsigned marker;};
struct gpgpu_buffer {unsigned marker;};
struct gpgpu_operator_session {unsigned id;};
static struct {
    unsigned t,pos,total,calls,taps,keys_sum;
    int bounded,tapped,fail;
    gpgpu_buffer *arena,*key,*value;
} trace;

gpgpu_status gpgpuOperatorEnqueue(gpgpu_operator_session *s,const gpgpu_operator_params *p)
{
    unsigned query=trace.calls/3,stage=trace.calls%3;
    unsigned keys=trace.bounded&&!trace.tapped?trace.pos+query+1:trace.total;
    static const unsigned order[]={GPGPU_KERNEL_QK,GPGPU_KERNEL_SOFTMAX,GPGPU_KERNEL_PV};
    CHECK(query<trace.t&&s->id==order[stage]);
    /* QK、Softmax、PV必须对同一个紧凑[H,keys]张量达成一致；只改
     * QK的Tk而忘记Softmax/PV，会读取旧尾部或把head行边界解释错。 */
    if(!stage){
        CHECK(p->binding[0].buffer==trace.arena&&p->binding[0].offset==(size_t)query*896*4);
        CHECK(p->binding[1].buffer==trace.key);
        CHECK(p->scalar[3]==((uint64_t)keys<<32|1)&&p->scalar[6]==trace.pos+query);
        CHECK(p->scalar[4]==((uint64_t)64<<32|(uint64_t)2<<16|14));
        CHECK(p->scalar[5]==(UINT64_C(1)<<32|TEST_SCALE_RSQRT64));
        trace.keys_sum+=keys;
    }else if(stage==1){CHECK(p->scalar[2]==14&&p->scalar[3]==keys);}
    else{
        CHECK(p->binding[1].buffer==trace.value&&p->scalar[3]==((uint64_t)keys<<32|1));
        CHECK(p->binding[2].offset==4096+(size_t)query*896*4);
    }
    trace.calls++;
    if(trace.fail&&query==1&&stage==1)return GPGPU_STATUS_IO;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuOperatorFinish(gpgpu_operator_session *s)
{CHECK(s);return GPGPU_STATUS_OK;}
gpgpu_status gpgpuMemcpyD2H(void *out,gpgpu_buffer *b,size_t off,size_t bytes,gpgpu_job *job)
{(void)off;CHECK(trace.tapped&&b==trace.arena);memset(out,0,bytes);job->id=1;return GPGPU_STATUS_OK;}
gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *b,size_t off,const void *p,size_t bytes,gpgpu_job *job)
{(void)b;(void)off;(void)p;(void)bytes;(void)job;CHECK(0);return GPGPU_STATUS_IO;}
gpgpu_status gpgpuWait(gpgpu_device *d,gpgpu_job job,uint64_t timeout)
{(void)d;CHECK(job.id==1&&timeout==UINT64_MAX);return GPGPU_STATUS_OK;}
static gpgpu_status inspect(void *ctx,uint32_t layer,uint32_t stage,const float *values,size_t count)
{
    (void)ctx;CHECK(!layer&&values&&(stage==LLM_SCORE||stage==LLM_PROB));
    CHECK(count==(size_t)14*trace.total);trace.taps++;return GPGPU_STATUS_OK;
}
static void scenario(unsigned pos,unsigned t,int enabled,int tapped,int fail)
{
    gpgpu_device device={0};gpgpu_buffer arena={0},key={0},value={0};
    gpgpu_operator_session operators[20];for(unsigned id=0;id<20;id++)operators[id].id=id;
    gpgpu_llm_model m={.dev=&device,.full=1,.wide=1,.arena=&arena};
    m.scale_bits=TEST_SCALE_RSQRT64;
    m.cfg=(gpgpu_llm_config){.hidden=896,.heads=14,.kv_heads=2,.head_dim=64,.capacity=256};
    m.activation[ATT].offset=4096;m.key[0]=&key;m.value[0]=&value;
    for(unsigned id=0;id<20;id++)m.op[id]=&operators[id];
    m.tap_capacity=14*256;m.wide_tap=calloc(m.tap_capacity,4);CHECK(m.wide_tap);
    trace=(__typeof__(trace)){.t=t,.pos=pos,.total=pos+t,.bounded=enabled,.tapped=tapped,
        .fail=fail,.arena=&arena,.key=&key,.value=&value};
    CHECK(gpgpuLlmCausalBounds(&m,enabled)==GPGPU_STATUS_OK);
    CHECK(attention_full(&m,0,t,pos+t,pos,tapped?inspect:NULL,NULL)==(fail?GPGPU_STATUS_IO:GPGPU_STATUS_OK));
    if(fail)CHECK(trace.calls==5); /* 第二个query的Softmax失败，PV/后续query不再提交。 */
    else{
        CHECK(trace.calls==3*t&&trace.taps==(tapped?2*t:0));
        unsigned expected=enabled&&!tapped?t*pos+t*(t+1)/2:t*(pos+t);
        CHECK(trace.keys_sum==expected);
    }
    printf("ATTENTION_BOUNDS pos=%u input=%u enabled=%d tap=%d fail=%d keys=%u PASS\n",
        pos,t,enabled,tapped,fail,trace.keys_sum);
    free(m.wide_tap);
}
int main(void)
{
    gpgpu_llm_model invalid={0};
    CHECK(gpgpuLlmCausalBounds(NULL,1)==GPGPU_STATUS_INVALID);
    CHECK(gpgpuLlmCausalBounds(&invalid,1)==GPGPU_STATUS_INVALID);
    invalid.full=1;CHECK(gpgpuLlmCausalBounds(&invalid,2)==GPGPU_STATUS_INVALID);
    invalid.profile_active=1;CHECK(gpgpuLlmCausalBounds(&invalid,1)==GPGPU_STATUS_BUSY);
    for(unsigned enabled=0;enabled<2;enabled++){
        scenario(0,1,enabled,0,0);scenario(7,17,enabled,0,0);
        scenario(0,256,enabled,0,0);scenario(255,1,enabled,0,0);
        scenario(7,17,enabled,1,0);scenario(7,17,enabled,0,1);
    }
    puts("ATTENTION_BOUNDS_TOTAL=PASS");return 0;
}
