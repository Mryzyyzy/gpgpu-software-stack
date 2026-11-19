/* SPDX-License-Identifier: MIT */
/* 验收器自身也要有负例：调用真实__wrap_chat_engine_step，单独替换GPU
 * 计算边界。全零logits的cosine未定义，不能因NaN与阈值比较为false而PASS。 */
#include "engine_verify.c"
#include <assert.h>
static float actual_head;
gpgpu_status __real_chat_engine_open(ChatEngine *e,const char *p,const uint8_t *b)
{(void)e;(void)p;(void)b;return GPGPU_STATUS_INVALID;}
void __real_chat_engine_close(ChatEngine *e){(void)e;}
gpgpu_status __real_chat_engine_reset(ChatEngine *e){(void)e;return GPGPU_STATUS_OK;}
gpgpu_status __real_chat_engine_step(ChatEngine *e,const uint32_t *t,unsigned n,uint32_t *next)
{(void)t;(void)n;e->logits[0]=actual_head;*next=0;return GPGPU_STATUS_OK;}
static void trial(float expected,float actual,gpgpu_status status)
{
    ChatEngine engine={0};uint32_t input=1,next=UINT32_MAX;
    reference=calloc(CHAT_VOCAB,sizeof(float));engine.logits=calloc(CHAT_VOCAB,sizeof(float));
    assert(reference&&engine.logits);reference[0]=expected;actual_head=actual;
    file=tmpfile();assert(file);assert(fwrite(reference,sizeof(float),CHAT_VOCAB,file)==CHAT_VOCAB);
    assert(!fflush(file));count=1;valid=verified=0;
    digest(&input,1,golden[0].digest);golden[0].offset=0;golden[0].token=0;
    assert(__wrap_chat_engine_step(&engine,&input,1,&next)==status);
    assert(valid==(status==GPGPU_STATUS_OK));
    clear();free(engine.logits);
}
int main(void)
{
    trial(1.0f,1.0f,GPGPU_STATUS_OK);       /* 有限非零相同向量保持原成功路径。 */
    trial(0.0f,0.0f,GPGPU_STATUS_IO);       /* 两份全零也不能伪造有效cosine。 */
    trial(0.0f,0.001f,GPGPU_STATUS_IO);     /* abs误差过门槛仍不足以通过NaN。 */
    trial(1.0f,NAN,GPGPU_STATUS_IO);        /* 实际logits非有限值直接拒绝。 */
    trial(NAN,1.0f,GPGPU_STATUS_IO);        /* 黄金值坏了也不应继续比较。 */
    puts("6_VERIFY_METRIC=PASS finite-match + four invalid-metric cases");return 0;
}
