/* SPDX-License-Identifier: MIT */
/* 真guest：读取固定数据集，通过公开算子库->原runtime/fence执行。
 * reference是host独立double导出的值，不在guest调用同一近似数学helper。
 * 所有BO有非零64B偏移，首尾哨兵检测越界写；完成后检查并释放。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "../include/gpgpu_operator.h"
#define REQUIRE(x) do {if(!(x)){fprintf(stderr,"5A4 guest line %d: %s\n",__LINE__,#x);exit(1);}}while(0)
#define OK(x) REQUIRE((x)==GPGPU_STATUS_OK)
static void read_bytes(FILE *f,void *p,size_t n){REQUIRE(fread(p,1,n,f)==n);}
static uint32_t u32(FILE *f){uint8_t b[4];read_bytes(f,b,4);return gpgpu_kernel_le32(b);}
static uint64_t u64(FILE *f){uint8_t b[8];read_bytes(f,b,8);return gpgpu_kernel_le64(b);}
static void transfer(gpgpu_device *d,gpgpu_buffer *b,void *p,size_t n,int read)
{
    gpgpu_job job;if(read)OK(gpgpuMemcpyD2H(p,b,0,n,&job));else OK(gpgpuMemcpyH2D(b,0,p,n,&job));
    OK(gpgpuWait(d,job,UINT64_MAX));
}
static void run_case(gpgpu_device *d,FILE *f)
{
    unsigned id=u32(f),count=u32(f);char name[65]={0};read_bytes(f,name,64);
    REQUIRE(id>=4&&id<=12&&count<=6);
    gpgpu_operator_params p={0};for(unsigned i=0;i<7;i++)p.scalar[i]=u64(f);
    gpgpu_buffer *buffers[7]={0};uint8_t *host[7]={0};double *gold[7]={0};
    uint32_t kinds[7]={0},outputs[7]={0};size_t sizes[7]={0};
    for(unsigned i=0;i<count;i++) {
        unsigned slot=u32(f),kind=u32(f),input=u32(f),output=u32(f);
        REQUIRE(slot<6&&!buffers[slot]&&(kind==1||kind==2)&&input<(1U<<24)&&output<(1U<<24));
        kinds[slot]=kind;outputs[slot]=output;sizes[slot]=(size_t)(input>output?input:output)*4;
        REQUIRE(sizes[slot]);host[slot]=malloc(sizes[slot]+128);REQUIRE(host[slot]);
        memset(host[slot],0xa5,sizes[slot]+128);
        read_bytes(f,host[slot]+64,input*4);
        if(output){gold[slot]=malloc((size_t)output*8);REQUIRE(gold[slot]);for(unsigned z=0;z<output;z++){uint64_t bits=u64(f);memcpy(&gold[slot][z],&bits,8);}}
        OK(gpgpuMalloc(d,sizes[slot]+128,&buffers[slot]));
        transfer(d,buffers[slot],host[slot],sizes[slot]+128,0);
        p.binding[slot]=(gpgpu_arg_binding){buffers[slot],64};
    }
    OK(gpgpuOperatorRun(d,id,&p));
    double error=0;
    for(unsigned i=0;i<7;i++)if(buffers[i]) {
        transfer(d,buffers[i],host[i],sizes[i]+128,1);
        for(unsigned z=0;z<64;z++)REQUIRE(host[i][z]==0xa5&&host[i][64+sizes[i]+z]==0xa5);
        for(unsigned z=0;z<outputs[i];z++) {
            uint32_t raw=gpgpu_kernel_le32(host[i]+64+z*4);float f32;memcpy(&f32,&raw,4);
            double actual=kinds[i]==2?(double)raw:f32,expected=gold[i][z];
            if(isnan(expected)){REQUIRE(isnan(actual));continue;}
            if(isinf(expected)){REQUIRE(actual==expected);continue;}
            double diff=fabs(actual-expected),atol=id==11?1e-5:5e-5,rtol=id==11?1e-4:5e-4;
            if(kinds[i]==2)REQUIRE(actual==expected);else REQUIRE(isfinite(actual)&&diff<=atol+rtol*fabs(expected));
            if(diff>error)error=diff;
        }
        gpgpuFree(buffers[i]);free(host[i]);free(gold[i]);
    }
    printf("5A4_CASE %u %s max_abs=%.9g PASS\n",id,name,error);
}
static void aliases(gpgpu_device *d)
{
    /* 两个不同view同一storage的重叠范围要拒绝；不同物理offset应允许。
     * 这是实际driver/runtime对象，不能仅用两个相等C指针的host单测代替。 */
    gpgpu_storage *storage;gpgpu_buffer *a,*b;gpgpu_operator_params p={0};
    OK(gpgpuStorageAlloc(d,8192,&storage));OK(gpgpuStorageMap(storage,0,4096,&a));OK(gpgpuStorageMap(storage,0,4096,&b));
    p.scalar[2]=1;p.scalar[3]=4;p.binding[0].buffer=a;p.binding[1].buffer=b;
    REQUIRE(gpgpuOperatorRun(d,6,&p)==GPGPU_STATUS_INVALID);
    OK(gpgpuStorageUnmap(b));OK(gpgpuStorageMap(storage,4096,4096,&b));p.binding[1].buffer=b;
    OK(gpgpuOperatorRun(d,6,&p));float out[4];transfer(d,b,out,sizeof(out),1);
    for(unsigned i=0;i<4;i++)REQUIRE(out[i]==0.25f);
    p.flags=1;REQUIRE(gpgpuOperatorRun(d,6,&p)==GPGPU_STATUS_INVALID);p.flags=0;
    p.binding[0].offset=4092;REQUIRE(gpgpuOperatorRun(d,6,&p)==GPGPU_STATUS_INVALID);
    OK(gpgpuStorageUnmap(a));OK(gpgpuStorageUnmap(b));OK(gpgpuStorageFree(storage));
    puts("5A4_NATIVE storage-alias/range/flags PASS");
}
static void tied_weights(gpgpu_device *d)
{
    /* 同一个W BO先供embedding读，再供LM head读，中间不重新上传权重。
     * 用独立CPU dot比较logits，不能假设argmax必然等于输入token。 */
    float weight[15],embedding[6],logits[10];uint32_t tokens[2]={4,0},winner[2];
    for(unsigned i=0;i<15;i++)weight[i]=((int)i-6)*0.125f;
    gpgpu_buffer *w,*token,*e,*out,*idx;
    OK(gpgpuMalloc(d,sizeof(weight),&w));OK(gpgpuMalloc(d,sizeof(tokens),&token));
    OK(gpgpuMalloc(d,sizeof(embedding),&e));OK(gpgpuMalloc(d,sizeof(logits),&out));OK(gpgpuMalloc(d,sizeof(winner),&idx));
    transfer(d,w,weight,sizeof(weight),0);transfer(d,token,tokens,sizeof(tokens),0);
    gpgpu_operator_params p={0};p.scalar[3]=2;p.scalar[4]=5;p.scalar[5]=3;
    p.binding[0].buffer=token;p.binding[1].buffer=w;p.binding[2].buffer=e;OK(gpgpuOperatorRun(d,10,&p));
    p.binding[0].buffer=e;p.binding[2].buffer=out;OK(gpgpuOperatorRun(d,11,&p));
    transfer(d,e,embedding,sizeof(embedding),1);transfer(d,out,logits,sizeof(logits),1);
    memset(&p,0,sizeof(p));p.scalar[2]=2;p.scalar[3]=5;p.binding[0].buffer=out;p.binding[1].buffer=idx;
    OK(gpgpuOperatorRun(d,12,&p));transfer(d,idx,winner,sizeof(winner),1);
    for(unsigned r=0;r<2;r++) {
        double best=-INFINITY;unsigned expected=0;
        for(unsigned j=0;j<5;j++) {
            double dot=0;for(unsigned k=0;k<3;k++){REQUIRE(embedding[r*3+k]==weight[tokens[r]*3+k]);dot+=(double)weight[tokens[r]*3+k]*weight[j*3+k];}
            REQUIRE(fabs(logits[r*5+j]-dot)<1e-5);
            if(dot>best){best=dot;expected=j;}
        }
        REQUIRE(winner[r]==expected);
    }
    gpgpuFree(idx);gpgpuFree(out);gpgpuFree(e);gpgpuFree(token);gpgpuFree(w);
    puts("5A4_NATIVE tied-weights PASS");
}
static void attention_chain(gpgpu_device *d)
{
    /* GQA Hq=4/Hkv=2、D=2、decode position=1：key2必须被mask。
     * 显式score/probability BO把三步连起来；不是在线attention/融合实现。 */
    float q[8]={1,2,3,4,5,6,7,8};
    float k[12]={1,-1,2,-2,0.5f,1,-0.5f,2,9,9,9,9};
    float v[12]={1,3,2,4,5,7,6,8,99,99,99,99},result[8];
    gpgpu_buffer *qb,*kb,*vb,*score,*prob,*out;
    OK(gpgpuMalloc(d,sizeof(q),&qb));OK(gpgpuMalloc(d,sizeof(k),&kb));OK(gpgpuMalloc(d,sizeof(v),&vb));
    OK(gpgpuMalloc(d,48,&score));OK(gpgpuMalloc(d,48,&prob));OK(gpgpuMalloc(d,sizeof(result),&out));
    transfer(d,qb,q,sizeof(q),0);transfer(d,kb,k,sizeof(k),0);transfer(d,vb,v,sizeof(v),0);
    uint64_t dimensions=(UINT64_C(2)<<32)|(2U<<16)|4U;
    gpgpu_operator_params p={0};p.binding[0].buffer=qb;p.binding[1].buffer=kb;p.binding[2].buffer=score;
    p.scalar[3]=(UINT64_C(3)<<32)|1;p.scalar[4]=dimensions;p.scalar[5]=(UINT64_C(1)<<32)|0x3f000000U;p.scalar[6]=1;
    OK(gpgpuOperatorRun(d,7,&p));
    memset(&p,0,sizeof(p));p.binding[0].buffer=score;p.binding[1].buffer=prob;p.scalar[2]=4;p.scalar[3]=3;
    OK(gpgpuOperatorRun(d,6,&p));
    memset(&p,0,sizeof(p));p.binding[0].buffer=prob;p.binding[1].buffer=vb;p.binding[2].buffer=out;
    p.scalar[3]=(UINT64_C(3)<<32)|1;p.scalar[4]=dimensions;OK(gpgpuOperatorRun(d,8,&p));
    transfer(d,out,result,sizeof(result),1);
    for(unsigned h=0;h<4;h++) {
        unsigned kv=h/2;double s0=0,s1=0;
        for(unsigned z=0;z<2;z++){s0+=(double)q[h*2+z]*k[kv*2+z]*0.5;s1+=(double)q[h*2+z]*k[(2+kv)*2+z]*0.5;}
        double max=s0>s1?s0:s1,a=exp(s0-max),b=exp(s1-max);
        for(unsigned z=0;z<2;z++){double reference=(a*v[kv*2+z]+b*v[(2+kv)*2+z])/(a+b);REQUIRE(fabs(result[h*2+z]-reference)<=5e-5+5e-4*fabs(reference));}
    }
    gpgpuFree(out);gpgpuFree(prob);gpgpuFree(score);gpgpuFree(vb);gpgpuFree(kb);gpgpuFree(qb);
    puts("5A4_NATIVE gqa-attention-chain PASS");
}
int main(void)
{
    gpgpu_device *d;OK(gpgpuOpen(&d));gpgpu_compute_info info;OK(gpgpuGetComputeInfo(d,&info));
    REQUIRE(info.kernel_abi==0x10000&&(info.builtin_mask&0x1fff)==0x1fff&&(info.fast_mask&0x1ffe)==0x1ffe);
    printf("5A4_BACKEND=%u\n",info.backend);
    FILE *f=fopen("/gpgpu-operator-vectors.bin","rb");REQUIRE(f);char magic[8];read_bytes(f,magic,8);REQUIRE(!memcmp(magic,"GPGOPV1\0",8));
    unsigned cases=u32(f);REQUIRE(cases&&cases<=64);
    for(unsigned i=0;i<cases;i++)run_case(d,f);
    REQUIRE(fgetc(f)==EOF);fclose(f);aliases(d);tied_weights(d);attention_chain(d);gpgpuClose(d);
    puts("5A4_GUEST=PASS");return 0;
}
