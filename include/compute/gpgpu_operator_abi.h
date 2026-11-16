/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_OPERATOR_ABI_H
#define GPGPU_OPERATOR_ABI_H
/* 由gpgpu_kernel_abi.h在基本类型/字节编码/ID定义后包含。
 * 以下规则同时给host库、guest程序和设备使用；只检查布局/整数范围，
 * 不接触host指针，不替代GPUVM逐次权限检查。
 * 新算子slot7统一为4KiB guest栈顶，16B对齐；旧1/2/3/13包不变。 */
#define GPGPU_OPERATOR_STACK_BYTES 4096U
#define GPGPU_OPERATOR_HEAD_LIMIT 256U
#define GPGPU_OPERATOR_POSITION_LIMIT 4096U
#define GPGPU_OPERATOR_CAUSAL 1U
#define GPGPU_OPERATOR_NEW_BUILTIN_MASK UINT64_C(0x1fff)
#define GPGPU_OPERATOR_NEW_FAST_MASK UINT64_C(0x1ffe)

static inline const uint32_t *gpgpu_operator_body(uint32_t id, uint32_t *bytes)
{
#define GPGPU_BODY_CASE(ID, NAME) case ID: *bytes=sizeof(gpgpu_body_##NAME);return gpgpu_body_##NAME
    switch(id) {
    GPGPU_BODY_CASE(4,rmsnorm);
    GPGPU_BODY_CASE(5,rope);
    GPGPU_BODY_CASE(6,softmax);
    GPGPU_BODY_CASE(7,qk);
    GPGPU_BODY_CASE(8,pv);
    GPGPU_BODY_CASE(9,mlp);
    GPGPU_BODY_CASE(10,embedding);
    GPGPU_BODY_CASE(11,lm_head);
    GPGPU_BODY_CASE(12,argmax);
    default:*bytes=0;return NULL;
    }
#undef GPGPU_BODY_CASE
}
static inline int gpgpu_operator_positive_f32(uint64_t u)
{
    /* 不经过host FPU：拒绝负数、零、Inf/NaN和槽高32位脏数据。 */
    return u && u<UINT64_C(0x7f800000);
}
static inline int gpgpu_operator_dim(uint64_t n)
{
    return n && n<=GPGPU_KERNEL_DIM_LIMIT;
}

/* 返回每个地址槽的精确字节范围和读写集合。stack返回4096B，但地址指向
 * 末尾；其余槽指向范围开头。未使用槽必须0，拒绝未定义stride/模式。
 * footprint计算使用u64并先限制各维，再乘；不会按guest长度malloc。 */
static inline enum gpgpu_contract_status gpgpu_operator_layout(
    uint32_t id, const uint8_t p[64], uint64_t bytes[8],
    uint32_t *address_mask, uint32_t *write_mask)
{
    uint64_t v[8],work=0;
    for(unsigned i=0;i<8;i++){v[i]=gpgpu_kernel_le64(p+i*8);bytes[i]=0;}
    *address_mask=0;*write_mask=0;
    switch(id) {
    case GPGPU_KERNEL_RMSNORM:
        /* X[rows,N],weight[N],Y[rows,N],rows,N,eps_bits,0,stack。 */
        if(!gpgpu_operator_dim(v[3])||!gpgpu_operator_dim(v[4]))return GPGPU_CONTRACT_SHAPE;
        if(!gpgpu_operator_positive_f32(v[5])||v[6])return GPGPU_CONTRACT_RESERVED;
        bytes[0]=bytes[2]=v[3]*v[4]*4;bytes[1]=v[4]*4;*write_mask=4;work=v[3]*v[4];
        break;
    case GPGPU_KERNEL_ROPE: {
        /* X,cos,sin,Y,T,(D<<32)|heads,position,stack；半区旋转。 */
        uint64_t h=(uint32_t)v[5],d=v[5]>>32;
        if(!gpgpu_operator_dim(v[4])||!gpgpu_operator_dim(h)||!gpgpu_operator_dim(d)||(d&1)||
           v[6]>GPGPU_OPERATOR_POSITION_LIMIT||v[4]+v[6]>GPGPU_OPERATOR_POSITION_LIMIT)return GPGPU_CONTRACT_SHAPE;
        bytes[0]=bytes[3]=v[4]*h*d*4;bytes[1]=bytes[2]=(v[6]+v[4])*(d/2)*4;
        *write_mask=8;work=v[4]*h*d;break;
    }
    case GPGPU_KERNEL_SOFTMAX:
    case GPGPU_KERNEL_ARGMAX:
        /* X,Y,rows,N,0,0,0,stack；argmax输出u32，其他为FP32。 */
        if(!gpgpu_operator_dim(v[2])||!gpgpu_operator_dim(v[3]))return GPGPU_CONTRACT_SHAPE;
        if(v[4]||v[5]||v[6])return GPGPU_CONTRACT_RESERVED;
        bytes[0]=v[2]*v[3]*4;bytes[1]=id==GPGPU_KERNEL_ARGMAX?v[2]*4:bytes[0];
        *write_mask=2;work=v[2]*v[3];break;
    case GPGPU_KERNEL_QK:
    case GPGPU_KERNEL_PV: {
        /* A,B,C,(Tk<<32)|Tq,(D<<32)|(Hkv<<16)|Hq,scale/causal,pos,stack。
         * PV不使用scale/pos，这两个槽必须0。张量布局详见公开协议表。 */
        uint64_t tq=(uint32_t)v[3],tk=v[3]>>32,hq=v[4]&65535,hkv=(v[4]>>16)&65535,d=v[4]>>32;
        if(!gpgpu_operator_dim(tq)||!gpgpu_operator_dim(tk)||!gpgpu_operator_dim(d)||
           !hq||!hkv||hq>GPGPU_OPERATOR_HEAD_LIMIT||hkv>hq||hq%hkv)return GPGPU_CONTRACT_SHAPE;
        if(id==GPGPU_KERNEL_QK) {
            if(!gpgpu_operator_positive_f32((uint32_t)v[5])||(v[5]>>32)>GPGPU_OPERATOR_CAUSAL||
               v[6]>GPGPU_OPERATOR_POSITION_LIMIT||v[6]+tq>GPGPU_OPERATOR_POSITION_LIMIT)return GPGPU_CONTRACT_RESERVED;
            bytes[0]=tq*hq*d*4;bytes[1]=tk*hkv*d*4;bytes[2]=hq*tq*tk*4;
        } else {
            if(v[5]||v[6])return GPGPU_CONTRACT_RESERVED;
            bytes[0]=hq*tq*tk*4;bytes[1]=tk*hkv*d*4;bytes[2]=tq*hq*d*4;
        }
        *write_mask=4;work=tq*tk*hq*d;break;
    }
    case GPGPU_KERNEL_MLP: {
        /* X,Wgate,Wup,Wdown,tmp,Y,(F<<32)|(H<<16)|T,stack。
         * tmp是三张[T,F]中间面；输出和tmp都是写集合，二者也不可别名。 */
        uint64_t t=v[6]&65535,h=(v[6]>>16)&65535,f=(v[6]>>32)&65535;
        if(v[6]>>48||!gpgpu_operator_dim(t)||!gpgpu_operator_dim(h)||!gpgpu_operator_dim(f))return GPGPU_CONTRACT_SHAPE;
        bytes[0]=bytes[5]=t*h*4;bytes[1]=bytes[2]=bytes[3]=h*f*4;bytes[4]=3*t*f*4;
        *write_mask=(1U<<4)|(1U<<5);work=3*t*h*f;break;
    }
    case GPGPU_KERNEL_EMBEDDING:
    case GPGPU_KERNEL_LM_HEAD:
        /* input,W,Y,T,V,H,0,stack；W为output-major[V,H]。
         * embedding输入T个u32 token，LM head输入[T,H]浮点。 */
        if(!gpgpu_operator_dim(v[3])||!gpgpu_operator_dim(v[4])||!gpgpu_operator_dim(v[5]))return GPGPU_CONTRACT_SHAPE;
        if(v[6])return GPGPU_CONTRACT_RESERVED;
        bytes[0]=v[3]*(id==GPGPU_KERNEL_EMBEDDING?1:v[5])*4;
        bytes[1]=v[4]*v[5]*4;bytes[2]=v[3]*(id==GPGPU_KERNEL_EMBEDDING?v[5]:v[4])*4;
        *write_mask=4;work=id==GPGPU_KERNEL_EMBEDDING?v[3]*v[5]:v[3]*v[4]*v[5];break;
    default:return GPGPU_CONTRACT_UNKNOWN;
    }
    if(work>GPGPU_KERNEL_MAC_LIMIT)return GPGPU_CONTRACT_SHAPE;
    for(unsigned i=0;i<7;i++) {
        if(bytes[i]>GPGPU_KERNEL_GPUVA_LIMIT)return GPGPU_CONTRACT_SHAPE;
        if(bytes[i])*address_mask|=1U<<i;
    }
    bytes[7]=GPGPU_OPERATOR_STACK_BYTES;
    *address_mask|=1U<<7;*write_mask|=1U<<7;
    return GPGPU_CONTRACT_OK;
}

static inline enum gpgpu_contract_status gpgpu_operator_validate_args(uint32_t id,const uint8_t p[64])
{
    uint64_t bytes[8],start[8];uint32_t mask,writes;
    enum gpgpu_contract_status rc=gpgpu_operator_layout(id,p,bytes,&mask,&writes);
    if(rc)return rc;
    for(unsigned i=0;i<8;i++) {
        start[i]=gpgpu_kernel_le64(p+i*8);
        if(!(mask&(1U<<i)))continue;
        if(i==7) {
            if(start[i]<=bytes[i]||(start[i]&15)||start[i]>UINT32_MAX)return GPGPU_CONTRACT_ADDRESS;
            start[i]-=bytes[i];
        }
        if(!start[i]||(start[i]&3)||start[i]>GPGPU_KERNEL_GPUVA_LIMIT-bytes[i])return GPGPU_CONTRACT_ADDRESS;
    }
    for(unsigned i=0;i<8;i++)for(unsigned j=i+1;j<8;j++)
        if(bytes[i]&&bytes[j]&&((writes>>i)&1U || (writes>>j)&1U)&&
           start[i]<start[j]+bytes[j]&&start[j]<start[i]+bytes[i])return GPGPU_CONTRACT_ADDRESS;
    return GPGPU_CONTRACT_OK;
}
#endif
