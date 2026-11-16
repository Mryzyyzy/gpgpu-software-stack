/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_OPERATOR_H
#define GPGPU_OPERATOR_H
#include "../../gpgpu-runtime/include/gpgpu.h"
#include "gpgpu_ops.h"
/* Native参数，不是wire结构。标量按对应schema放slot，地址槽的scalar须0，
 * 改由buffer+offset表达；slot7栈由库管理。只支持规范连续布局/固定权重
 * output-major，flags保留零，不偷偷接受任意stride/transpose。
 * 传入buffer由调用者保活到Run返回；库只拥有本次code/args/stack。 */
typedef struct gpgpu_operator_params {
    uint64_t scalar[7];
    gpgpu_arg_binding binding[7];
    uint32_t flags;
} gpgpu_operator_params;
/* 同步基线：经原runtime Launch/WAIT/fence执行，不是host CPU回退。
 * 先检查能力、shape、精确BO范围和storage别名，再分配临时BO。
 * ID14..18也可使用；可复用异步session见gpgpu_stream.h。 */
gpgpu_status gpgpuOperatorRun(gpgpu_device *,uint32_t id,const gpgpu_operator_params *);
#endif
