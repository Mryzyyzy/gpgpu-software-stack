/* SPDX-License-Identifier: MIT */
/* host/guest共用的无GPU入口：可以独立验证解析器拒绝坏文件，不把
 * GPU初始化失败误当成文件校验成功。退出码0=合法，1=明确拒绝。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../include/gpgpu_qwen.h"
#include "../include/gpgpu_sha256.h"
int main(int argc,char **argv)
{
    if(argc==2&&!strcmp(argv[1],"--hash")){
        gpgpu_sha256 h;uint8_t digest[32],b[137];size_t n;gpgpuSha256Init(&h);
        while((n=fread(b,1,sizeof(b),stdin)))gpgpuSha256Update(&h,b,n);
        if(ferror(stdin))return 2;
        gpgpuSha256Final(&h,digest);for(unsigned i=0;i<32;i++)printf("%02x",digest[i]);puts("");return 0;
    }
    if(argc<2||argc>3)return 2;
    gpgpu_qwen_archive *a=NULL;char error[128];int r=gpgpuQwenOpen(argv[1],&a,error,sizeof(error));
    if(!r&&argc==3)r=gpgpuQwenVerify(a,strtoul(argv[2],NULL,10),error,sizeof(error));
    if(r)fprintf(stderr,"ASSET_REJECT %s\n",error);
    else puts("ASSET_ACCEPT");
    gpgpuQwenClose(a);return r?1:0;
}
