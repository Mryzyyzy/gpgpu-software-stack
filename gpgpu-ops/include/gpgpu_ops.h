/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_OPS_H
#define GPGPU_OPS_H
#include "../../include/compute/gpgpu_kernel_abi.h"
/* 此结构是native C元数据，不直接memcpy到设备/UAPI。持有者另管理BO引用。
 * dtype/rank/shape/stride说明视图，offset和storage_bytes均以字节计。
 * 首版支持连续行主序及二维转置；packed INT4使用专门的一维连续约定。 */
#define GPGPU_DTYPE_F32 1U
#define GPGPU_DTYPE_BF16 2U
#define GPGPU_DTYPE_E4M3 3U
#define GPGPU_DTYPE_E5M2 4U
#define GPGPU_DTYPE_E2M1 5U
#define GPGPU_DTYPE_I4 6U
struct gpgpu_tensor_desc {
    uint32_t dtype,rank;
    uint64_t shape[4],stride[4];
    uint64_t offset,storage_bytes;
};
/* span只在成功时写回；不接受空维、未知dtype、负stride编码、越界或溢出。
 * 这里只验证元数据布局，不替代BO权限或GPUVM访存检查。 */
/* 仅用于调用者已确认属于同一存储对象的两个视图；按字节范围保守拒绝别名。 */
int gpgpuTensorDisjoint(const struct gpgpu_tensor_desc *,const struct gpgpu_tensor_desc *);
int gpgpuTensorSpan(const struct gpgpu_tensor_desc *,uint64_t *span);
#endif
