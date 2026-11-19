/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_QWEN_H
#define GPGPU_QWEN_H
#include "gpgpu_llm.h"
/* 只读、受控容器：v1为FP32，v2另支持混合INT4/BF16。Open不接触GPU；Verify在首次GPU分配之前验证
 * 所有将使用的tensor的SHA/有限性。archive必须比借用它的model活得久。
 * 原模型24层，prefix只是独立的截断验证策略，不能据此宣称完整推理。
 * archive内含校验缓存，同一个archive/model要求调用者串行使用。 */
typedef struct gpgpu_qwen_archive gpgpu_qwen_archive;
int gpgpuQwenOpen(const char *,gpgpu_qwen_archive **,char *error,size_t);
int gpgpuQwenVerify(gpgpu_qwen_archive *,unsigned layers,char *error,size_t);
void gpgpuQwenClose(gpgpu_qwen_archive *);
const gpgpu_llm_config *gpgpuQwenConfig(const gpgpu_qwen_archive *);
const uint8_t *gpgpuQwenMetadataHash(const gpgpu_qwen_archive *);
gpgpu_llm_weight gpgpuQwenWeight(const gpgpu_qwen_archive *,unsigned);
/* v2的typed view不假装所有数据都是float*。INT4按低nibble先存，scale
 * 独立且每32值一个；BF16保留源位模式。所有指针借用archive只读映射。 */
#define GPGPU_QWEN_LAYERS 24U
#define GPGPU_QWEN_CONTEXT_LIMIT 256U
typedef struct gpgpu_qwen_tensor {
    const void *data;              /* 原始位模式，只在format=F32时是float数组。 */
    const float *scales;           /* INT4的[row,K/32]，其他格式为NULL。 */
    size_t bytes,scale_bytes;      /* 只读文件内有效字节，不含段间对齐padding。 */
    uint32_t format,rows,columns;  /* columns=0表示向量；矩阵采用output-major。 */
} gpgpu_qwen_tensor;
gpgpu_qwen_tensor gpgpuQwenTensor(const gpgpu_qwen_archive *,unsigned);
unsigned gpgpuQwenProfile(const gpgpu_qwen_archive *);
/* AUTO按本device实际配额选择；RESIDENT不足时明确失败，不偷偷回退。
 * context=0采用最多64且不超过资产容量；flags/reserved必须0。 */
enum gpgpu_qwen_residency {GPGPU_QWEN_AUTO,GPGPU_QWEN_STREAM,GPGPU_QWEN_RESIDENT};
typedef struct gpgpu_qwen_options {
    uint32_t context;              /* GPU KV/activation规划容量，不是已生成长度。 */
    uint32_t residency;            /* 创建时固定为AUTO/STREAM/RESIDENT之一。 */
    uint32_t flags,reserved;       /* 本版本必须为零，避免静默接受未来语义。 */
} gpgpu_qwen_options;
gpgpu_status gpgpuLlmCreateFull(gpgpu_device *,gpgpu_qwen_archive *,const gpgpu_qwen_options *,gpgpu_llm_model **);
/* 阶段6可选调度优化：每个query只访问因果可见KV前缀。默认关闭，保留
 * 原Base/完整Tk基线；仅完整模型支持，调用方须在已完成step边界串行设置。
 * 带逐张量tap时仍采用原完整Tk形状，便于直接比较既有诊断参考。 */
gpgpu_status gpgpuLlmCausalBounds(gpgpu_llm_model *,int enable);
/* GPU局部argmax+GPU merge选出全词表token，平分选小ID。CPU下载logits仅
 * 用于有限性/独立对照；不以CPU top1覆盖next。失败不发布KV有效长度。 */
gpgpu_status gpgpuLlmGenerateStep(gpgpu_llm_model *,const uint32_t *,uint32_t,
    float *,size_t,uint32_t *next,gpgpu_llm_tap,void *);
/* 5B-2只计算末位置的完整词表logits，不生成token。前序层使用所有输入
 * token和原始hidden/GQA。append中的greedy仍属于tiny路径；完整生成在5B-3。 */
gpgpu_status gpgpuLlmCreateArchive(gpgpu_device *,gpgpu_qwen_archive *,unsigned layers,gpgpu_llm_model **);
gpgpu_status gpgpuLlmEvaluate(gpgpu_llm_model *,const uint32_t *,uint32_t,
    float *last_logits,size_t,gpgpu_llm_tap,void *);
#endif
