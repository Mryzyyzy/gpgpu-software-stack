/* SPDX-License-Identifier: MIT */
/* host 生命周期回归，不执行 GPU 数学、不加载真实模型。
 * 直接编入产品 llm.c，调用实际 plan()/attention_full()，避免在测试中另写
 * 一份生命周期表。算子桩只按实际参数写 producer 的精确范围，并在每次写入
 * 后检查整批 QR 与之前 query 的 ATT。这样验证的是跨 query 的数据保活，
 * 而不只是检查某几个 offset 恰好不同；分配器未来改变布局也应继续成立。
 * 未使用的模型/GPU路径由函数段垃圾回收移除，编译命令见 Python 驱动。
 */
#include <stdio.h>
#include <stdbool.h>
#include "../llm.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "PLAN FAIL line=%d: %s\n", __LINE__, #x); exit(1); \
} } while (0)

struct gpgpu_buffer { unsigned char *data; size_t bytes; };
struct gpgpu_operator_session { unsigned id; };
static struct {
    gpgpu_llm_model *model;
    unsigned queries, total, position, query, stage, produced;
} trace;
static bool compact_scores = true;

static uint32_t qr_value(size_t i) { return 0x51000000U + (uint32_t)i; }
static uint32_t att_value(size_t i) { return 0xa7000000U + (uint32_t)i; }
static uint32_t scratch_value(unsigned tag, size_t i)
{ return tag + trace.query * 16384U + (uint32_t)i; }

/* 使用 memcpy 读写位模式，不把模拟的 char arena 强转成不兼容数组。
 * 这些值没有浮点含义，只用于抓住覆盖/串行索引错误。
 */
static void put_word(gpgpu_arg_binding b, size_t index, uint32_t value)
{
    CHECK(b.buffer && b.offset <= b.buffer->bytes);
    size_t offset = b.offset + index * 4;
    CHECK(offset <= b.buffer->bytes && 4 <= b.buffer->bytes - offset);
    memcpy(b.buffer->data + offset, &value, 4);
}
static uint32_t get_word(gpgpu_arg_binding b, size_t index)
{
    uint32_t value;
    CHECK(b.buffer && b.offset <= b.buffer->bytes);
    size_t offset = b.offset + index * 4;
    CHECK(offset <= b.buffer->bytes && 4 <= b.buffer->bytes - offset);
    memcpy(&value, b.buffer->data + offset, 4);
    return value;
}
static void protected_values(void)
{
    gpgpu_llm_model *m = trace.model;
    size_t all_qr = (size_t)m->cfg.capacity * m->cfg.hidden;
    for (size_t i = 0; i < all_qr; i++)
        CHECK(get_word(view(m, QR), i) == qr_value(i));
    for (size_t i = 0; i < (size_t)trace.produced * m->cfg.hidden; i++)
        CHECK(get_word(view(m, ATT), i) == att_value(i));
}

gpgpu_status gpgpuMalloc(gpgpu_device *device, size_t bytes, gpgpu_buffer **out)
{
    (void)device;
    CHECK(bytes && out);
    *out = calloc(1, sizeof(**out)); CHECK(*out);
    (*out)->data = malloc(bytes); CHECK((*out)->data);
    (*out)->bytes = bytes;
    memset((*out)->data, 0xcd, bytes);
    return GPGPU_STATUS_OK;
}

gpgpu_status gpgpuOperatorEnqueue(gpgpu_operator_session *session,
                                 const gpgpu_operator_params *p)
{
    gpgpu_llm_model *m = trace.model;
    size_t scratch = (size_t)m->cfg.heads * trace.total;
    CHECK(trace.query < trace.queries);
    protected_values();
    if (session->id == GPGPU_KERNEL_QK) {
        CHECK(trace.stage == 0);
        CHECK(p->binding[0].buffer == m->arena);
        CHECK(p->binding[0].offset == m->activation[QR].offset +
              (size_t)trace.query * m->cfg.hidden * 4);
        CHECK((uint32_t)p->scalar[3] == 1 && p->scalar[3] >> 32 == trace.total);
        CHECK(p->scalar[6] == trace.position + trace.query);
        for (size_t i = 0; i < scratch; i++)
            put_word(p->binding[2], i, scratch_value(0x12000000U, i));
        trace.stage = 1;
    } else if (session->id == GPGPU_KERNEL_SOFTMAX) {
        CHECK(trace.stage == 1);
        CHECK(p->scalar[2] == m->cfg.heads && p->scalar[3] == trace.total);
        for (size_t i = 0; i < scratch; i++) {
            CHECK(get_word(p->binding[0], i) == scratch_value(0x12000000U, i));
            put_word(p->binding[1], i, scratch_value(0x23000000U, i));
        }
        trace.stage = 2;
    } else {
        CHECK(session->id == GPGPU_KERNEL_PV && trace.stage == 2);
        CHECK(p->binding[2].offset == m->activation[ATT].offset +
              (size_t)trace.query * m->cfg.hidden * 4);
        for (size_t i = 0; i < scratch; i++)
            CHECK(get_word(p->binding[0], i) == scratch_value(0x23000000U, i));
        for (size_t i = 0; i < m->cfg.hidden; i++)
            put_word(p->binding[2], i, att_value((size_t)trace.query * m->cfg.hidden + i));
        trace.produced++;
        trace.query++;
        trace.stage = 0;
    }
    /* 尤其在下一 query 的 QK 写 SCORE 后检查旧 ATT；旧 context=64 布局
     * 在这里立即失败，而不是等模型最终 logits 才发现数值偏差。
     */
    protected_values();
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuOperatorFinish(gpgpu_operator_session *session)
{ CHECK(session); return GPGPU_STATUS_OK; }

/* attention_full 的 tap(NULL) 不应进行下载。保留显式失败桩，防止未来
 * 改动意外走到真实 runtime 或把 host 下载结果用于本测试的保活证明。
 */
gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *b, size_t o, const void *p, size_t n, gpgpu_job *j)
{ (void)b; (void)o; (void)p; (void)n; (void)j; CHECK(0); return GPGPU_STATUS_IO; }
gpgpu_status gpgpuMemcpyD2H(void *p, gpgpu_buffer *b, size_t o, size_t n, gpgpu_job *j)
{ (void)b; (void)o; (void)p; (void)n; (void)j; CHECK(0); return GPGPU_STATUS_IO; }
gpgpu_status gpgpuWait(gpgpu_device *d, gpgpu_job j, uint64_t t)
{ (void)d; (void)j; (void)t; CHECK(0); return GPGPU_STATUS_IO; }

static void simulate(unsigned capacity, unsigned queries, unsigned position)
{
    gpgpu_llm_model m = {0};
    m.wide = m.full = 1;
    m.cfg = (gpgpu_llm_config){.capacity = capacity, .hidden = 896,
        .intermediate = 4864, .heads = 14, .kv_heads = 2, .head_dim = 64, .vocab = 151936};
    CHECK(plan(&m) == GPGPU_STATUS_OK);
    /* 紧凑 scratch 的断言延后到所有跨 query 写入完成：回退整个旧 plan 时，
     * 先让数据保护断言捕获 ATT 损坏，不能仅因面积不同就提前结束模拟。
     */
    compact_scores = compact_scores &&
        m.activation[SCORE].bytes == (uint64_t)capacity * m.cfg.heads * 4 &&
        m.activation[PROB].bytes == m.activation[SCORE].bytes;
    struct gpgpu_operator_session sessions[] = {
        {GPGPU_KERNEL_QK}, {GPGPU_KERNEL_SOFTMAX}, {GPGPU_KERNEL_PV}
    };
    for (size_t i = 0; i < sizeof(sessions) / sizeof(sessions[0]); i++)
        m.op[sessions[i].id] = &sessions[i];
    trace.model = &m;
    trace.queries = queries; trace.total = position + queries; trace.position = position;
    trace.query = trace.stage = trace.produced = 0;
    CHECK(trace.total <= capacity);
    for (size_t i = 0; i < (size_t)capacity * m.cfg.hidden; i++)
        put_word(view(&m, QR), i, qr_value(i));
    CHECK(attention_full(&m, 0, queries, trace.total, position, NULL, NULL) == GPGPU_STATUS_OK);
    CHECK(trace.produced == queries && trace.stage == 0);
    CHECK(m.stats.dispatches == 3U * queries);
    protected_values();
    free(m.arena->data); free(m.arena);
}

int main(void)
{
    const unsigned capacities[] = {1, 2, 8, 16, 64, 256};
    unsigned simulations = 0;
    for (size_t i = 0; i < sizeof(capacities) / sizeof(capacities[0]); i++) {
        unsigned c = capacities[i];
        simulate(c, c, 0); simulations++; /* 全 context prefill，检查完整 QR 保活。 */
        simulate(c, 1, c - 1); simulations++; /* 长历史后的单 token decode。 */
        if (c > 1) { simulate(c, 2, c - 2); simulations++; }
    }
    CHECK(compact_scores);
    /* 非 full 分支保留批量 score 面积；只核对规划，不冒称执行了旧 GPU 数学。 */
    gpgpu_llm_model old = {0}; old.wide = 1;
    old.cfg = (gpgpu_llm_config){.capacity = 16, .hidden = 896, .intermediate = 4864,
        .heads = 14, .kv_heads = 2, .head_dim = 64, .vocab = 151936};
    CHECK(plan(&old) == GPGPU_STATUS_OK);
    CHECK(old.activation[SCORE].bytes == 16U * 16U * 14U * 4U);
    free(old.arena->data); free(old.arena);
    printf("QWEN_PLAN_HOST=PASS simulations=%u legacy_plan=1\n", simulations);
    return 0;
}
