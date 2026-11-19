/* SPDX-License-Identifier: MIT */
/* 独立guest数值门禁：从冻结二进制读完整151936词表reference，不让
 * CPU参考参与GPU计算。prefix/full/long分别标记，最后资源必须归零。 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/chat_engine.h"
#include "../include/chat_protocol.h"
#define REQUIRE(X) do{if(!(X)){fprintf(stderr,"6_NUMERIC_FAIL line=%d %s\n",__LINE__,#X);exit(1);}}while(0)
#define OK(X) REQUIRE((X)==GPGPU_STATUS_OK)
static void readn(FILE *f,void *p,size_t bytes){REQUIRE(fread(p,1,bytes,f)==bytes);}
static uint32_t read32(FILE *f){uint8_t raw[4];readn(f,raw,4);return chat_u32(raw);}

int main(int argc,char **argv)
{
    REQUIRE(argc==4||argc==5);setvbuf(stdout,NULL,_IOLBF,0);
    FILE *f=fopen(argv[3],"rb");REQUIRE(f);uint8_t header[64],boot[128];readn(f,header,64);
    REQUIRE(!memcmp(header,"GCHATRF1",8)&&chat_u32(header+8)==1&&chat_u32(header+24)==CHAT_VOCAB);
    unsigned layers=chat_u32(header+12),prefix=chat_u32(header+16),cases=chat_u32(header+20);
    REQUIRE(cases>0&&cases<=8&&((prefix==1&&(layers==1||layers==2||layers==4))||(!prefix&&layers==24)));
    FILE *b=fopen(argv[2],"rb");REQUIRE(b);readn(b,boot,128);REQUIRE(fgetc(b)==EOF);fclose(b);
    REQUIRE(!memcmp(boot+64,header+32,32));
    ChatEngine e={0};
    if(prefix){
        char error[128];REQUIRE(!gpgpuQwenOpen(argv[1],&e.archive,error,sizeof(error)));
        REQUIRE(!memcmp(gpgpuQwenMetadataHash(e.archive),header+32,32));
        OK(gpgpuOpen(&e.device));OK(gpgpuLlmCreateArchive(e.device,e.archive,layers,&e.model));
        OK(gpgpuLlmDirectArgs(e.model,1));e.logits=malloc(CHAT_VOCAB*4);REQUIRE(e.logits);
    }else OK(chat_engine_open(&e,argv[1],boot));
    float *reference=malloc(CHAT_VOCAB*4);REQUIRE(reference);
    unsigned checked=0,total_steps=0;
    for(unsigned c=0;c<cases;c++){
        unsigned n=read32(f),steps=read32(f);uint32_t tokens[256],expected[64];
        REQUIRE(n&&n<=256&&steps&&steps<=64&&n+steps-1<=chat_u32(header+28));
        for(unsigned j=0;j<n;j++)tokens[j]=read32(f);
        for(unsigned j=0;j<steps;j++)expected[j]=read32(f);
        int selected=argc==4||(!strcmp(argv[4],"long")?(n==256):(n!=256));
        if(!selected){REQUIRE(!fseeko(f,(off_t)steps*CHAT_VOCAB*4,SEEK_CUR));continue;}
        OK(gpgpuLlmReset(e.model));uint32_t next=0;
        for(unsigned step=0;step<steps;step++){
            printf("6_NUMERIC_BEGIN layers=%u case=%u step=%u input=%u\n",layers,c,step,step?1:n);
            if(prefix)OK(gpgpuLlmEvaluate(e.model,tokens,n,e.logits,CHAT_VOCAB,NULL,NULL));
            else OK(chat_engine_step(&e,step?&next:tokens,step?1:n,&next));
            readn(f,reference,CHAT_VOCAB*4);double max_abs=0,dot=0,aa=0,bb=0;
            unsigned top_actual=0,top_expected=0;
            for(unsigned i=0;i<CHAT_VOCAB;i++){
                double x=e.logits[i],y=reference[i],error=fabs(x-y);
                if(!isfinite(x)||!isfinite(y)||error>0.01+0.001*fabs(y)){
                    fprintf(stderr,"6_FIRST_MISMATCH layers=%u case=%u step=%u vocab=%u actual=%.9g reference=%.9g\n",layers,c,step,i,x,y);return 1;
                }
                if(error>max_abs)max_abs=error;
                dot+=x*y;aa+=x*x;bb+=y*y;
                if(x>e.logits[top_actual])top_actual=i;
                if(y>reference[top_expected])top_expected=i;
            }
            REQUIRE(dot/sqrt(aa*bb)>=0.999&&top_actual==top_expected&&top_expected==expected[step]);
            if(!prefix)REQUIRE(next==expected[step]);
            /* 独立top-5重合检查，不能只验top1与误差均值。 */
            unsigned ta[5],tb[5],overlap=0;
            for(unsigned k=0;k<5;k++){
                ta[k]=tb[k]=UINT32_MAX;
                for(unsigned i=0;i<CHAT_VOCAB;i++){
                    int used_a=0,used_b=0;for(unsigned j=0;j<k;j++){used_a|=ta[j]==i;used_b|=tb[j]==i;}
                    if(!used_a&&(ta[k]==UINT32_MAX||e.logits[i]>e.logits[ta[k]]))ta[k]=i;
                    if(!used_b&&(tb[k]==UINT32_MAX||reference[i]>reference[tb[k]]))tb[k]=i;
                }
            }
            for(unsigned i=0;i<5;i++)for(unsigned j=0;j<5;j++)overlap+=ta[i]==tb[j];
            REQUIRE(overlap>=4);total_steps++;
            printf("6_NUMERIC layers=%u case=%u step=%u next=%u logits=%u max_abs=%.9g cosine=%.12g top5=%u PASS\n",layers,c,step,expected[step],CHAT_VOCAB,max_abs,dot/sqrt(aa*bb),overlap);
        }
        checked++;
    }
    REQUIRE(fgetc(f)==EOF&&checked);fclose(f);free(reference);
    gpgpuLlmDestroy(e.model);e.model=NULL;gpgpu_memory_stats stats;OK(gpgpuGetMemoryStats(e.device,&stats,0));REQUIRE(!stats.vram&&!stats.system);
    chat_engine_close(&e);
    printf("6_NUMERIC_TOTAL=PASS layers=%u cases=%u steps=%u resources_zero=1\n",layers,checked,total_steps);return 0;
}
