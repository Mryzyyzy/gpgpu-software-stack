/* SPDX-License-Identifier: MIT */
/* 只测真实 guest CLI 的 fixture 解析，不打开设备、不加载真实模型。
 * 将产品 main 改名后直接包含同目录源码，load_cases/readn/u32 和 REQUIRE
 * 均来自实际实现；不复制解析逻辑，也不替换失败 guard。未使用的 GPU 路径
 * 由 -ffunction-sections/-fdata-sections/--gc-sections 裁掉。
 */
#include <inttypes.h>
#define main ignored_main
#include "gpgpu-qwen-full.c"
#undef main

/* 唯一外部依赖桩：合成 fixture 的 metadata identity 是固定 32 个零。
 * 这只验证 load_cases 的 identity 比较，不声称验证真实模型 SHA 或 logits。
 * archive 不解引用，因此 main 可传 NULL，不需要伪造完整 archive 结构。
 */
const uint8_t *gpgpuQwenMetadataHash(const gpgpu_qwen_archive *archive)
{
    static const uint8_t zero[32] = {0};
    (void)archive;
    return zero;
}

int main(int argc, char **argv)
{
    /* wrapper 启动/I/O 错误用 exit=2，区别于实际解析器 REQUIRE 的 exit=1。
     * Python 还会核对产品 guard 的行号和表达式，不能把 wrapper 错误、信号
     * 或段错误当成“恶意 fixture 已被拒绝”。
     */
    if (argc != 2) {
        fprintf(stderr, "fixture wrapper 用法：%s fixture.bin\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("fixture wrapper fopen"); return 2; }
    struct sample cases[3] = {{0}};
    load_cases(f, NULL, cases);
    if (fclose(f)) { perror("fixture wrapper fclose"); return 2; }
    /* 合法输入不仅检查返回码，还发布每个 case 的实际解析结果与两个 seek
     * 起点，让 Python 独立核对是否读完了三例、是否遵守文件布局。
     */
    for (unsigned i = 0; i < 3; i++) {
        const struct sample *s = &cases[i];
        printf("FIXTURE_CASE id=%u n=%u own=%" PRIdMAX " teacher=%" PRIdMAX
               " first=%u last=%u greedy_last=%u teacher_last=%u\n",
               s->id, s->n, (intmax_t)s->own_offset, (intmax_t)s->teacher_offset,
               s->tokens[0], s->tokens[s->n - 1], s->greedy[STEPS - 1], s->teacher[STEPS - 1]);
    }
    puts("QWEN_FULL_FIXTURE_HOST=PASS cases=3");
    return 0;
}
