/* SPDX-License-Identifier: MIT */
#include "math-v1.h"
/* RV32测试专用入口，非正式kernel包。输入/输出/4KiB栈来自独立args槽。
 * 每项输出exp和SiLU，最后一项是串行归约；避免把数学helper自身当oracle。 */
void math_main(const unsigned long long *args)
{
    const float *in=(const float *)(unsigned)args[0];
    float *out=(float *)(unsigned)args[1];
    unsigned n=(unsigned)args[3];
    for (unsigned i=0;i<n;i++) {
        out[2*i]=gpgpu_exp_v1(in[i]);
        out[2*i+1]=gpgpu_silu_v1(in[i]);
    }
    out[2*n]=gpgpu_sum_v1(in,n);
}
