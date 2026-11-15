/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_MATH_V1_H
#define GPGPU_MATH_V1_H
/* 固定版本的标量数学基础，不调用宿主libm，不依赖GPU barrier/共享内存。
 * exp先用ln2缩小到[-ln2/2,ln2/2]，再用七阶Taylor/Horner。
 * 当前保证有限输入[-80,80]；越界明确饱和，NaN/Inf按下方规则返回。
 * 此处是近似算法；测试的oracle必须是独立double libm，不能互相调用。 */
static inline float gpgpu_exp_v1(float x)
{
    union { float f; unsigned u; } bits = { .f = x };
    if ((bits.u & 0x7fffffffU) > 0x7f800000U) return x + x;
    if (x > 80.0f) { bits.u=0x7f800000U; return bits.f; }
    if (x < -80.0f) return 0.0f;
    int n = (int)(x * 1.4426950408889634f + (x >= 0.0f ? 0.5f : -0.5f));
    float r = x - (float)n * 0.6931471805599453f;
    float p = 1.0f/5040.0f;
    p = 1.0f/720.0f + r*p;
    p = 1.0f/120.0f + r*p;
    p = 1.0f/24.0f + r*p;
    p = 1.0f/6.0f + r*p;
    p = 0.5f + r*p;
    p = 1.0f + r*p;
    p = 1.0f + r*p;
    bits.u = (unsigned)(n+127) << 23;
    return p * bits.f;
}
static inline float gpgpu_silu_v1(float x)
{
    if (x > 80.0f) return x;
    if (x < -80.0f) { union { unsigned u; float f; } z={0x80000000U}; return z.f; }
    return x / (1.0f + gpgpu_exp_v1(-x));
}
/* K递增的串行FP32求和；不能假定SIMT lane之间有共享归约机制。
 * 编译必须-ffp-contract=off，避免编译器改变数值运算序列。 */
static inline float gpgpu_sum_v1(const float *p, unsigned n)
{
    float sum=0.0f;
    for (unsigned i=0;i<n;i++) sum += p[i];
    return sum;
}
#endif
