/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_LLM_H
#define GPGPU_LLM_H
#include "../../gpgpu-ops/include/gpgpu_stream.h"

/* 这是Qwen风格的层语义，不是Qwen权重文件格式。
 * 首版只冻结受控FP32 tiny能力：batch=1、无训练、tied embedding/head、
 * QKV有bias、其他投影无bias、half-rotate RoPE、causal GQA、gated SiLU。
 * 层执行顺序独立于测试随机权重；真实资产/大矩阵profile见gpgpu_qwen.h，
 * 这里的Layout/Create/Append继续保持tiny的维度与生成契约。 */
#define GPGPU_LLM_MAX_LAYERS 4U
#define GPGPU_LLM_MAX_CONTEXT 16U
#define GPGPU_LLM_COMMON_WEIGHTS 4U
#define GPGPU_LLM_LAYER_WEIGHTS 12U
#define GPGPU_LLM_MAX_WEIGHTS (GPGPU_LLM_COMMON_WEIGHTS + GPGPU_LLM_MAX_LAYERS * GPGPU_LLM_LAYER_WEIGHTS)

typedef struct gpgpu_llm_config {
    uint32_t layers,hidden,intermediate,vocab,heads,kv_heads,head_dim,capacity;
    uint32_t epsilon_bits,theta_bits,flags,reserved;
} gpgpu_llm_config;
/* 有序权重：先embedding[V,H]、final_norm[H]、cos/sin[capacity,D/2]，
 * 再按层放下面12项；投影output-major。bias是原始一行，不是host算出的激活。 */
enum gpgpu_llm_layer_weight {
    LLM_NORM1, /* attention之前的RMSNorm权重[H] */
    LLM_WQ,    /* query投影[H,H] */
    LLM_BQ,    /* query bias[H] */
    LLM_WK,    /* key投影[Hkv*D,H] */
    LLM_BK,    /* key bias[Hkv*D] */
    LLM_WV,    /* value投影[Hkv*D,H] */
    LLM_BV,    /* value bias[Hkv*D] */
    LLM_WO,    /* attention输出投影[H,H] */
    LLM_NORM2, /* MLP之前的RMSNorm权重[H] */
    LLM_GATE,  /* gated SiLU的gate投影[F,H] */
    LLM_UP,    /* gated SiLU的up投影[F,H] */
    LLM_DOWN   /* MLP降维[H,F] */
};
typedef struct gpgpu_llm_weight { const float *data;size_t count; } gpgpu_llm_weight;

/* 诊断tap只下载已完成的设备结果；不把下载值再作为后续计算输入。
 * values只在回调期间有效，调用方不可重入同一model。返回错误会毒化本次
 * 推理会话，因为若干层的KV可能已经写入，不能假装整个token回滚成功。 */
enum gpgpu_llm_stage {
    LLM_EMBED,       /* token查表后的[T,H] */
    LLM_INPUT_NORM,  /* 第一RMSNorm */
    LLM_Q,LLM_K,LLM_V, /* 含bias的三个投影 */
    LLM_Q_ROPE,LLM_K_ROPE, /* 按绝对position旋转，K已落入cache新尾部 */
    LLM_SCORE,      /* [Hq,Tq,Tk]，causal未来位置为-Inf */
    LLM_PROB,       /* 每个query/head归一化后的概率 */
    LLM_ATTN,       /* PV聚合后的[T,H] */
    LLM_O,          /* 输出投影，尚未加残差 */
    LLM_RESIDUAL1,  /* 原hidden + attention输出 */
    LLM_POST_NORM,  /* 第二RMSNorm */
    LLM_GATE_PROJ,LLM_UP_PROJ, /* 两个[T,F]投影 */
    LLM_ACT,        /* SiLU(gate)*up */
    LLM_DOWN_PROJ,  /* [T,F]回到[T,H] */
    LLM_RESIDUAL2,  /* 第一残差 + MLP输出，作为下一层输入 */
    LLM_FINAL_NORM, /* 全部层之后的最终RMSNorm */
    LLM_LOGITS,     /* tied LM head：tiny为[T,V]；真实Evaluate只返回末行[1,V] */
    LLM_STAGE_COUNT
};
#define GPGPU_LLM_GLOBAL_LAYER UINT32_MAX
typedef gpgpu_status (*gpgpu_llm_tap)(void *,uint32_t layer,uint32_t stage,
                                     const float *values,size_t count);
typedef struct gpgpu_llm_model gpgpu_llm_model;
typedef struct gpgpu_llm_stats {
    uint64_t dispatches;       /* 已成功完成的COMPUTE数，不是COPY或MAC数。 */
    uint64_t append_calls;     /* 成功Append/Evaluate次数；失败不增加。 */
    uint64_t kv_bytes_written; /* 完成K/V配对追加的逻辑字节，不含失败job部分写。 */
    uint64_t arena_bytes;      /* 静态激活布局高水位；不是含权重的总VRAM。 */
    uint32_t valid_tokens,poisoned;
    /* Native诊断追加字段，不是wire ABI。weight_storage_bytes是resident
     * 所需物理字节；stream模式只占当前tile，必须结合residency理解。 */
    uint64_t weight_storage_bytes;
    uint32_t residency,layers,context,profile;
} gpgpu_llm_stats;

/* 本机剖析接口，不增加wire ABI。0..23为真实层，24为embedding装载，
 * 25为final norm/head/greedy。submit包含参数准备及ioctl，wait包含原fence
 * 与runtime收尾，二者都不是“纯GPU数学”；真实run/queue由KMD计数补充。 */
#define GPGPU_LLM_PROFILE_BUCKETS 26U
#define GPGPU_LLM_PROFILE_OPS 20U
typedef struct { uint64_t calls,submit_ns,wait_ns; } gpgpu_llm_op_profile;
typedef struct {
    gpgpu_llm_op_profile op[GPGPU_LLM_PROFILE_BUCKETS][GPGPU_LLM_PROFILE_OPS];
    uint64_t layer_ns[GPGPU_LLM_PROFILE_BUCKETS], weight_ns[GPGPU_LLM_PROFILE_BUCKETS];
    uint64_t move_ns, h2d_bytes, d2h_bytes, kv_bytes;
    uint64_t weight_pack_ns, weight_upload_ns, weight_map_ns, weight_upload_bytes, windows;
    uint64_t verify_ns; /* 创建时已有tensor SHA校验，一次计量，不重复读模型。 */
} gpgpu_llm_profile;
/* observer只采样计数，不返回/改写张量；enter=1在计时前，0在计时后。
 * 成功和poison都会结束已开始的区间；exit不表示该层成功。
 * 单model串行使用，回调不可重入model；其开销由应用单列并包含在端到端。 */
typedef void (*gpgpu_llm_profile_observer)(void *, unsigned bucket, int enter);
gpgpu_status gpgpuLlmProfileReset(gpgpu_llm_model *, int enable);
gpgpu_status gpgpuLlmGetProfile(const gpgpu_llm_model *, gpgpu_llm_profile *);
gpgpu_status gpgpuLlmSetProfileObserver(gpgpu_llm_model *,gpgpu_llm_profile_observer,void *);
gpgpu_status gpgpuLlmDirectArgs(gpgpu_llm_model *,int enable);

/* 纯配置/权重范围推导，不发ioctl。先验证维度再乘，拒绝零维、溢出、
 * 非法head关系/奇数D、未知flags；count可供装载器核对每个tensor。 */
gpgpu_status gpgpuLlmLayout(const gpgpu_llm_config *,size_t counts[GPGPU_LLM_MAX_WEIGHTS],uint32_t *nweights);
/* Create复制配置并上传权重；返回后host权重可释放。device由应用保活到Destroy。
 * 只读权重和session属于model，所有GPU访问走原runtime/BO/fence。 */
gpgpu_status gpgpuLlmCreate(gpgpu_device *,const gpgpu_llm_config *,
                           const gpgpu_llm_weight *,uint32_t nweights,gpgpu_llm_model **);
void gpgpuLlmDestroy(gpgpu_llm_model *);
/* 重置逻辑KV长度，不重新上传权重。旧尾部不再进入任何算子有效范围；
 * 设备LOST仍需Close/Open，不能用Reset掩盖底层失败。单model不支持并发。 */
gpgpu_status gpgpuLlmReset(gpgpu_llm_model *);
/* Append同一入口处理整段prefill和单token decode。position来自已提交长度，
 * 成功完成所有层、head、argmax及下载后才发布新长度。形状/容量/token错误
 * 在提交前拒绝；已提交后任何错误poison会话，直到显式Reset或Destroy。
 * logits若非NULL，容量至少ntokens*vocab个float；next是GPU argmax结果。 */
gpgpu_status gpgpuLlmAppend(gpgpu_llm_model *,const uint32_t *tokens,uint32_t ntokens,
                           float *logits,size_t logits_count,uint32_t *next,
                           gpgpu_llm_tap,void *tap_context);
gpgpu_status gpgpuLlmGetStats(const gpgpu_llm_model *,gpgpu_llm_stats *);
#endif
