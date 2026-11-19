/* SPDX-License-Identifier: MIT */
/* 定向复现“取消完成时先清busy、后发布新epoch”的并发准入窗口。
 * 直接包含真实worker编排，只替换计算边界；不靠概率循环抢几微秒。
 * stats第4次调用恰在终态快照准备期间，用条件变量让I/O准入先运行。 */
#define main chat_worker_program_main
#include "../worker.c"
#undef main
#include <assert.h>

static pthread_mutex_t gate_lock=PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_changed=PTHREAD_COND_INITIALIZER;
static unsigned stats_calls;
static int paused,resume_stats;
static Worker *subject;
static unsigned model_valid;

/* 数学不是本测试对象；成功step后模拟用户取消，迫使真实代码Reset并
 * 推进epoch。随后I/O不得再按旧账本准入新的GENERATE。 */
gpgpu_status chat_engine_open(ChatEngine *e,const char *p,const uint8_t boot[128])
{(void)e;(void)p;(void)boot;return GPGPU_STATUS_INVALID;}
void chat_engine_close(ChatEngine *e){(void)e;}
gpgpu_status chat_engine_step(ChatEngine *e,const uint32_t *p,unsigned n,uint32_t *next)
{
    (void)e;(void)p;model_valid+=n;*next=2;
    pthread_mutex_lock(&subject->lock);subject->stop=1;pthread_mutex_unlock(&subject->lock);
    return GPGPU_STATUS_OK;
}
gpgpu_status chat_engine_reset(ChatEngine *e)
{(void)e;model_valid=0;return GPGPU_STATUS_OK;}
gpgpu_status chat_engine_stats(ChatEngine *e,gpgpu_llm_stats *out)
{
    (void)e;
    pthread_mutex_lock(&gate_lock);
    if(++stats_calls==4){
        paused=1;pthread_cond_broadcast(&gate_changed);
        while(!resume_stats)pthread_cond_wait(&gate_changed,&gate_lock);
    }
    pthread_mutex_unlock(&gate_lock);
    memset(out,0,sizeof(*out));out->valid_tokens=model_valid;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuLlmGetProfile(const gpgpu_llm_model *m,gpgpu_llm_profile *p)
{(void)m;memset(p,0,sizeof(*p));return GPGPU_STATUS_OK;}
gpgpu_status gpgpuGetMemoryStats(gpgpu_device *d,gpgpu_memory_stats *m,int flags)
{(void)d;(void)flags;memset(m,0,sizeof(*m));return GPGPU_STATUS_OK;}

static void *compute(void *arg)
{generate_request(arg,1,1,1);return NULL;}

static void generate_payload(uint8_t *out,uint64_t epoch,unsigned base,const uint8_t digest[32])
{
    chat_put64(out,epoch);chat_put64(out+8,base);chat_put32(out+16,1);
    chat_put32(out+20,1);memcpy(out+24,digest,32);chat_put32(out+56,3);
}

int main(void)
{
    Worker w={0};subject=&w;w.fd=w.wake[0]=w.wake[1]=-1;
    pthread_mutex_init(&w.lock,NULL);pthread_cond_init(&w.changed,NULL);
    w.ready=w.busy=1;w.epoch=55;w.active_id=w.last_id=1;w.input[0]=1;
    w.engine.model=(void *)1;chat_put32(w.boot+12,CHAT_CONTEXT);
    pthread_t thread;assert(!pthread_create(&thread,NULL,compute,&w));
    pthread_mutex_lock(&gate_lock);
    struct timespec limit;clock_gettime(CLOCK_REALTIME,&limit);limit.tv_sec+=5;
    while(!paused)assert(!pthread_cond_timedwait(&gate_changed,&gate_lock,&limit));
    pthread_mutex_unlock(&gate_lock);

    /* 此时模型已Reset，但新state尚未发布。真实request必须见busy，
     * 而不是用state里旧epoch=55、valid=1把新job排进已清空的KV。 */
    uint8_t payload[CHAT_GENERATE_BYTES+4],old_digest[32];
    memcpy(old_digest,w.state+32,32);generate_payload(payload,55,1,old_digest);
    request(&w,CHAT_GENERATE,2,payload,sizeof(payload));
    pthread_mutex_lock(&w.lock);
    Output *reply=&w.out[(w.out_begin+w.out_count-1)%CHAT_OUT_SLOTS];
    assert(chat_u32(reply->data+CHAT_HEADER)==CHAT_BUSY);
    assert(w.busy&&!w.job&&w.active_id==1);
    pthread_mutex_unlock(&w.lock);

    pthread_mutex_lock(&gate_lock);resume_stats=1;
    pthread_cond_broadcast(&gate_changed);pthread_mutex_unlock(&gate_lock);
    assert(!pthread_join(thread,NULL));
    assert(!w.busy&&!w.valid&&chat_u64(w.state)==56&&chat_u64(w.state+8)==0);

    /* 发布之后旧epoch明确拒绝；用新快照提交才可准入。 */
    request(&w,CHAT_GENERATE,3,payload,sizeof(payload));
    reply=&w.out[(w.out_begin+w.out_count-1)%CHAT_OUT_SLOTS];
    assert(chat_u32(reply->data+CHAT_HEADER)==CHAT_BAD_EPOCH);
    generate_payload(payload,56,0,w.state+32);
    request(&w,CHAT_GENERATE,4,payload,sizeof(payload));
    assert(w.busy&&w.job&&w.active_id==4&&w.token_count==1&&w.input[0]==3);
    pthread_mutex_destroy(&w.lock);pthread_cond_destroy(&w.changed);
    puts("6_PUBLICATION=PASS old-epoch never admitted during final snapshot");
    return 0;
}
