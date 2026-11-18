/* SPDX-License-Identifier: MIT */
/* 机制/策略分界：stream每块H2D；resident预上传一次，再换绑有限view。
 * 两者使用完全相同的packed tile与同一个GPU算子，不在CPU算矩阵结果。 */
#include <stdlib.h>
#include <time.h>
#include <string.h>
#include "qwen_storage.h"
/* location描述一个可独立提交的矩形权重块。bytes是真实数据+scale，
 * span是storage中按页占用，二者不同：Map必须页对齐，COPY不能读padding。
 * offset在物理storage内，绝非GPUVA；n0/k0是原张量的元素坐标。 */
struct location {uint64_t offset;uint32_t n0,k0,n,k,data_bytes,scale_offset,bytes,span;};
struct directory {unsigned count;struct location *tile;};
struct gpgpu_qwen_store {
    /* device/archive/pack均借用；dir/stream/storage/window由store管理。
     * resident不会同时持有上千GPUVA映射，只维护当前window。 */
    gpgpu_device *device;gpgpu_qwen_archive *archive;void *pack;
    unsigned mode;uint64_t bytes,window_offset,window_bytes,window_limit;
    gpgpu_storage *storage;gpgpu_buffer *window,*stream;
    gpgpu_qwen_store_profile profile;
    struct directory dir[GPGPU_QWEN_TENSOR_COUNT];
};
static uint64_t store_clock_ns(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec*1000000000+t.tv_nsec;
}
void gpgpuQwenStoreGetProfile(const gpgpu_qwen_store *s,gpgpu_qwen_store_profile *out)
{ if (out) *out=s?s->profile:(gpgpu_qwen_store_profile){0}; }
static int matrix(unsigned i)
{
    if(i==0)return 1;
    if(i<4)return 0;
    unsigned slot=(i-4)%12;
    return slot==LLM_WQ||slot==LLM_WK||slot==LLM_WV||slot==LLM_WO||slot==LLM_GATE||slot==LLM_UP||slot==LLM_DOWN;
}
static uint64_t align_page(uint64_t n){return (n+4095)&~UINT64_C(4095);}
static gpgpu_status copy(gpgpu_qwen_store *s,gpgpu_buffer *b,size_t off,size_t bytes)
{
    /* runtime临时DMA staging与fence完成后才允许复用pack，不用memcpy
     * 直接写设备backing，也不会在前一COPY未消费时覆盖下一tile。 */
    uint64_t start=store_clock_ns();
    gpgpu_job job;gpgpu_status r=gpgpuMemcpyH2D(b,off,s->pack,bytes,&job);
    if (r==GPGPU_STATUS_OK) r=gpgpuWait(s->device,job,UINT64_MAX);
    s->profile.upload_ns+=store_clock_ns()-start;
    if (r==GPGPU_STATUS_OK) s->profile.upload_bytes+=bytes;
    return r;
}
/* 不按整个tensor展开。INT4只是复制nibble与对应scale；k0/tk均32对齐。
 * BF16同样保留原位模式，所有反量化/乘加都由正式GPU kernel执行。 */
static void pack(gpgpu_qwen_store *s,unsigned index,const struct location *l)
{
    uint64_t started=store_clock_ns();
    gpgpu_qwen_tensor t=gpgpuQwenTensor(s->archive,index);unsigned row_bytes=gpgpu_weight_row_bytes(t.format,t.columns);
    unsigned part_bytes=gpgpu_weight_row_bytes(t.format,l->k),start_bytes=gpgpu_weight_row_bytes(t.format,l->k0);
    uint8_t *out=s->pack;
    /* 数据行和scale行随后全部覆盖，只需清零中间64B对齐的空洞。
     * 省去每块最多2MiB的重复写，不改变布局/原始编码；空洞仍清零，
     * 不能把上一个tile或未初始化host内存经COPY泄露到guest显存。 */
    if(l->scale_offset>l->data_bytes)
        memset(out+l->data_bytes,0,l->scale_offset-l->data_bytes);
    for(unsigned row=0;row<l->n;row++){
        memcpy(out+(size_t)row*part_bytes,(const uint8_t *)t.data+(size_t)(l->n0+row)*row_bytes+start_bytes,part_bytes);
        if(t.format==GPGPU_WEIGHT_INT4)memcpy(out+l->scale_offset+(size_t)row*(l->k/32)*4,
            t.scales+(size_t)(l->n0+row)*(t.columns/32)+l->k0/32,(l->k/32)*4);
    }
    s->profile.pack_ns+=store_clock_ns()-started;
}
/* 所有offset/span由固定已验证shape的目录推导。view按profile有界，
 * 跨窗口才UNMAP/ACK/MAP；Finish先于换窗，绝不覆盖在途绑定。
 * 先确认完整tile能容纳，不能仅截短Map后将超出view的binding交给算子。
 */
static gpgpu_status window(gpgpu_qwen_store *s,const struct location *l,gpgpu_arg_binding *binding)
{
    if(l->span>s->window_limit)return GPGPU_STATUS_INVALID;
    if(!s->window||l->offset<s->window_offset||l->offset-s->window_offset>s->window_bytes||l->span>s->window_bytes-(l->offset-s->window_offset)){
        uint64_t started=store_clock_ns();
        if(s->window){
            /* Unmap即使返回DEVICE_LOST也可能已释放view，不能留悬挂指针
             * 给Destroy再次访问。同步失败而尚存的view则由runtime的device
             * 列表保管，最终Close隔离回收；本model错误后不再换窗重试。 */
            gpgpu_buffer *old=s->window;s->window=NULL;
            gpgpu_status r=gpgpuStorageUnmap(old);if(r!=GPGPU_STATUS_OK)return r;
        }
        uint64_t bytes=s->bytes-l->offset;if(bytes>s->window_limit)bytes=s->window_limit;
        gpgpu_status r=gpgpuStorageMap(s->storage,l->offset,bytes,&s->window);if(r!=GPGPU_STATUS_OK)return r;
        s->window_offset=l->offset;s->window_bytes=bytes;
        s->profile.map_ns+=store_clock_ns()-started; s->profile.switches++;
    }
    *binding=(gpgpu_arg_binding){s->window,l->offset-s->window_offset};return GPGPU_STATUS_OK;
}
void gpgpuQwenStoreDestroy(gpgpu_qwen_store *s)
{
    if(!s)return;
    /* view先于storage释放。错误路径的遗留对象由runtime Close兜底，
     * 不能因为Unmap失败而再次解引用同一个可能已释放的view。 */
    if(s->window)gpgpuStorageUnmap(s->window);
    if(s->storage)gpgpuStorageFree(s->storage);
    gpgpuFree(s->stream);
    for(unsigned i=0;i<GPGPU_QWEN_TENSOR_COUNT;i++)free(s->dir[i].tile);
    free(s);
}
unsigned gpgpuQwenStoreMode(const gpgpu_qwen_store *s){return s?s->mode:0;}
uint64_t gpgpuQwenStoreBytes(const gpgpu_qwen_store *s){return s?s->bytes:0;}
unsigned gpgpuQwenStoreTiles(const gpgpu_qwen_store *s,unsigned i){return s&&i<GPGPU_QWEN_TENSOR_COUNT?s->dir[i].count:0;}
gpgpu_status gpgpuQwenStoreCreate(gpgpu_device *d,gpgpu_qwen_archive *a,unsigned mode,void *work,gpgpu_qwen_store **out)
{
    if(!d||!a||!work||!out||mode>GPGPU_QWEN_RESIDENT)return GPGPU_STATUS_INVALID;
    *out=NULL;gpgpu_qwen_store *s=calloc(1,sizeof(*s));if(!s)return GPGPU_STATUS_NO_MEMORY;
    s->device=d;s->archive=a;s->pack=work;gpgpu_status r=GPGPU_STATUS_OK;
    uint64_t largest_span=0;
    /* 目录只保存小型元数据，所有大矩阵使用output-major [N,K]。
     * N外层、K内层保证同一输出块按K递增累加，C+=顺序可复现。 */
    for(unsigned i=0;i<GPGPU_QWEN_TENSOR_COUNT;i++)if(matrix(i)){
        gpgpu_qwen_tensor t=gpgpuQwenTensor(a,i);unsigned kn=(t.columns+GPGPU_QWEN_TILE_K-1)/GPGPU_QWEN_TILE_K;
        unsigned tn=gpgpuQwenTileN(t.format),nn=(t.rows+tn-1)/tn;
        s->dir[i].count=kn*nn;s->dir[i].tile=calloc(kn*nn,sizeof(struct location));
        if(!s->dir[i].tile){r=GPGPU_STATUS_NO_MEMORY;goto fail;}
        for(unsigned j=0;j<kn*nn;j++){
            struct location *l=&s->dir[i].tile[j];l->n0=j/kn*tn;l->k0=j%kn*GPGPU_QWEN_TILE_K;
            l->n=t.rows-l->n0;if(l->n>tn)l->n=tn;
            l->k=t.columns-l->k0;if(l->k>GPGPU_QWEN_TILE_K)l->k=GPGPU_QWEN_TILE_K;
            l->data_bytes=l->n*gpgpu_weight_row_bytes(t.format,l->k);l->bytes=l->data_bytes;
            if(t.format==GPGPU_WEIGHT_INT4){l->scale_offset=(l->bytes+63)&~63U;l->bytes=l->scale_offset+l->n*(l->k/32)*4;}
            /* 最大FP32块512*1024*4=2MiB；INT4+scale更小。固定shape
             * 已由archive校验，仍在provider边界拒绝空块/超工作区。 */
            if(!l->bytes||l->bytes>GPGPU_QWEN_WORK_BYTES){r=GPGPU_STATUS_INVALID;goto fail;}
            l->span=align_page(l->bytes);l->offset=s->bytes;s->bytes+=l->span;
            if(l->span>largest_span)largest_span=l->span;
        }
    }
    gpgpu_memory_limits limits;gpgpu_memory_stats used;
    r=gpgpuGetMemoryLimits(d,&limits);if(r!=GPGPU_STATUS_OK)goto fail;
    r=gpgpuGetMemoryStats(d,&used,0);if(r!=GPGPU_STATUS_OK)goto fail;
    /* 留64MiB给KV/activation/session；实际分配仍由KMD配额二次把关。
     * AUTO只能在创建时决定一次，运行中OOM不得静默改算法/资源策略。 */
    /* file配额同时覆盖VRAM和SYSTEM，DMA staging也会占用它。先作
     * 减法查界，不能只看VRAM剩余，亦不能让u64加法溢出误选常驻。 */
    uint64_t file_free=0,vram_free=0,reserve=UINT64_C(64)<<20;
    if(used.vram<=limits.vram)vram_free=limits.vram-used.vram;
    if(used.vram<=limits.file&&used.system<=limits.file-used.vram)
        file_free=limits.file-used.vram-used.system;
    int fits=vram_free>=reserve&&file_free>=reserve&&
        s->bytes<=vram_free-reserve&&s->bytes<=file_free-reserve;
    s->mode=mode==GPGPU_QWEN_AUTO?(fits?GPGPU_QWEN_RESIDENT:GPGPU_QWEN_STREAM):mode;
    if(s->mode==GPGPU_QWEN_STREAM){r=gpgpuMalloc(d,GPGPU_QWEN_WORK_BYTES,&s->stream);if(r!=GPGPU_STATUS_OK)goto fail;}
    else{
        if(!fits){r=GPGPU_STATUS_NO_MEMORY;goto fail;}
        /* 只调整resident策略：stream仍使用原2MiB tile BO和原COPY路径。
         * profile不代替真实dtype：mixed允许FP32敏感矩阵，不能固定512KiB
         * 就拒绝合法2MiB tile。所有span先由既有工作区上界约束且页对齐。
         */
        s->window_limit=GPGPU_QWEN_WINDOW_BYTES;
        if(gpgpuQwenProfile(a)){
            s->window_limit=GPGPU_QWEN_WINDOW_MIXED_BYTES;
            if(largest_span>s->window_limit)s->window_limit=largest_span;
            if(s->window_limit>GPGPU_QWEN_WORK_BYTES){r=GPGPU_STATUS_INVALID;goto fail;}
        }
        r=gpgpuStorageAlloc(d,s->bytes,&s->storage);if(r!=GPGPU_STATUS_OK)goto fail;
        for(unsigned i=0;i<GPGPU_QWEN_TENSOR_COUNT;i++)for(unsigned j=0;j<s->dir[i].count;j++){
            struct location *l=&s->dir[i].tile[j];gpgpu_arg_binding b;
            pack(s,i,l);r=window(s,l,&b);if(r!=GPGPU_STATUS_OK)goto fail;
            r=copy(s,b.buffer,b.offset,l->bytes);if(r!=GPGPU_STATUS_OK)goto fail;
        }
    }
    *out=s;return GPGPU_STATUS_OK;
fail:gpgpuQwenStoreDestroy(s);return r;
}
gpgpu_status gpgpuQwenStoreBind(gpgpu_qwen_store *s,unsigned i,unsigned j,gpgpu_qwen_tile *out)
{
    if(!s||!out||i>=GPGPU_QWEN_TENSOR_COUNT||j>=s->dir[i].count)return GPGPU_STATUS_INVALID;
    s->profile.binds++;
    const struct location *l=&s->dir[i].tile[j];gpgpu_qwen_tensor t=gpgpuQwenTensor(s->archive,i);gpgpu_arg_binding b;
    gpgpu_status r;
    /* 两个策略共用pack定义；层执行器不关心这次是COPY还是换窗。
     * packed scale相对当前binding偏移，不能忘记resident窗口内的起点。 */
    if(s->mode==GPGPU_QWEN_STREAM){pack(s,i,l);r=copy(s,s->stream,0,l->bytes);b=(gpgpu_arg_binding){s->stream,0};}
    else r=window(s,l,&b);
    if(r!=GPGPU_STATUS_OK)return r;
    *out=(gpgpu_qwen_tile){.weight=b,.n0=l->n0,.k0=l->k0,.n=l->n,.k=l->k,.format=t.format};
    if(l->scale_offset)out->scale=(gpgpu_arg_binding){b.buffer,b.offset+l->scale_offset};
    return GPGPU_STATUS_OK;
}
