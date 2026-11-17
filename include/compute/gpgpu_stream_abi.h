/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_STREAM_ABI_H
#define GPGPU_STREAM_ABI_H
/* 5A-5/6增量计算包，不重新解释旧ID。所有矩阵权重output-major[N,K]。
 * 格式1/2无scale；格式3..6每输出行沿K按32值一组，scale为正有限FP32。
 * nibble低位在先，每行独立补零；INT4的-8保留，FP4负零仍是合法编码8。 */
#define GPGPU_KERNEL_ARGMAX_MERGE 19U
#define GPGPU_KERNEL_QMAT 14U
#define GPGPU_KERNEL_ONLINE 15U
#define GPGPU_KERNEL_GATE 16U
#define GPGPU_KERNEL_SILU 17U
#define GPGPU_KERNEL_MULTIPLY 18U
#define GPGPU_WEIGHT_F32 1U
#define GPGPU_WEIGHT_BF16 2U
#define GPGPU_WEIGHT_E4M3 3U
#define GPGPU_WEIGHT_E5M2 4U
#define GPGPU_WEIGHT_E2M1 5U
#define GPGPU_WEIGHT_INT4 6U
#define GPGPU_WEIGHT_GROUP 32U
#define GPGPU_QMAT_ACCUMULATE 1U
#define GPGPU_QMAT_CACHE_A 2U
#define GPGPU_QMAT_CACHE_SCALE 4U
#define GPGPU_ONLINE_CAUSAL 1U
#define GPGPU_ONLINE_ALL_MASK 2U
#define GPGPU_ONLINE_POSITION_SHIFT 34U
#define GPGPU_ONLINE_MAX_D 128U

static inline uint32_t gpgpu_weight_row_bytes(uint32_t format,uint32_t k)
{
    if(format==GPGPU_WEIGHT_F32)return k*4;
    if(format==GPGPU_WEIGHT_BF16)return k*2;
    if(format==GPGPU_WEIGHT_E4M3||format==GPGPU_WEIGHT_E5M2)return k;
    if(format==GPGPU_WEIGHT_E2M1||format==GPGPU_WEIGHT_INT4)return (k+1)/2;
    return 0;
}
static inline enum gpgpu_contract_status gpgpu_stream_layout(uint32_t id,
    const uint8_t p[64],uint64_t bytes[8],uint32_t *mask,uint32_t *writes)
{
    uint64_t v[8];for(unsigned i=0;i<8;i++){v[i]=gpgpu_kernel_le64(p+i*8);bytes[i]=0;}
    uint64_t work=0;*mask=0;*writes=0;
    if(id==GPGPU_KERNEL_QMAT) {
        /* A,W,scale,C,(N<<32)|M,(format<<32)|K,flags,stack。
         * C+=只读一次旧C；缓存A是值缓存，fault后不缓存旧翻译。 */
        uint64_t m=(uint32_t)v[4],n=v[4]>>32,k=(uint32_t)v[5],format=v[5]>>32;
        if(!gpgpu_operator_dim(m)||!gpgpu_operator_dim(n)||!gpgpu_operator_dim(k)||format<1||format>6)return GPGPU_CONTRACT_SHAPE;
        if(v[6]&~UINT64_C(7))return GPGPU_CONTRACT_RESERVED;
        bytes[0]=m*k*4;bytes[1]=n*gpgpu_weight_row_bytes(format,k);bytes[3]=m*n*4;
        if(format>=3)bytes[2]=n*((k+31)/32)*4;else if(v[2])return GPGPU_CONTRACT_RESERVED;
        *writes=1U<<3;work=m*n*k;
    } else if(id==GPGPU_KERNEL_ARGMAX_MERGE) {
        /* logits[V],局部u32索引[count],输出u32,V,chunk,count,0,stack。
         * 只扩大词表归约，不改变旧ID12的4096元素契约。 */
        if(!v[3]||v[3]>262144||!v[4]||v[4]>4096||!v[5]||v[5]>64||
            v[5]!=(v[3]+v[4]-1)/v[4])return GPGPU_CONTRACT_SHAPE;
        if(v[6])return GPGPU_CONTRACT_RESERVED;
        bytes[0]=v[3]*4;bytes[1]=v[5]*4;bytes[2]=4;*writes=1U<<2;work=v[5];
    } else if(id==GPGPU_KERNEL_ONLINE) {
        /* Q,K,V,O,(Tk<<32)|Tq,(D<<32)|(Hkv<<16)|Hq,
         * scale_bits | (causal<<32) | (allmask<<33) | (position<<34),stack。
         * 有限输入/有限score是首版有效域；不把NaN/Inf静默当普通概率。 */
        uint64_t tq=(uint32_t)v[4],tk=v[4]>>32,hq=v[5]&65535,hkv=(v[5]>>16)&65535,d=v[5]>>32;
        uint64_t position=v[6]>>GPGPU_ONLINE_POSITION_SHIFT;
        if(!gpgpu_operator_dim(tq)||!gpgpu_operator_dim(tk)||tk>2048||!hq||!hkv||hq>256||hkv>hq||hq%hkv||!d||d>GPGPU_ONLINE_MAX_D)return GPGPU_CONTRACT_SHAPE;
        if(!gpgpu_operator_positive_f32((uint32_t)v[6])||position+tq>4096)return GPGPU_CONTRACT_RESERVED;
        bytes[0]=bytes[3]=tq*hq*d*4;bytes[1]=bytes[2]=tk*hkv*d*4;
        *writes=1U<<3;work=tq*tk*hq*d;
    } else if(id>=GPGPU_KERNEL_GATE&&id<=GPGPU_KERNEL_MULTIPLY) {
        /* gate/mul: A,B,C,N,0,0,0,stack；SiLU: A,0,C,N,0,0,0,stack。 */
        if(!gpgpu_operator_dim(v[3]))return GPGPU_CONTRACT_SHAPE;
        if(v[4]||v[5]||v[6]||(id==GPGPU_KERNEL_SILU&&v[1]))return GPGPU_CONTRACT_RESERVED;
        bytes[0]=bytes[2]=v[3]*4;if(id!=GPGPU_KERNEL_SILU)bytes[1]=bytes[0];
        *writes=1U<<2;work=v[3];
    } else return GPGPU_CONTRACT_UNKNOWN;
    if(work>GPGPU_KERNEL_MAC_LIMIT)return GPGPU_CONTRACT_SHAPE;
    bytes[7]=GPGPU_OPERATOR_STACK_BYTES;*writes|=1U<<7;
    for(unsigned i=0;i<8;i++)if(bytes[i])*mask|=1U<<i;
    return GPGPU_CONTRACT_OK;
}
static inline enum gpgpu_contract_status gpgpu_stream_validate(uint32_t id,const uint8_t p[64])
{
    uint64_t bytes[8],start[8];uint32_t mask,writes;
    enum gpgpu_contract_status rc=gpgpu_stream_layout(id,p,bytes,&mask,&writes);if(rc)return rc;
    for(unsigned i=0;i<8;i++) {
        start[i]=gpgpu_kernel_le64(p+i*8);if(!bytes[i])continue;
        if(i==7){if(start[i]<=bytes[i]||start[i]>UINT32_MAX||(start[i]&15))return GPGPU_CONTRACT_ADDRESS;start[i]-=bytes[i];}
        if(!start[i]||(start[i]&3)||start[i]>GPGPU_KERNEL_GPUVA_LIMIT-bytes[i])return GPGPU_CONTRACT_ADDRESS;
    }
    for(unsigned i=0;i<8;i++)for(unsigned j=i+1;j<8;j++)if(bytes[i]&&bytes[j]&&((writes>>i&1U)||(writes>>j&1U))&&
        start[i]<start[j]+bytes[j]&&start[j]<start[i]+bytes[i])return GPGPU_CONTRACT_ADDRESS;
    return GPGPU_CONTRACT_OK;
}
static inline const uint32_t *gpgpu_stream_body(uint32_t id,uint32_t *bytes)
{
#define STREAM_CASE(ID,NAME) case ID:*bytes=sizeof(gpgpu_body_##NAME);return gpgpu_body_##NAME
    switch(id){
    STREAM_CASE(GPGPU_KERNEL_QMAT,qmat);STREAM_CASE(GPGPU_KERNEL_ONLINE,online);
    STREAM_CASE(GPGPU_KERNEL_GATE,gate);STREAM_CASE(GPGPU_KERNEL_SILU,silu);
    STREAM_CASE(GPGPU_KERNEL_MULTIPLY,multiply);STREAM_CASE(GPGPU_KERNEL_ARGMAX_MERGE,argmax_merge);
    default:*bytes=0;return NULL;}
#undef STREAM_CASE
}
#endif
