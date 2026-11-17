/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_STREAM_H
#define GPGPU_STREAM_H
#include "gpgpu_operator.h"
/* 量化数据格式与设备矩阵schema一致，按行独立打包，组长固定32。
 * EncodeOne用于已归一化值；QuantizeRows对有限资产计算每组FP32 scale。
 * 接口检查容量与RNE环境，不隐式改变调用线程的浮点舍入模式。 */
gpgpu_status gpgpuWeightLayout(uint32_t format,uint32_t n,uint32_t k,size_t *bytes,size_t *scale_bytes);
gpgpu_status gpgpuEncodeOne(uint32_t format,float value,uint16_t *bits);
gpgpu_status gpgpuDecodeOne(uint32_t format,uint16_t bits,float *value);
gpgpu_status gpgpuQuantizeRows(uint32_t format,const float *src,uint32_t n,uint32_t k,
    void *dst,size_t capacity,float *scales,size_t scale_capacity);

/* 一个session只允许一个在途job；Enqueue返回后输入/输出BO仍需保活。
 * Finish消费原runtime fence，Close也会收尾；双缓冲用两个独立session。 */
typedef struct gpgpu_operator_session gpgpu_operator_session;
gpgpu_status gpgpuOperatorOpen(gpgpu_device *,uint32_t id,gpgpu_operator_session **);
gpgpu_status gpgpuOperatorEnqueue(gpgpu_operator_session *,const gpgpu_operator_params *);
/* 仅无在途job时切换；默认0保持从可变args BO快照的兼容基线。 */
gpgpu_status gpgpuOperatorDirectArgs(gpgpu_operator_session *, int enabled);
gpgpu_status gpgpuOperatorFinish(gpgpu_operator_session *);
gpgpu_status gpgpuOperatorClose(gpgpu_operator_session *);

typedef struct gpgpu_tile_plan {
    uint32_t m,n,k,buffers;
    uint64_t device_workspace,system_staging,host_workspace;
} gpgpu_tile_plan;
typedef struct gpgpu_stream_options {
    uint64_t vram_budget; /* 0使用设备/配额的保守最小值，包含1MiB机制余量。 */
    uint32_t buffers;     /* 1或2；设备只有一个engine，不承诺DMA/compute真并行。 */
    uint32_t cache;       /* 0基线，1启用GEMV A/scale数值缓存。 */
} gpgpu_stream_options;
typedef struct gpgpu_stream_stats {
    /* elapsed包含分配到释放全部端到端；pack/wait只由MatmulHost细分。
     * MLP/attention中二者0表示未采样，JSON导出必须改为null并解释。 */
    uint64_t dispatches,pack_ns,wait_ns,elapsed_ns;
    gpgpu_tile_plan tile;
} gpgpu_stream_stats;
gpgpu_status gpgpuPlanTiles(uint32_t format,uint32_t m,uint32_t n,uint32_t k,
    uint64_t vram,uint64_t file_budget,uint64_t max_bo,uint64_t system_budget,
    const gpgpu_stream_options *,gpgpu_tile_plan *);
/* Host指针只用于按tile上传/下载，不进入设备args；权重始终保持打包格式。 */
gpgpu_status gpgpuMatmulHost(gpgpu_device *,uint32_t format,const float *a,size_t a_bytes,
    const void *weight,size_t weight_bytes,const float *scales,size_t scale_bytes,
    float *c,size_t c_bytes,uint32_t m,uint32_t n,uint32_t k,
    const gpgpu_stream_options *,gpgpu_stream_stats *);

/* 生存区间闭区间[begin,end]；同一个算子内读写不能复用同一片内存。
 * 最多32个activation，64B对齐，checked first-fit；reuse=0是线性基线。 */
typedef struct gpgpu_activation { uint64_t bytes,offset;uint32_t begin,end; } gpgpu_activation;
gpgpu_status gpgpuPlanActivations(gpgpu_activation *,uint32_t count,int reuse,uint64_t budget,uint64_t *peak);
gpgpu_status gpgpuMlpHost(gpgpu_device *,const float *x,const float *wg,const float *wu,const float *wd,
    float *y,uint32_t t,uint32_t h,uint32_t f,int fusion,int reuse,gpgpu_stream_stats *);
/* online=0显式全score基线，online=1按query/head在线，不存S²。
 * 大形状的baseline会明确拒绝超限；online支持Hq/Hkv分组并复用KV上传。 */
gpgpu_status gpgpuAttentionHost(gpgpu_device *,const float *q,const float *k,const float *v,float *out,
    uint32_t tq,uint32_t tk,uint32_t hq,uint32_t hkv,uint32_t d,uint32_t position,
    float scale,int causal,int all_mask,int online,gpgpu_stream_stats *);
#endif
