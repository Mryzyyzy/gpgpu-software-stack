/* SPDX-License-Identifier: MIT */
/* 常驻guest计算服务。I/O线程只管理有界帧/停止标记，主线程独占model。
 * 任何取消都等待当前GenerateStep/fence结束；不跨线程Destroy或释放BO。
 * token账本记录真正计算成功的输入，绝不把刚采样的next误算进KV。 */
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "include/chat_protocol.h"
#include "include/chat_engine.h"
#include "../gpgpu-llm/include/gpgpu_sha256.h"
#define CHAT_PARTIAL_TIMEOUT_NS UINT64_C(30000000000)

typedef struct {uint8_t data[CHAT_OUT_BYTES];unsigned bytes,offset;} Output;
typedef struct {
    int fd,wake[2];pthread_t io; /* fd为业务端口，wake管道唤醒poll处理新输出。 */
    pthread_mutex_t lock;pthread_cond_t changed;
    Output out[CHAT_OUT_SLOTS];unsigned out_begin,out_count;
    /* 以下邮箱/标记和已打包state受lock保护：I/O准入时先占busy，
     * 即使主线程尚未取走job，也不能被第二个GENERATE覆盖input。 */
    /* disconnected是连接不可用；closing是服务即将退出；stop只请求结束
     * 当前生成。三者均不允许I/O线程自行销毁模型或提前释放在途BO。 */
    int disconnected,closing,stop;
    /* job表示邮箱待取，busy覆盖“已准入但尚未取走”及实际执行阶段。
     * ready记录模型曾成功打开；LOST后保留它以允许RESET重开设备，
     * 对外READY标志仍严格要求ready && !lost。hello防止重复装载握手。 */
    int job,busy,ready,lost,hello;
    /* last_id属于连接，epoch属于KV；重建KV不能把请求ID计数也重置。
     * active_id是GEN/RESET所有者，hello_id/close_id分别关联控制终态。 */
    uint64_t last_id,active_id,hello_id,close_id;
    unsigned command,token_count,max_new;
    uint32_t input[CHAT_CONTEXT];
    uint8_t state[CHAT_STATE_BYTES],boot[CHAT_BOOT_BYTES],identity[32];
    /* 以下仅计算线程改写，I/O只读已打包的state快照。 */
    ChatEngine engine;uint32_t ledger[CHAT_CONTEXT];unsigned valid,creates;
    uint64_t epoch;const char *model;
} Worker;

/* 超时和延迟使用单调时钟，避免墙钟校时影响预算；UTC只用于实验身份。 */
static uint64_t clock_ns(void)
{struct timespec t;clock_gettime(CLOCK_MONOTONIC,&t);return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;}
static void ledger_digest(Worker *w,uint8_t out[32])
{
    uint8_t raw[CHAT_CONTEXT*4];
    for(unsigned i=0;i<w->valid;i++)chat_put32(raw+i*4,w->ledger[i]);
    gpgpu_sha256 sha;gpgpuSha256Init(&sha);gpgpuSha256Update(&sha,raw,w->valid*4);gpgpuSha256Final(&sha,out);
}
static void wake_io(Worker *w)
{uint8_t b=1;ssize_t n=write(w->wake[1],&b,1);(void)n;}

/* 调用者持lock。固定环128帧，每帧最多256B；慢客户端/控制帧洪水
 * 只导致本连接停止，不分配无限内存，也不让I/O线程等待自己的输出。 */
static int enqueue(Worker *w,unsigned type,uint64_t id,const void *payload,unsigned bytes)
{
    if(w->disconnected)return 0;
    if(bytes+CHAT_HEADER>CHAT_OUT_BYTES||w->out_count==CHAT_OUT_SLOTS){
        w->disconnected=w->stop=w->closing=1;pthread_cond_broadcast(&w->changed);return 0;
    }
    Output *o=&w->out[(w->out_begin+w->out_count)%CHAT_OUT_SLOTS];
    chat_head(o->data,(uint16_t)type,bytes,id);if(bytes)memcpy(o->data+CHAT_HEADER,payload,bytes);
    o->bytes=bytes+CHAT_HEADER;o->offset=0;w->out_count++;wake_io(w);return 1;
}
static void emit(Worker *w,unsigned type,uint64_t id,const void *payload,unsigned bytes)
{pthread_mutex_lock(&w->lock);enqueue(w,type,id,payload,bytes);pthread_mutex_unlock(&w->lock);}
static void error_locked(Worker *w,uint64_t id,unsigned code,unsigned reset)
{
    uint8_t data[8+CHAT_STATE_BYTES];chat_put32(data,code);chat_put32(data+4,reset);
    memcpy(data+8,w->state,CHAT_STATE_BYTES);enqueue(w,CHAT_ERROR,id,data,sizeof(data));
}
/* 模型统计由唯一计算线程在锁外读取，I/O仍能接收取消。
 * idle用于请求终态：清busy/active_id与新epoch/账本快照必须在同一把锁
 * 下发布。否则I/O可能在busy已清、state仍旧的短窗口准入过期前缀。 */
static void snapshot(Worker *w,int idle)
{
    gpgpu_llm_stats stats={0};
    if(w->engine.model)chat_engine_stats(&w->engine,&stats);
    pthread_mutex_lock(&w->lock);
    if(idle){w->busy=0;w->active_id=0;}
    uint8_t *p=w->state;chat_put64(p,w->epoch);chat_put64(p+8,w->valid);
    chat_put32(p+16,chat_u32(w->boot+12));chat_put32(p+20,CHAT_VOCAB);
    chat_put32(p+24,w->creates);chat_put32(p+28,((w->ready&&!w->lost)?CHAT_F_READY:0)|(w->busy?CHAT_F_BUSY:0)|(w->lost?CHAT_F_LOST:0));
    ledger_digest(w,p+32);memcpy(p+64,w->identity,32);
    chat_put64(p+96,stats.dispatches);chat_put64(p+104,stats.weight_storage_bytes);
    pthread_mutex_unlock(&w->lock);
}
static void state_event(Worker *w,unsigned type,uint64_t id)
{pthread_mutex_lock(&w->lock);enqueue(w,type,id,w->state,sizeof(w->state));pthread_mutex_unlock(&w->lock);}

/* 所有字段在调度前验证。base_count和SHA必须与同epoch的KV快照一致，
 * 不能只比较长度；两个不同问题可能恰有相同token数。 */
static void request(Worker *w,unsigned type,uint64_t id,const uint8_t *p,unsigned bytes)
{
    pthread_mutex_lock(&w->lock);
#define REJECT(CODE) do {error_locked(w,id,CODE,0);goto done;} while(0)
    if(id<=w->last_id)REJECT(CHAT_BAD_ID);
    w->last_id=id;
    if(type==CHAT_HELLO){
        if(bytes!=32||memcmp(p,w->identity,32))REJECT(CHAT_BAD_MODEL);
        if(w->hello)REJECT(CHAT_BAD_REQUEST);
        w->hello=1;w->hello_id=id;w->command=CHAT_HELLO;w->job=1;
    }else if(type==CHAT_CANCEL){
        if(bytes!=8)REJECT(CHAT_BAD_REQUEST);
        if(!w->busy||chat_u64(p)!=w->active_id)REJECT(CHAT_BAD_ID);
        w->stop=1;enqueue(w,CHAT_STOPPING,id,p,8);
    }else if(type==CHAT_CLOSE){
        if(bytes)REJECT(CHAT_BAD_REQUEST);
        w->close_id=id;w->stop=w->closing=1;
    }else if(type==CHAT_INFO){
        if(bytes)REJECT(CHAT_BAD_REQUEST);
        enqueue(w,CHAT_INFORMATION,id,w->state,sizeof(w->state));
    }else if(type==CHAT_GENERATE||type==CHAT_RESET){
        if(w->busy||w->job)REJECT(CHAT_BUSY);
        if(!w->ready)REJECT(w->lost?CHAT_DEVICE_LOST:CHAT_NOT_READY);
        if(type==CHAT_GENERATE&&w->lost)REJECT(CHAT_DEVICE_LOST);
        if(type==CHAT_RESET){if(bytes)REJECT(CHAT_BAD_REQUEST);}
        else{
            if(bytes<CHAT_GENERATE_BYTES)REJECT(CHAT_BAD_LENGTH);
            unsigned n=chat_u32(p+16),maximum=chat_u32(p+20),cap=chat_u32(w->boot+12);
            uint64_t base=chat_u64(p+8);
            if(chat_u64(p)!=chat_u64(w->state))REJECT(CHAT_BAD_EPOCH);
            if(base!=chat_u64(w->state+8)||memcmp(p+24,w->state+32,32))REJECT(CHAT_BAD_PREFIX);
            if(!n||n>cap||!maximum||maximum>CHAT_MAX_NEW||bytes!=CHAT_GENERATE_BYTES+n*4||
                base>cap||n>cap-base||maximum-1>cap-base-n)REJECT(CHAT_BAD_LENGTH);
            for(unsigned i=0;i<n;i++){
                uint32_t token=chat_u32(p+CHAT_GENERATE_BYTES+i*4);
                if(token>=CHAT_VOCAB)REJECT(CHAT_BAD_TOKEN);
                w->input[i]=token;
            }
            w->token_count=n;w->max_new=maximum;
        }
        w->active_id=id;w->busy=1;w->stop=0;w->command=type;w->job=1;
    }else REJECT(CHAT_BAD_REQUEST);
    pthread_cond_broadcast(&w->changed);
done:
#undef REJECT
    pthread_mutex_unlock(&w->lock);
}

static void disconnect(Worker *w)
{
    pthread_mutex_lock(&w->lock);w->disconnected=w->closing=w->stop=1;
    pthread_cond_broadcast(&w->changed);pthread_mutex_unlock(&w->lock);
}
static void *io_loop(void *arg)
{
    /* 同时poll读/写/wake：输出阻塞时仍处理CANCEL。完整头验证之后才
     * 接受payload；未收齐的字节保留到下轮。partial write只推进offset，
     * 不重复发送头或token，也不在mutex内执行阻塞磁盘/模型操作。 */
    Worker *w=arg;uint8_t input[CHAT_HEADER+CHAT_MAX_PAYLOAD];size_t used=0;
    uint64_t partial_started=0;
    for(;;){
        /* 只限制半帧，不限制完整请求后的正常长计算。慢端不能用未收齐
         * 的头/payload永远占住本连接，逐字滴入也不重置这30秒总期限。 */
        if(used&&!partial_started)partial_started=clock_ns();
        if(used&&clock_ns()-partial_started>CHAT_PARTIAL_TIMEOUT_NS)break;
        if(!used)partial_started=0;
        pthread_mutex_lock(&w->lock);
        int end=w->disconnected,have=w->out_count;pthread_mutex_unlock(&w->lock);
        if(end)break;
        struct pollfd fds[2]={{w->fd,POLLIN|(have?POLLOUT:0),0},{w->wake[0],POLLIN,0}};
        int rc=poll(fds,2,1000);if(rc<0){if(errno==EINTR)continue;break;}
        if(fds[1].revents&POLLIN){uint8_t data[128];while(read(w->wake[0],data,sizeof(data))>0){}}
        if(fds[0].revents&POLLIN){
            ssize_t n=read(w->fd,input+used,sizeof(input)-used);
            if(n==0)break;
            if(n<0){if(errno!=EAGAIN&&errno!=EINTR)break;}
            else used+=(size_t)n;
            while(used>=CHAT_HEADER){
                unsigned size=chat_u32(input+8),type=(unsigned)input[6]|(unsigned)input[7]<<8;
                if(memcmp(input,CHAT_MAGIC,4)||input[4]!=CHAT_VERSION||input[5]||chat_u32(input+12)||!chat_u64(input+16)||size>CHAT_MAX_PAYLOAD)goto broken;
                if(used<CHAT_HEADER+size)break;
                request(w,type,chat_u64(input+16),input+CHAT_HEADER,size);
                used-=CHAT_HEADER+size;memmove(input,input+CHAT_HEADER+size,used);
                partial_started=used?clock_ns():0;
            }
        }
        if(fds[0].revents&POLLOUT){
            pthread_mutex_lock(&w->lock);
            if(w->out_count){
                Output *o=&w->out[w->out_begin];ssize_t n=write(w->fd,o->data+o->offset,o->bytes-o->offset);
                if(n>0){o->offset+=(unsigned)n;if(o->offset==o->bytes){w->out_begin=(w->out_begin+1)%CHAT_OUT_SLOTS;w->out_count--;}}
                else if(n<0&&errno!=EAGAIN&&errno!=EINTR){w->disconnected=1;}
            }
            pthread_cond_broadcast(&w->changed);pthread_mutex_unlock(&w->lock);
        }
        if(fds[0].revents&(POLLERR|POLLHUP|POLLNVAL))break;
    }
broken:
    disconnect(w);return NULL;
}

static int stopped(Worker *w)
{pthread_mutex_lock(&w->lock);int value=w->stop||w->disconnected;pthread_mutex_unlock(&w->lock);return value;}
/* 只由计算线程在安全边界调用。即使长度本来为零也推进代次，防止旧
 * 连接事件/请求把同长度的新会话误认为旧KV；物理KV失效由engine处理。 */
static void reset_ledger(Worker *w){w->valid=0;w->epoch++;}
static void request_statistics(Worker *w,uint64_t id)
{
    /* 只在请求完成边界由计算线程采样。weight_upload_total反映provider
     * 一次装载；runtime H2D还含embedding/输入，二者不能混为重复加载权重。 */
    gpgpu_llm_profile profile={0};gpgpu_memory_stats memory={0};
    gpgpuLlmGetProfile(w->engine.model,&profile);
    gpgpu_status status=gpgpuGetMemoryStats(w->engine.device,&memory,0);
    fprintf(stderr,"6_REQUEST_PROFILE id=%llu weight_upload_total=%llu memory_status=%d allocations=%llu h2d_total=%llu d2h_total=%llu vram=%llu system=%llu\n",
        (unsigned long long)id,(unsigned long long)profile.weight_upload_bytes,(int)status,
        (unsigned long long)memory.allocations,(unsigned long long)memory.h2d_bytes,
        (unsigned long long)memory.d2h_bytes,(unsigned long long)memory.vram,(unsigned long long)memory.system);
}
static void generate_request(Worker *w,uint64_t id,unsigned count,unsigned maximum)
{
    uint64_t start=clock_ns(),ttft=0;unsigned generated=0,reason=CHAT_LENGTH;
    uint32_t next=0;gpgpu_status status=GPGPU_STATUS_OK;
    snapshot(w,0);state_event(w,CHAT_START,id);
    for(unsigned step=0;step<maximum;step++){
        if(stopped(w)){reason=CHAT_STOPPED;break;}
        const uint32_t *tokens=step?&next:w->input;unsigned n=step?1:count;
        /* step返回前输入指针由本线程保活。成功才把本次input加入账本；
         * next要到下一次step才成为input，不能提前加进有效长度。 */
        uint32_t consumed=next;
        status=chat_engine_step(&w->engine,tokens,n,&next);
        if(status)break;
        if(step)w->ledger[w->valid++]=consumed;
        else{memcpy(w->ledger+w->valid,w->input,n*4);w->valid+=n;}
        /* 两份计数互证：不能只凭worker自己的账本就声称真实模型KV正确。 */
        gpgpu_llm_stats actual;
        status=chat_engine_stats(&w->engine,&actual);
        if(status||actual.valid_tokens!=w->valid){status=GPGPU_STATUS_IO;break;}
        snapshot(w,0);
        if(stopped(w)){reason=CHAT_STOPPED;break;}
        uint64_t elapsed=clock_ns()-start;if(!generated)ttft=elapsed;
        uint8_t p[16];chat_put32(p,generated++);chat_put32(p+4,next);chat_put64(p+8,elapsed);
        emit(w,CHAT_TOKEN,id,p,sizeof(p));
        if(next==chat_u32(w->boot+24)||next==chat_u32(w->boot+28)){reason=CHAT_EOS;break;}
    }
    if(status||reason==CHAT_STOPPED){
        /* 错误或取消已可能写入部分KV。停止发布历史，安全返回后才Reset。
         * DEVICE_LOST沿原语义收敛，绝不在计算还在途时Destroy。 */
        gpgpu_status reset=chat_engine_reset(&w->engine);
        if(reset){pthread_mutex_lock(&w->lock);w->lost=1;pthread_mutex_unlock(&w->lock);}
        reset_ledger(w);
    }
    snapshot(w,1);
    request_statistics(w,id);
    if(status){pthread_mutex_lock(&w->lock);error_locked(w,id,w->lost?CHAT_DEVICE_LOST:CHAT_COMPUTE_FAILED,1);pthread_mutex_unlock(&w->lock);}
    else{
        uint8_t p[32+CHAT_STATE_BYTES];chat_put32(p,reason);chat_put32(p+4,generated);
        chat_put32(p+8,reason==CHAT_STOPPED);chat_put32(p+12,0);chat_put64(p+16,ttft);chat_put64(p+24,clock_ns()-start);
        memcpy(p+32,w->state,CHAT_STATE_BYTES);emit(w,CHAT_DONE,id,p,sizeof(p));
    }
}

/* sysfs里的name是稳定约定，vport编号由内核枚举决定，不能写死vport0p1。 */
static int open_port(const char *name)
{
    glob_t paths={0};if(glob("/sys/class/virtio-ports/*/name",0,NULL,&paths))return -1;
    int fd=-1;
    for(size_t i=0;i<paths.gl_pathc;i++){
        FILE *f=fopen(paths.gl_pathv[i],"r");char value[128];
        if(!f)continue;
        int ok=fgets(value,sizeof(value),f)!=NULL;fclose(f);
        if(!ok)continue;
        value[strcspn(value,"\r\n")]=0;
        if(strcmp(value,name))continue;
        char path[512];snprintf(path,sizeof(path),"%s",paths.gl_pathv[i]);char *slash=strrchr(path,'/');*slash=0;slash=strrchr(path,'/');
        char device[256];snprintf(device,sizeof(device),"/dev/%s",slash+1);fd=open(device,O_RDWR|O_NONBLOCK);break;
    }
    globfree(&paths);return fd;
}

int main(int argc,char **argv)
{
    if(argc!=7){fprintf(stderr,"用法：gpgpu-chat-worker --model 文件 --manifest 启动文件 --port 名字（host测试可用--fd 数字）\n");return 2;}
    /* 队列/账本大小均有编译期上界；固定约数十KiB用户栈，不按帧长度分配。
     * CLI/boot验证失败时也没有遗留heap对象。 */
    Worker storage={0};Worker *w=&storage;
    w->fd=-1;const char *boot_path=NULL,*port=NULL;
    for(int i=1;i<argc;i+=2){
        if(!strcmp(argv[i],"--model"))w->model=argv[i+1];
        else if(!strcmp(argv[i],"--manifest"))boot_path=argv[i+1];
        else if(!strcmp(argv[i],"--port"))port=argv[i+1];
        else if(!strcmp(argv[i],"--fd")){char *end;long value=strtol(argv[i+1],&end,10);if(!*argv[i+1]||*end||value<0||value>1048576)return 2;w->fd=(int)value;}
        else return 2;
    }
    if(!w->model||!boot_path||(!port&&w->fd<0))return 2;
    FILE *f=fopen(boot_path,"rb");if(!f)return 1;
    size_t got=fread(w->boot,1,sizeof(w->boot),f);int extra=fgetc(f);fclose(f);
    if(got!=sizeof(w->boot)||extra!=EOF||memcmp(w->boot,"GCHATM1\0",8)||chat_u32(w->boot+8)!=1||
        !chat_u32(w->boot+12)||chat_u32(w->boot+12)>CHAT_CONTEXT||chat_u32(w->boot+16)!=CHAT_VOCAB||
        chat_u32(w->boot+20)!=2||chat_u32(w->boot+24)>=CHAT_VOCAB||chat_u32(w->boot+28)>=CHAT_VOCAB)return 2;
    gpgpu_sha256 identity;gpgpuSha256Init(&identity);gpgpuSha256Update(&identity,w->boot,sizeof(w->boot));gpgpuSha256Final(&identity,w->identity);
    if(port)w->fd=open_port(port);
    if(w->fd<0){perror("打开聊天端口失败");return 1;}
    signal(SIGPIPE,SIG_IGN);fcntl(w->fd,F_SETFL,fcntl(w->fd,F_GETFL)|O_NONBLOCK);
    if(pipe(w->wake))return 1;
    for(unsigned i=0;i<2;i++)fcntl(w->wake[i],F_SETFL,fcntl(w->wake[i],F_GETFL)|O_NONBLOCK);
    pthread_mutex_init(&w->lock,NULL);pthread_cond_init(&w->changed,NULL);
    w->epoch=clock_ns()|1; snapshot(w,0);
    if(pthread_create(&w->io,NULL,io_loop,w))return 1;
    for(;;){
        pthread_mutex_lock(&w->lock);
        while(!w->job&&!w->closing)pthread_cond_wait(&w->changed,&w->lock);
        if(w->closing){pthread_mutex_unlock(&w->lock);break;}
        unsigned cmd=w->command,n=w->token_count,maximum=w->max_new;uint64_t id=cmd==CHAT_HELLO?w->hello_id:w->active_id;
        w->job=0;pthread_mutex_unlock(&w->lock);
        if(cmd==CHAT_HELLO){
            /* HELLO只允许一次。装载期间I/O仍在线，但GENERATE未准入；
             * 模型和tokenizer/源锁身份由完整boot摘要在两端核对。 */
            uint8_t stage[4];chat_put32(stage,1);emit(w,CHAT_LOADING,id,stage,4);
            uint64_t loading_started=clock_ns();
            gpgpu_status status=chat_engine_open(&w->engine,w->model,w->boot);
            if(status){pthread_mutex_lock(&w->lock);error_locked(w,id,CHAT_BAD_MODEL,1);w->closing=1;pthread_mutex_unlock(&w->lock);}
            else{
                /* 生命周期计数只观察，不启用逐层tap或改写数学。总装载含
                 * 文件SHA及其余初始化；tensor校验/权重H2D分别来自原profile。 */
                gpgpu_llm_profile profile={0};gpgpuLlmGetProfile(w->engine.model,&profile);
                fprintf(stderr,"6_MODEL_CREATE total_ns=%llu tensor_verify_ns=%llu pack_ns=%llu upload_ns=%llu map_ns=%llu upload_bytes=%llu\n",
                    (unsigned long long)(clock_ns()-loading_started),(unsigned long long)profile.verify_ns,
                    (unsigned long long)profile.weight_pack_ns,(unsigned long long)profile.weight_upload_ns,
                    (unsigned long long)profile.weight_map_ns,(unsigned long long)profile.weight_upload_bytes);
                w->creates++;pthread_mutex_lock(&w->lock);w->ready=1;pthread_mutex_unlock(&w->lock);snapshot(w,0);state_event(w,CHAT_READY,id);
            }
        }else if(cmd==CHAT_RESET){
            /* 逻辑Reset失败意味着底层不能继续使用：只有这里在已完成
             * 边界重开设备、重新装载；不能把LOST标志直接清零假恢复。 */
            gpgpu_status status=chat_engine_reset(&w->engine);
            if(status){chat_engine_close(&w->engine);status=chat_engine_open(&w->engine,w->model,w->boot);if(!status)w->creates++;}
            reset_ledger(w);
            pthread_mutex_lock(&w->lock);w->lost=!!status;pthread_mutex_unlock(&w->lock);snapshot(w,1);
            if(status){pthread_mutex_lock(&w->lock);error_locked(w,id,CHAT_DEVICE_LOST,1);pthread_mutex_unlock(&w->lock);}
            else state_event(w,CHAT_READY,id);
        }else generate_request(w,id,n,maximum);
    }
    chat_engine_close(&w->engine);w->valid=0;
    pthread_mutex_lock(&w->lock);w->ready=w->busy=0;pthread_mutex_unlock(&w->lock);snapshot(w,0);
    pthread_mutex_lock(&w->lock);
    if(!w->disconnected&&w->close_id)enqueue(w,CHAT_CLOSED,w->close_id,w->state,sizeof(w->state));
    /* 最多等待5秒排出关闭事件，之后只关闭自己的端点；主计算已安全结束。 */
    pthread_mutex_unlock(&w->lock);
    uint64_t deadline=clock_ns()+UINT64_C(5000000000);
    while(clock_ns()<deadline){pthread_mutex_lock(&w->lock);int pending=w->out_count&&!w->disconnected;pthread_mutex_unlock(&w->lock);if(!pending)break;struct timespec delay={0,1000000};nanosleep(&delay,NULL);}
    disconnect(w);wake_io(w);pthread_join(w->io,NULL);
    close(w->fd);close(w->wake[0]);close(w->wake[1]);
    pthread_mutex_destroy(&w->lock);pthread_cond_destroy(&w->changed);
    fprintf(stderr,"6_WORKER_CLOSED creates=%u engine_closed=1\n",w->creates);return 0;
}
