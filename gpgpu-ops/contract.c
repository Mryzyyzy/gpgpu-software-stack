/* SPDX-License-Identifier: MIT */
#include "include/gpgpu_ops.h"
/* 每一步先除/减再乘/加，避免uint64溢出后再检查造成假合法。 */
int gpgpuTensorSpan(const struct gpgpu_tensor_desc *t,uint64_t *span)
{
    uint64_t bytes,end,expected;
    if(!t || !span || !t->rank || t->rank>4 || t->offset>t->storage_bytes) return GPGPU_CONTRACT_SHAPE;
    if(t->dtype<GPGPU_DTYPE_F32 || t->dtype>GPGPU_DTYPE_I4) return GPGPU_CONTRACT_SHAPE;
    for(unsigned i=0;i<4;i++) {
        if(i<t->rank) { if(!t->shape[i]) return GPGPU_CONTRACT_SHAPE; }
        else if(t->shape[i] || t->stride[i]) return GPGPU_CONTRACT_RESERVED;
    }
    if(t->dtype==GPGPU_DTYPE_I4 || t->dtype==GPGPU_DTYPE_E2M1) {
        /* 低nibble先，逻辑元素数与存储字节数分开；不支持任意半字节stride。 */
        if(t->rank!=1 || t->stride[0]!=0) return GPGPU_CONTRACT_SHAPE;
        bytes=t->shape[0]/2+t->shape[0]%2;
    } else {
        bytes=t->dtype==GPGPU_DTYPE_F32?4:t->dtype==GPGPU_DTYPE_BF16?2:1;
        if(t->offset%bytes) return GPGPU_CONTRACT_SHAPE;
        expected=bytes;
        /* 连续或二维转置是明确的两个合法布局，拒绝重叠/broadcast/负stride。 */
        if(t->rank==2 && t->stride[0]==bytes) {
            if(t->shape[0]>UINT64_MAX/bytes || t->stride[1]!=t->shape[0]*bytes) return GPGPU_CONTRACT_SHAPE;
        } else {
            for(unsigned j=t->rank;j>0;j--) {
                unsigned i=j-1;
                if(t->stride[i]!=expected || t->shape[i]>UINT64_MAX/expected) return GPGPU_CONTRACT_SHAPE;
                expected*=t->shape[i];
            }
        }
        end=bytes;
        for(unsigned i=0;i<t->rank;i++) {
            uint64_t n=t->shape[i]-1;
            if(t->stride[i] && n>(UINT64_MAX-end)/t->stride[i]) return GPGPU_CONTRACT_SHAPE;
            end+=n*t->stride[i];
        }
        bytes=end;
    }
    if(bytes>t->storage_bytes-t->offset) return GPGPU_CONTRACT_SHAPE;
    *span=bytes; return GPGPU_CONTRACT_OK;
}

int gpgpuTensorDisjoint(const struct gpgpu_tensor_desc *a,const struct gpgpu_tensor_desc *b)
{
    uint64_t as,bs;
    if(gpgpuTensorSpan(a,&as) || gpgpuTensorSpan(b,&bs)) return GPGPU_CONTRACT_SHAPE;
    /* Span已证明offset+span不超storage_bytes，因此下面加法不会溢出。 */
    return a->offset+as<=b->offset || b->offset+bs<=a->offset ?
           GPGPU_CONTRACT_OK : GPGPU_CONTRACT_SHAPE;
}
