/* SPDX-License-Identifier: MIT */
#include <string.h>
#include "include/gpgpu_llm.h"
/* 首版能力边界显式写出，不让未经验证的大shape进入一个长dispatch。
 * 每次投影最多16*32*64个MAC，actual tiny H=8/F=12/V=17。 */
gpgpu_status gpgpuLlmLayout(const gpgpu_llm_config *c,size_t counts[GPGPU_LLM_MAX_WEIGHTS],uint32_t *nweights)
{
    if(!c||!counts||!nweights||!c->layers||c->layers>GPGPU_LLM_MAX_LAYERS||
       !c->hidden||c->hidden>32||!c->intermediate||c->intermediate>64||
       !c->vocab||c->vocab>64||!c->heads||c->heads>8||!c->kv_heads||
       c->kv_heads>c->heads||c->heads%c->kv_heads||!c->head_dim||
       c->head_dim>32||(c->head_dim&1)||c->hidden!=c->heads*c->head_dim||
       !c->capacity||c->capacity>GPGPU_LLM_MAX_CONTEXT||c->flags||c->reserved||
       !gpgpu_operator_positive_f32(c->epsilon_bits)||
       !gpgpu_operator_positive_f32(c->theta_bits))return GPGPU_STATUS_INVALID;
    size_t out[GPGPU_LLM_MAX_WEIGHTS]={0};
    size_t h=c->hidden,f=c->intermediate,kv=c->kv_heads*c->head_dim;
    out[0]=c->vocab*h;out[1]=h;out[2]=out[3]=c->capacity*c->head_dim/2;
    for(unsigned l=0;l<c->layers;l++){
        size_t *w=out+4+l*12;
        w[LLM_NORM1]=w[LLM_NORM2]=h;
        w[LLM_WQ]=w[LLM_WO]=h*h;w[LLM_BQ]=h;
        w[LLM_WK]=w[LLM_WV]=kv*h;w[LLM_BK]=w[LLM_BV]=kv;
        w[LLM_GATE]=w[LLM_UP]=w[LLM_DOWN]=h*f;
    }
    memcpy(counts,out,sizeof(out));*nweights=4+c->layers*12;
    return GPGPU_STATUS_OK;
}
