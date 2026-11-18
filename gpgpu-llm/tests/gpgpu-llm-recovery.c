/* SPDX-License-Identifier: MIT */
/* 5B-7真实guest：用同一层执行器的最小模型定位错误，不用CPU算子替代GPU。
 * 测试进程只能在独立VM以root运行：会reset、unbind及耗尽自己的fd。
 * 每例先完成K的GPU写入，再触发错误；验证逻辑KV不提交、next不发布、
 * 旧会话不再执行。最后关闭并重新open，用独立double参考证明设备可重建。
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../include/gpgpu_tiny_asset.h"
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"5B78_RECOVERY_FAIL line=%d check=%s errno=%d\n",__LINE__,#x,errno);exit(1); } } while(0)
#define OK(x) CHECK((x)==GPGPU_STATUS_OK)
#define ROOT "/sys/kernel/debug/accel/0000:00:04.0/gpgpu/"
#define SYS "/sys/bus/pci/drivers/gpgpu_accel/"
#define BDF "0000:00:04.0"
/* 这些是测试夹具上界，不是扩充产品支持的模型shape。 */
#define STEPS 8U
#define ROUNDS 16U
static uint32_t prompt[16],expected[STEPS];
static unsigned prompt_count,vocab;
static double gold[STEPS][64];
/* 夹具二进制按小端读；短文件直接失败，不读未初始化数据作期望。 */
static void readn(FILE *f,void *p,size_t n) { CHECK(fread(p,1,n,f)==n); }
static uint32_t read32(FILE *f) { unsigned char b[4];readn(f,b,4);return gpgpu_kernel_le32(b); }
/* 写满命令并关闭fd；这里只操作虚拟设备的root诊断接口。 */
static void write_path(const char *p,const char *s)
{
    int fd=open(p,O_WRONLY|O_CLOEXEC);CHECK(fd>=0);
    CHECK(write(fd,s,strlen(s))==(ssize_t)strlen(s));CHECK(!close(fd));
}
/* 每次重新打开stats采样；字段不存在必须失败，不能默认0掩盖泄漏。 */
static long long counter(const char *key)
{
    FILE *f=fopen(ROOT "stats","r");CHECK(f);char line[256],name[96];long long n;
    while(fgets(line,sizeof(line),f))if(sscanf(line,"%95s %lld",name,&n)==2&&!strcmp(key,name)){fclose(f);return n;}
    fclose(f);CHECK(!"stats字段缺失");return -1;
}
static void control(const char *s) { write_path(ROOT "control",s); }
/* 关闭file会异步排free_job；逐个资源稳定归零才算完成，不清计数制造零值。 */
static void drained(void)
{
    const char *keys[]={"contexts","jobs","images","mappings","system_bos","vram_bos","vram_bytes","pt_bytes","attachments","dma_maps","userptr_pins","userptr_dma_maps","userptr_private_refs"};
    for(unsigned r=0;r<1000;r++){
        int zero=1;for(unsigned i=0;i<sizeof(keys)/sizeof(*keys);i++)zero&=counter(keys[i])==0;
        if(zero){CHECK(counter("submitted")==counter("finished"));return;}usleep(10000);
    }CHECK(!"关闭后资源未回收");
}
/* fd是进程资源，不会出现在KMD的BO统计中。目录本身占一个fd，
 * 每次在同一位置统计，所以比较差值时一致；不把它漏算成GPU泄漏。 */
static unsigned fd_count(void)
{
    DIR *dir=opendir("/proc/self/fd");CHECK(dir);struct dirent *entry;unsigned count=0;
    while((entry=readdir(dir)))if(strcmp(entry->d_name,".")&&strcmp(entry->d_name,".."))count++;
    CHECK(!closedir(dir));return count;
}
/* asset拥有解析后权重数组；原始文件缓冲在Parse之后可释放。 */
static gpgpu_tiny_asset *asset(void)
{
    FILE *f=fopen("/tiny-1.bin","rb");CHECK(f);CHECK(!fseek(f,0,SEEK_END));long n=ftell(f);CHECK(n>0&&n<1048576);rewind(f);
    void *raw=malloc(n);CHECK(raw);readn(f,raw,n);fclose(f);
    gpgpu_tiny_asset *a;OK(gpgpuTinyParse(raw,n,&a));free(raw);CHECK(a->config.vocab<=64);return a;
}
/* gold文件同时含逐层tap与八步greedy；只跳过有界tap记录，读取独立Python
 * double参考的全部词表。每步逐元素和GPU argmax同时检查，不能只比token。 */
static void reference(void)
{
    FILE *f=fopen("/golden-1.bin","rb");CHECK(f);char magic[8];readn(f,magic,8);
    CHECK(!memcmp(magic,"GPGGLD1\0",8)&&read32(f)==1);unsigned cases=read32(f);CHECK(cases==9);
    for(unsigned c=0;c<cases;c++){
        char name[64];readn(f,name,64);unsigned nt=read32(f),tensors=read32(f);CHECK(nt<=16&&tensors<=100);
        CHECK(!fseek(f,nt*4,SEEK_CUR));
        for(unsigned i=0;i<tensors;i++){(void)read32(f);(void)read32(f);unsigned n=read32(f);CHECK(n<=65536);CHECK(!fseek(f,n*8,SEEK_CUR));}
    }
    prompt_count=read32(f);CHECK(prompt_count==3&&read32(f)==STEPS);
    for(unsigned i=0;i<prompt_count;i++)prompt[i]=read32(f);
    for(unsigned i=0;i<STEPS;i++)expected[i]=read32(f);
    for(unsigned s=0;s<STEPS;s++)for(unsigned i=0;i<vocab;i++){
        unsigned char b[8];readn(f,b,8);uint64_t raw=gpgpu_kernel_le64(b);memcpy(&gold[s][i],&raw,8);
    }CHECK(fgetc(f)==EOF);fclose(f);
}
/* 每个恢复单元新open创建独立file/context；DirectArgs只改参数来源。 */
static void create(gpgpu_tiny_asset *a,gpgpu_device **d,gpgpu_llm_model **m)
{ OK(gpgpuOpen(d));OK(gpgpuLlmCreate(*d,&a->config,a->weights,a->nweights,m));OK(gpgpuLlmDirectArgs(*m,1)); }
/* prefill首步有3行，比较最后一行；decode每次只有一行。
 * next是GPU argmax结果，CPU参考只能校验，不代替设备选择。 */
static void compare_step(gpgpu_llm_model *m,unsigned step,uint32_t *token)
{
    float logits[16*64];OK(gpgpuLlmAppend(m,step?token:prompt,step?1:prompt_count,logits,16*64,token,NULL,NULL));
    unsigned offset=step?0:(prompt_count-1)*vocab;
    for(unsigned i=0;i<vocab;i++)CHECK(isfinite(logits[offset+i])&&fabs(logits[offset+i]-gold[step][i])<=1e-3+1e-3*fabs(gold[step][i]));
    CHECK(*token==expected[step]);
}
/* close/open重建后再次比全词表，不把“能够打开设备”当成恢复成功。 */
static void reopened(gpgpu_tiny_asset *a)
{
    gpgpu_device *d;gpgpu_llm_model *m;create(a,&d,&m);uint32_t token;compare_step(m,0,&token);
    gpgpuLlmDestroy(m);gpgpuClose(d);drained();
}
enum action { ACT_DROP_IRQ,ACT_BAD_DESC,ACT_HANG,ACT_RESET,ACT_UNBIND,ACT_EMFILE,ACT_CALLBACK };
struct trigger {
    enum action action;       /* 本例只触发一个故障，tap后续调用不重复注入。 */
    int fired;
    pthread_t worker;          /* reset/unbind控制线程，不调用同一runtime的API。 */
    int fds[256];              /* 真实EMFILE持有的临时fd，恢复rlimit前逐个关闭。 */
    unsigned nfds;
    struct rlimit limit;       /* 保存原soft/hard限制，测试后不污染下一用例。 */
};
/* 同一runtime的mutex会在Wait期间持有，所以控制线程仅使用debugfs/sysfs。
 * 必须观察pending后才reset/unbind；不能靠固定sleep冒称命中了在途窗口。 */
static void *pending_action(void *opaque)
{
    struct trigger *t=opaque;unsigned i;
    for(i=0;i<2000&&!counter("pending");i++)usleep(1000);
    CHECK(i<2000);
    if(t->action==ACT_UNBIND)write_path(SYS "unbind",BDF);else control("engine_reset");
    return NULL;
}
/* K_ROPE的tap在实际GPU写K之后；在此设置下一job的诊断状态，
 * 能覆盖“模型数据已有部分写入，但全局有效长度尚未提交”的关键边界。 */
static gpgpu_status trigger(void *opaque,uint32_t layer,uint32_t stage,const float *v,size_t n)
{
    (void)layer;(void)v;(void)n;struct trigger *t=opaque;
    if(t->fired||stage!=LLM_K_ROPE)return GPGPU_STATUS_OK;
    t->fired=1;
    if(t->action==ACT_CALLBACK)return GPGPU_STATUS_IO;
    if(t->action==ACT_EMFILE){
        /* 真正降低本进程soft limit并open到EMFILE。下一次已接受VM_BIND的
         * sync_file导出失败，而不是用mock errno代替内核fd分配。 */
        CHECK(!getrlimit(RLIMIT_NOFILE,&t->limit));struct rlimit small=t->limit;small.rlim_cur=64;CHECK(!setrlimit(RLIMIT_NOFILE,&small));
        int fd;while((fd=open("/dev/null",O_RDONLY|O_CLOEXEC))>=0){CHECK(t->nfds<256);t->fds[t->nfds++]=fd;}CHECK(errno==EMFILE);
    }else if(t->action==ACT_DROP_IRQ)control("inject 1");
    else if(t->action==ACT_BAD_DESC)control("inject 2");
    else {
        /* 不敲doorbell的挂起是scheduler故障注入，与真实GPU repair timeout
         * 分开标记。后者由设备层QTest与managed准备生命周期单独验证。 */
        control("inject 4");
        if(t->action==ACT_RESET||t->action==ACT_UNBIND)CHECK(!pthread_create(&t->worker,NULL,pending_action,t));
    }
    return GPGPU_STATUS_OK;
}
/* 已提交失败与应用回调失败分开检查：前者要求底层LOST，
 * 后者设备仍健康，显式模型Reset允许从零前缀重新计算。 */
static void failure(gpgpu_tiny_asset *a,enum action action,const char *name)
{
    unsigned original_fds=fd_count();gpgpu_device *d;gpgpu_llm_model *m;create(a,&d,&m);struct trigger t={.action=action};
    long long polls=counter("poll");uint32_t token=UINT32_MAX;float output[16*64];
    gpgpu_status r=gpgpuLlmAppend(m,prompt,prompt_count,output,16*64,&token,trigger,&t);CHECK(t.fired);
    if(action==ACT_RESET||action==ACT_UNBIND)CHECK(!pthread_join(t.worker,NULL));
    if(action==ACT_EMFILE){for(unsigned i=0;i<t.nfds;i++)CHECK(!close(t.fds[i]));CHECK(!setrlimit(RLIMIT_NOFILE,&t.limit));}
    gpgpu_llm_stats before,after;OK(gpgpuLlmGetStats(m,&before));
    if(action==ACT_DROP_IRQ){
        CHECK(r==GPGPU_STATUS_OK&&token==expected[0]&&counter("poll")>polls&&!before.poisoned);
        for(unsigned i=0;i<vocab;i++){float v=output[(prompt_count-1)*vocab+i];
            CHECK(isfinite(v)&&fabs(v-gold[0][i])<=1e-3+1e-3*fabs(gold[0][i]));}
    }
    else {
        CHECK(r!=GPGPU_STATUS_OK&&before.poisoned&&!before.valid_tokens&&token==UINT32_MAX);
        CHECK(gpgpuLlmAppend(m,prompt,1,NULL,0,&token,NULL,NULL)==GPGPU_STATUS_DEVICE_LOST);
        OK(gpgpuLlmGetStats(m,&after));CHECK(after.dispatches==before.dispatches);
        if(action==ACT_CALLBACK){OK(gpgpuLlmReset(m));compare_step(m,0,&token);}
        else CHECK(gpgpuLlmReset(m)==GPGPU_STATUS_DEVICE_LOST);
    }
    gpgpuLlmDestroy(m);gpgpuClose(d);
    if(action==ACT_UNBIND)write_path(SYS "bind",BDF);
    drained();reopened(a);CHECK(fd_count()==original_fds);printf("5B78_RECOVERY case=%s status=%d poisoned=%u reopen=1 PASS\n",name,r,before.poisoned);
}
/* 准入前错误不应该poison；真实VRAM不足还要证明部分Create退账。 */
static void invalid_and_capacity(gpgpu_tiny_asset *a)
{
    gpgpu_device *d;gpgpu_llm_model *m;create(a,&d,&m);uint32_t bad=vocab,next=UINT32_MAX;gpgpu_llm_stats before,after;
    OK(gpgpuLlmGetStats(m,&before));CHECK(gpgpuLlmAppend(m,&bad,1,NULL,0,&next,NULL,NULL)==GPGPU_STATUS_INVALID);
    CHECK(gpgpuLlmAppend(m,prompt,a->config.capacity+1,NULL,0,&next,NULL,NULL)==GPGPU_STATUS_INVALID);
    OK(gpgpuLlmGetStats(m,&after));CHECK(before.dispatches==after.dispatches&&!after.poisoned&&next==UINT32_MAX);
    gpgpuLlmDestroy(m);gpgpuClose(d);drained();puts("5B78_RECOVERY case=invalid-token-shape status=1 poisoned=0 reopen=1 PASS");
    OK(gpgpuOpen(&d));gpgpu_memory_limits limits;gpgpu_memory_stats b,e;OK(gpgpuGetMemoryLimits(d,&limits));
    uint64_t available=limits.vram<limits.file?limits.vram:limits.file;CHECK(available>16384);
    gpgpu_storage *fill;OK(gpgpuStorageAlloc(d,(available-16384)&~UINT64_C(4095),&fill));OK(gpgpuGetMemoryStats(d,&b,0));m=(void *)1;
    CHECK(gpgpuLlmCreate(d,&a->config,a->weights,a->nweights,&m)==GPGPU_STATUS_NO_MEMORY&&!m);
    OK(gpgpuGetMemoryStats(d,&e,0));CHECK(b.vram==e.vram&&b.system==e.system);OK(gpgpuStorageFree(fill));gpgpuClose(d);drained();reopened(a);
    puts("5B78_RECOVERY case=vram-exhaustion status=2 poisoned=0 reopen=1 PASS");
}
/* 父进程的活模型跨fork前已无在途job；子进程经exec关闭继承file，再新建自己
 * 的GPUVM。双方使用相同runtime布局、不同token历史并发验证。
 * 子进程的close不应释放父file；新file不能读到另一个file的同GPUVA数据。 */
static void isolation(gpgpu_tiny_asset *a)
{
    gpgpu_device *d;gpgpu_llm_model *m;create(a,&d,&m);pid_t child=fork();CHECK(child>=0);
    if(!child){
        /* exec让CLOEXEC关闭继承file，不能Destroy继承模型：那会向父context
         * 发送UNMAP。新进程只接收命令选项，不借用父runtime的锁/链表。 */
        execl("/gpgpu-llm-recovery","gpgpu-llm-recovery","--isolation-child",NULL);_exit(127);}
    uint32_t token;compare_step(m,0,&token);int status;CHECK(waitpid(child,&status,0)==child&&WIFEXITED(status)&&WEXITSTATUS(status)==0);
    compare_step(m,1,&token);gpgpuLlmDestroy(m);gpgpuClose(d);drained();puts("5B78_RECOVERY case=process-isolation status=0 poisoned=0 reopen=1 PASS");
}
/* child持有真实模型和挂起job，父只在看到pending后发SIGKILL。
 * 没有借用child的runtime内存/锁，也不因进程已退出就略过设备回收。 */
static void killed(gpgpu_tiny_asset *a)
{
    int pair[2];CHECK(!pipe(pair));pid_t child=fork();CHECK(child>=0);
    if(!child){close(pair[0]);gpgpu_device *d;gpgpu_llm_model *m;create(a,&d,&m);uint32_t token;compare_step(m,0,&token);
        control("inject 4");CHECK(write(pair[1],"R",1)==1);
        (void)gpgpuLlmAppend(m,&token,1,NULL,0,&token,NULL,NULL);_exit(2);}
    close(pair[1]);char r;CHECK(read(pair[0],&r,1)==1&&r=='R');close(pair[0]);unsigned i;for(i=0;i<2000&&!counter("pending");i++)usleep(1000);CHECK(i<2000);
    CHECK(!kill(child,SIGKILL));int status;
    CHECK(waitpid(child,&status,0)==child&&WIFSIGNALED(status)&&WTERMSIG(status)==SIGKILL);drained();reopened(a);
    puts("5B78_RECOVERY case=model-sigkill status=0 poisoned=0 reopen=1 PASS");
}
/* 同一model重复使用，比较每轮实际占用和fd，累计上传计数允许增长。
 * 每轮八步均核对独立参考，不通过丢弃前几轮或减少层/词表求稳定。 */
static void stress(gpgpu_tiny_asset *a)
{
    gpgpu_device *d;gpgpu_llm_model *m;create(a,&d,&m);gpgpu_memory_stats before,after;OK(gpgpuGetMemoryStats(d,&before,0));unsigned fds=fd_count();
    for(unsigned round=0;round<ROUNDS;round++){
        OK(gpgpuLlmReset(m));uint32_t token=0;
        for(unsigned step=0;step<STEPS;step++)compare_step(m,step,&token);
        OK(gpgpuGetMemoryStats(d,&after,0));CHECK(before.vram==after.vram&&before.system==after.system&&fd_count()==fds);
        printf("5B78_STRESS round=%u steps=8 resources_stable=1 PASS\n",round);
    }gpgpuLlmDestroy(m);gpgpuClose(d);drained();
}
int main(int argc,char **argv)
{
    setvbuf(stdout,NULL,_IOLBF,0);gpgpu_tiny_asset *a=asset();vocab=a->config.vocab;reference();
    if(argc==2&&!strcmp(argv[1],"--isolation-child")){
        gpgpu_device *d;gpgpu_llm_model *m;create(a,&d,&m);uint32_t input=3,token;
        OK(gpgpuLlmAppend(m,&input,1,NULL,0,&token,NULL,NULL));OK(gpgpuLlmReset(m));compare_step(m,0,&token);
        gpgpuLlmDestroy(m);gpgpuClose(d);gpgpuTinyFree(a);return 0;
    }CHECK(argc==1);drained();
    invalid_and_capacity(a);
    const char *names[]={"drop-irq-poll","bad-descriptor","scheduler-timeout","pending-reset","pending-unbind","real-emfile","callback-after-kv"};
    for(unsigned i=0;i<7;i++)failure(a,i,names[i]);
    isolation(a);killed(a);stress(a);gpgpuTinyFree(a);
    puts("5B78_RECOVERY_TOTAL=PASS cases=11 stress_rounds=16 stress_tokens=128");return 0;
}
