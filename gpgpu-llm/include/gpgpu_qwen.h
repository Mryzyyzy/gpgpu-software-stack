/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_QWEN_H
#define GPGPU_QWEN_H
#include "gpgpu_llm.h"
/* 只读、受控FP32容器。Open不接触GPU；Verify在首次GPU分配之前验证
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
/* 5B-2只计算末位置的完整词表logits，不生成token。前序层使用所有输入
 * token和原始hidden/GQA。append中的greedy仍属于tiny路径；完整生成在5B-3。 */
gpgpu_status gpgpuLlmCreateArchive(gpgpu_device *,gpgpu_qwen_archive *,unsigned layers,gpgpu_llm_model **);
gpgpu_status gpgpuLlmEvaluate(gpgpu_llm_model *,const uint32_t *,uint32_t,
    float *last_logits,size_t,gpgpu_llm_tap,void *);
#endif
