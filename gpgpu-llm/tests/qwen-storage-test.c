/* SPDX-License-Identifier: MIT */
/* host 策略/打包/换窗回归。直接编入产品 qwen_storage.c；只替换 archive
 * 元数据与 runtime 显存操作，不需要网络、真实权重文件、DRM 节点或 VM。
 * 元数据使用缩小的合成矩阵；大矩阵轴取 513x1056，刻意跨 F32 N=512、
 * 低精度 N=256 和 K=1024 的分块边界。此处验证原始字节和 scale 的寻址，不在
 * CPU 解量化/推理，也不把 host 模拟的成功标记冒称设备执行证据。
 */
#include <stdio.h>
#include "../qwen_storage.c"

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "STORAGE FAIL line=%d: %s\n", __LINE__, #x); exit(1); \
} } while (0)
#define MIB (UINT64_C(1) << 20)

struct gpgpu_device { unsigned marker; };
struct gpgpu_qwen_archive { unsigned profile; gpgpu_qwen_tensor tensor[GPGPU_QWEN_TENSOR_COUNT]; };
struct gpgpu_storage { uint64_t bytes; unsigned views; unsigned char *data; };
struct gpgpu_buffer {
    gpgpu_storage *storage;
    size_t offset, bytes;
    unsigned char *data; /* stream 拥有数组，view 借用 storage 的数组。 */
};
static struct {
    gpgpu_memory_limits limits;
    gpgpu_memory_stats used;
    unsigned stream_allocs, storage_allocs, maps, unmaps, copies, waits;
    unsigned live_streams, live_storages, live_views;
    uint64_t pending, next_job;
    uint64_t map_limit, max_map_bytes;
    int fail_storage, fail_unmap;
} mock;
static unsigned cases;

static void reset_mock(void)
{
    CHECK(!mock.live_streams && !mock.live_storages && !mock.live_views && !mock.pending);
    memset(&mock, 0, sizeof(mock));
    mock.limits = (gpgpu_memory_limits){128 * MIB, 128 * MIB, 256 * MIB, 64 * MIB};
    mock.map_limit = GPGPU_QWEN_WINDOW_BYTES;
}
static void no_resources(void)
{
    CHECK(!mock.live_streams && !mock.live_storages && !mock.live_views && !mock.pending);
}
gpgpu_qwen_tensor gpgpuQwenTensor(const gpgpu_qwen_archive *a, unsigned i)
{ CHECK(a && i < GPGPU_QWEN_TENSOR_COUNT); return a->tensor[i]; }
unsigned gpgpuQwenProfile(const gpgpu_qwen_archive *a)
{ CHECK(a); return a->profile; }
gpgpu_status gpgpuGetMemoryLimits(gpgpu_device *d, gpgpu_memory_limits *out)
{ CHECK(d && out); *out = mock.limits; return GPGPU_STATUS_OK; }
gpgpu_status gpgpuGetMemoryStats(gpgpu_device *d, gpgpu_memory_stats *out, int reset)
{ CHECK(d && out && !reset); *out = mock.used; return GPGPU_STATUS_OK; }

gpgpu_status gpgpuMalloc(gpgpu_device *d, size_t bytes, gpgpu_buffer **out)
{
    CHECK(d && out && bytes == GPGPU_QWEN_WORK_BYTES && !mock.pending);
    mock.stream_allocs++;
    *out = calloc(1, sizeof(**out)); CHECK(*out);
    (*out)->data = malloc(bytes); CHECK((*out)->data);
    (*out)->bytes = bytes;
    mock.live_streams++;
    return GPGPU_STATUS_OK;
}
void gpgpuFree(gpgpu_buffer *b)
{
    if (!b) return;
    CHECK(!mock.pending && !b->storage && mock.live_streams);
    free(b->data); free(b); mock.live_streams--;
}
gpgpu_status gpgpuStorageAlloc(gpgpu_device *d, uint64_t bytes, gpgpu_storage **out)
{
    CHECK(d && out && bytes && !(bytes % 4096) && !mock.pending);
    mock.storage_allocs++; *out = NULL;
    if (mock.fail_storage) return GPGPU_STATUS_NO_MEMORY;
    CHECK(bytes <= mock.limits.max_bo);
    /* 非溢出的真实配额约束，避免模拟器宽松接受 AUTO 错选的常驻分配。 */
    CHECK(mock.used.vram <= mock.limits.vram && bytes <= mock.limits.vram - mock.used.vram);
    CHECK(mock.used.vram <= mock.limits.file && mock.used.system <= mock.limits.file - mock.used.vram);
    CHECK(bytes <= mock.limits.file - mock.used.vram - mock.used.system);
    *out = calloc(1, sizeof(**out)); CHECK(*out);
    (*out)->bytes = bytes; (*out)->data = malloc((size_t)bytes); CHECK((*out)->data);
    memset((*out)->data, 0xcd, (size_t)bytes);
    mock.live_storages++;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuStorageFree(gpgpu_storage *p)
{
    CHECK(p && !mock.pending);
    if (p->views) return GPGPU_STATUS_BUSY;
    CHECK(mock.live_storages);
    free(p->data); free(p); mock.live_storages--;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuStorageMap(gpgpu_storage *p, uint64_t offset, size_t bytes, gpgpu_buffer **out)
{
    CHECK(p && out && !mock.pending && !(offset % 4096) && bytes && !(bytes % 4096));
    CHECK(offset <= p->bytes && bytes <= p->bytes - offset);
    /* 产品只保留一个有限 view，旧 view 必须先 UNMAP 再 MAP 新窗口。 */
    CHECK(!mock.live_views && !p->views && bytes <= mock.map_limit);
    if (bytes > mock.max_map_bytes) mock.max_map_bytes = bytes;
    *out = calloc(1, sizeof(**out)); CHECK(*out);
    (*out)->storage = p; (*out)->offset = (size_t)offset; (*out)->bytes = bytes;
    (*out)->data = p->data ? p->data + offset : NULL;
    p->views++; mock.live_views++; mock.maps++;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuStorageUnmap(gpgpu_buffer *b)
{
    CHECK(b && b->storage && b->storage->views == 1 && mock.live_views == 1);
    CHECK(!mock.pending); /* H2D 必须 Wait 后才能释放其 view。 */
    b->storage->views--; mock.live_views--; mock.unmaps++; free(b);
    return mock.fail_unmap ? GPGPU_STATUS_DEVICE_LOST : GPGPU_STATUS_OK;
}
gpgpu_status gpgpuMemcpyH2D(gpgpu_buffer *b, size_t offset, const void *source,
                           size_t bytes, gpgpu_job *job)
{
    CHECK(b && source && job && !mock.pending && b->data);
    CHECK(offset <= b->bytes && bytes <= b->bytes - offset);
    memcpy(b->data + offset, source, bytes);
    mock.copies++; job->id = ++mock.next_job; mock.pending = job->id;
    return GPGPU_STATUS_OK;
}
gpgpu_status gpgpuWait(gpgpu_device *d, gpgpu_job job, uint64_t timeout)
{
    CHECK(d && mock.pending && job.id == mock.pending && timeout == UINT64_MAX);
    mock.pending = 0; mock.waits++;
    return GPGPU_STATUS_OK;
}

static unsigned char raw_byte(unsigned tensor, size_t index)
{ return (unsigned char)(tensor * 17U + index * 29U + (index >> 8) * 7U); }

static void fixture(gpgpu_qwen_archive *a, unsigned profile, int sensitive_f32)
{
    memset(a, 0, sizeof(*a));
    a->profile = profile;
    for (unsigned i = 0; i < GPGPU_QWEN_TENSOR_COUNT; i++) if (matrix(i)) {
        unsigned format = profile ? GPGPU_WEIGHT_BF16 : GPGPU_WEIGHT_F32;
        unsigned rows = 2, columns = 64;
        if (i == 0 || i == 4 + LLM_WQ || i == 4 + LLM_DOWN) {
            rows = 513; columns = 1056;
            if (profile) format = i == 4 + LLM_DOWN ? GPGPU_WEIGHT_INT4 : GPGPU_WEIGHT_BF16;
            if (sensitive_f32 && i == 4 + LLM_WQ) format = GPGPU_WEIGHT_F32;
        }
        size_t row_bytes = format == GPGPU_WEIGHT_F32 ? columns * 4U :
                           format == GPGPU_WEIGHT_BF16 ? columns * 2U : columns / 2U;
        size_t bytes = rows * row_bytes;
        unsigned char *data = malloc(bytes); CHECK(data);
        for (size_t j = 0; j < bytes; j++) data[j] = raw_byte(i, j);
        /* INT4 每 nibble 只取 0..7，避开保留码 -8；这里比较打包字节即可。 */
        if (format == GPGPU_WEIGHT_INT4)
            for (size_t j = 0; j < bytes; j++) data[j] &= 0x77;
        size_t scale_bytes = format == GPGPU_WEIGHT_INT4 ? (size_t)rows * (columns / 32) * 4 : 0;
        float *scales = scale_bytes ? malloc(scale_bytes) : NULL;
        CHECK(!scale_bytes || scales);
        for (size_t j = 0; j < scale_bytes / 4; j++) scales[j] = 1.0f + (float)j / 128.0f;
        a->tensor[i] = (gpgpu_qwen_tensor){data, scales, bytes, scale_bytes, format, rows, columns};
    }
}
static void destroy_fixture(gpgpu_qwen_archive *a)
{
    for (unsigned i = 0; i < GPGPU_QWEN_TENSOR_COUNT; i++) {
        free((void *)a->tensor[i].data); free((void *)a->tensor[i].scales);
    }
}

static void check_tile(const gpgpu_qwen_archive *a, unsigned index, unsigned ordinal,
                       const gpgpu_qwen_tile *tile)
{
    const gpgpu_qwen_tensor *t = &a->tensor[index];
    unsigned tn = gpgpuQwenTileN(t->format), tk = GPGPU_QWEN_TILE_K;
    unsigned kn = (t->columns + tk - 1U) / tk;
    unsigned n0 = ordinal / kn * tn, k0 = ordinal % kn * tk;
    unsigned n = t->rows - n0 < tn ? t->rows - n0 : tn;
    unsigned k = t->columns - k0 < tk ? t->columns - k0 : tk;
    CHECK(tile->n0 == n0 && tile->k0 == k0 && tile->n == n && tile->k == k);
    CHECK(tile->format == t->format && tile->weight.buffer);
    unsigned unit = t->format == GPGPU_WEIGHT_F32 ? 4 : 2;
    size_t whole_row = t->format == GPGPU_WEIGHT_INT4 ? t->columns / 2 : t->columns * unit;
    size_t part_row = t->format == GPGPU_WEIGHT_INT4 ? k / 2 : k * unit;
    size_t column_byte = t->format == GPGPU_WEIGHT_INT4 ? k0 / 2 : k0 * unit;
    const unsigned char *packed = tile->weight.buffer->data + tile->weight.offset;
    for (unsigned row = 0; row < n; row++)
        CHECK(!memcmp(packed + row * part_row,
            (const unsigned char *)t->data + (size_t)(n0 + row) * whole_row + column_byte, part_row));
    if (t->format == GPGPU_WEIGHT_INT4) {
        size_t data_bytes = n * part_row, scale_offset = (data_bytes + 63U) & ~(size_t)63;
        CHECK(tile->scale.buffer == tile->weight.buffer);
        CHECK(tile->scale.offset == tile->weight.offset + scale_offset);
        for (size_t j = data_bytes; j < scale_offset; j++) CHECK(!packed[j]);
        for (unsigned row = 0; row < n; row++)
            CHECK(!memcmp(packed + scale_offset + (size_t)row * (k / 32) * 4,
                t->scales + (size_t)(n0 + row) * (t->columns / 32) + k0 / 32, (k / 32) * 4));
    } else CHECK(!tile->scale.buffer && !tile->scale.offset);
}

static uint64_t packed_modes(gpgpu_device *d, gpgpu_qwen_archive *a, void *work)
{
    uint64_t required = 0;
    for (unsigned mode = GPGPU_QWEN_STREAM; mode <= GPGPU_QWEN_RESIDENT; mode++) {
        reset_mock();
        uint64_t limit = a->profile ? GPGPU_QWEN_WINDOW_MIXED_BYTES : GPGPU_QWEN_WINDOW_BYTES;
        /* 合成mixed敏感矩阵取WQ；其最大F32块为完整2MiB，必须可被映射。 */
        if (a->profile && a->tensor[4 + LLM_WQ].format == GPGPU_WEIGHT_F32)
            limit = GPGPU_QWEN_WORK_BYTES;
        mock.map_limit = limit;
        /* 工作区按真实运行方式复用，预填非零值，不能依赖malloc恰好清零。
         * resident在Create打包，stream在Bind打包，两处都要覆盖此条件。 */
        memset(work, 0xa5, GPGPU_QWEN_WORK_BYTES);
        gpgpu_qwen_store *s = NULL;
        CHECK(gpgpuQwenStoreCreate(d, a, mode, work, &s) == GPGPU_STATUS_OK);
        CHECK(s && gpgpuQwenStoreMode(s) == mode);
        if (mode == GPGPU_QWEN_RESIDENT) CHECK(s->window_limit == limit);
        else CHECK(s->stream->bytes == GPGPU_QWEN_WORK_BYTES && !mock.maps);
        if (required) CHECK(gpgpuQwenStoreBytes(s) == required);
        required = gpgpuQwenStoreBytes(s);
        unsigned uploaded = mock.copies, bound = 0;
        unsigned maps_before = mock.maps;
        const unsigned matrices[] = {0, 4 + LLM_WQ, 4 + LLM_DOWN};
        for (size_t i = 0; i < sizeof(matrices) / sizeof(matrices[0]); i++) {
            unsigned index = matrices[i];
            const gpgpu_qwen_tensor *t = &a->tensor[index];
            unsigned tn = gpgpuQwenTileN(t->format), tk = GPGPU_QWEN_TILE_K;
            unsigned count = ((t->rows + tn - 1U) / tn) * ((t->columns + tk - 1U) / tk);
            CHECK(gpgpuQwenStoreTiles(s, index) == count && count > 1);
            for (unsigned j = 0; j < count; j++) {
                gpgpu_qwen_tile tile;
                memset(work, 0xa5, GPGPU_QWEN_WORK_BYTES);
                CHECK(gpgpuQwenStoreBind(s, index, j, &tile) == GPGPU_STATUS_OK);
                check_tile(a, index, j, &tile); bound++;
                if (mode == GPGPU_QWEN_RESIDENT) {
                    const struct location *l = &s->dir[index].tile[j];
                    CHECK(l->span <= limit && tile.weight.buffer->bytes <= limit);
                    CHECK(tile.weight.offset + l->span <= tile.weight.buffer->bytes);
                }
            }
        }
        CHECK(mock.copies == uploaded + (mode == GPGPU_QWEN_STREAM ? bound : 0));
        CHECK(mock.waits == mock.copies && !mock.pending);
        if (mode == GPGPU_QWEN_STREAM) CHECK(!mock.maps && !mock.unmaps);
        else if (a->profile) {
            CHECK(mock.maps > maps_before); /* 真正Bind跨窗，不能只断言cap字段。 */
            CHECK(mock.max_map_bytes == limit);
        }
        gpgpu_qwen_tile unused;
        CHECK(gpgpuQwenStoreBind(s, GPGPU_QWEN_TENSOR_COUNT, 0, &unused) == GPGPU_STATUS_INVALID);
        CHECK(gpgpuQwenStoreBind(s, 0, gpgpuQwenStoreTiles(s, 0), &unused) == GPGPU_STATUS_INVALID);
        gpgpuQwenStoreDestroy(s); no_resources(); cases++;
    }
    return required;
}

static void policy_case(gpgpu_device *d, gpgpu_qwen_archive *a, void *work,
                        unsigned requested, gpgpu_status status, unsigned chosen)
{
    gpgpu_qwen_store *s = NULL;
    CHECK(gpgpuQwenStoreCreate(d, a, requested, work, &s) == status);
    if (status == GPGPU_STATUS_OK) {
        CHECK(s && gpgpuQwenStoreMode(s) == chosen);
        CHECK(mock.stream_allocs == (chosen == GPGPU_QWEN_STREAM));
        CHECK(mock.storage_allocs == (chosen == GPGPU_QWEN_RESIDENT));
    } else {
        CHECK(!s && !mock.stream_allocs); /* explicit resident 失败不得偷退 stream。 */
        CHECK(mock.storage_allocs == (unsigned)mock.fail_storage);
    }
    gpgpuQwenStoreDestroy(s); no_resources(); cases++;
}

static void policies(gpgpu_device *d, gpgpu_qwen_archive *a, void *work, uint64_t required)
{
    /* 精确剩余额度等于 reserve+packed 时应成功；少一字节则不可常驻。
     * 使用非零 SYSTEM 占用，让旧的“只扣 used.vram”实现一定选择错误模式。
     */
    reset_mock(); mock.used.vram = 8 * MIB; mock.used.system = 16 * MIB;
    mock.limits.vram = mock.used.vram + 64 * MIB + required;
    mock.limits.file = mock.used.vram + mock.used.system + 64 * MIB + required;
    policy_case(d, a, work, GPGPU_QWEN_AUTO, GPGPU_STATUS_OK, GPGPU_QWEN_RESIDENT);

    reset_mock(); mock.used.vram = 8 * MIB; mock.used.system = 16 * MIB;
    mock.limits.file = mock.used.vram + mock.used.system + 64 * MIB + required - 1;
    policy_case(d, a, work, GPGPU_QWEN_AUTO, GPGPU_STATUS_OK, GPGPU_QWEN_STREAM);

    reset_mock(); mock.used.vram = 8 * MIB; mock.used.system = 16 * MIB;
    mock.limits.file = mock.used.vram + mock.used.system + 64 * MIB + required - 1;
    policy_case(d, a, work, GPGPU_QWEN_RESIDENT, GPGPU_STATUS_NO_MEMORY, 0);

    reset_mock();
    policy_case(d, a, work, GPGPU_QWEN_STREAM, GPGPU_STATUS_OK, GPGPU_QWEN_STREAM);
    for (unsigned mode = GPGPU_QWEN_AUTO; mode <= GPGPU_QWEN_RESIDENT; mode += 2) {
        reset_mock(); mock.fail_storage = 1;
        policy_case(d, a, work, mode, GPGPU_STATUS_NO_MEMORY, 0);
    }
    /* 防减法下溢/旧加法回绕：这些快照不能被误判为极大可用空间。 */
    for (unsigned kind = 0; kind < 4; kind++) {
        reset_mock();
        if (kind == 0) mock.used.vram = mock.limits.vram + 1;
        if (kind == 1) { mock.used.vram = 2 * MIB; mock.limits.file = MIB; }
        if (kind == 2) mock.used.system = mock.limits.file + 1;
        if (kind == 3) { mock.used.vram = UINT64_MAX - 1; mock.used.system = UINT64_MAX; }
        policy_case(d, a, work, GPGPU_QWEN_AUTO, GPGPU_STATUS_OK, GPGPU_QWEN_STREAM);
    }
}

static void windows(uint64_t limit)
{
    reset_mock();
    /* 只测试映射元数据，物理存储不分配 64MiB 数组；这里不进行数据复制。
     * typed 字节正确性由上面的真实 pack/Bind 检查独立覆盖。
     */
    gpgpu_storage *p = calloc(1, sizeof(*p)); CHECK(p);
    p->bytes = limit + 3U * 4096U;
    mock.live_storages = 1;
    gpgpu_qwen_store *s = calloc(1, sizeof(*s)); CHECK(s);
    s->storage = p; s->bytes = p->bytes; s->window_limit = limit;
    mock.map_limit = limit;
    gpgpu_arg_binding b;
    struct location l = {.offset = 0, .span = 4096};
    l.span = (uint32_t)limit + 4096;
    CHECK(window(s, &l, &b) == GPGPU_STATUS_INVALID && !mock.maps && !s->window);
    l.span = 4096;
    CHECK(window(s, &l, &b) == GPGPU_STATUS_OK);
    CHECK(mock.maps == 1 && !mock.unmaps && !b.offset);
    CHECK(s->window_bytes == limit);
    l.offset = limit - 4096;
    CHECK(window(s, &l, &b) == GPGPU_STATUS_OK);
    CHECK(mock.maps == 1 && !mock.unmaps && b.offset == l.offset);
    /* span 刚好结束于边界可复用；同起点多跨一页必须换窗。 */
    l.span = 8192;
    CHECK(window(s, &l, &b) == GPGPU_STATUS_OK);
    CHECK(mock.maps == 2 && mock.unmaps == 1 && !b.offset);
    CHECK(s->window_offset == l.offset && s->window_bytes == 4U * 4096U);
    l.offset = 0; l.span = 4096;
    CHECK(window(s, &l, &b) == GPGPU_STATUS_OK); /* 向后访问旧区域也要换窗。 */
    CHECK(mock.maps == 3 && mock.unmaps == 2 && !b.offset);
    l.offset = limit;
    CHECK(window(s, &l, &b) == GPGPU_STATUS_OK); /* offset 恰等于旧窗尾。 */
    CHECK(mock.maps == 4 && mock.unmaps == 3 && !b.offset);
    CHECK(s->window_bytes == 3U * 4096U);
    l.offset = p->bytes - 4096;
    CHECK(window(s, &l, &b) == GPGPU_STATUS_OK);
    CHECK(mock.maps == 4 && mock.unmaps == 3 && b.offset == 8192);
    CHECK(b.offset + l.span == b.buffer->bytes); /* 尾页准确到 view 末端。 */
    gpgpuQwenStoreDestroy(s);
    CHECK(mock.unmaps == 4 && mock.max_map_bytes == limit); no_resources(); cases++;
}

static void mixed_unmap_error(gpgpu_device *d, gpgpu_qwen_archive *a, void *work)
{
    reset_mock(); mock.map_limit = GPGPU_QWEN_WINDOW_MIXED_BYTES;
    gpgpu_qwen_store *s = NULL;
    CHECK(gpgpuQwenStoreCreate(d, a, GPGPU_QWEN_RESIDENT, work, &s) == GPGPU_STATUS_OK);
    CHECK(s->window && s->window_offset > 0);
    unsigned maps = mock.maps, copies = mock.copies, unmaps = mock.unmaps;
    mock.fail_unmap = 1;
    gpgpu_qwen_tile tile;
    CHECK(gpgpuQwenStoreBind(s, 0, 0, &tile) == GPGPU_STATUS_DEVICE_LOST);
    CHECK(!s->window && mock.unmaps == unmaps + 1 && mock.maps == maps && mock.copies == copies);
    gpgpuQwenStoreDestroy(s); no_resources(); cases++;
}

int main(void)
{
    gpgpu_device device = {0};
    gpgpu_qwen_archive archive;
    CHECK(GPGPU_QWEN_WINDOW_BYTES == 64 * MIB);
    CHECK(GPGPU_QWEN_WINDOW_MIXED_BYTES == 512U * 1024U);
    fixture(&archive, 0, 0);
    void *work = malloc(GPGPU_QWEN_WORK_BYTES); CHECK(work);
    uint64_t required = packed_modes(&device, &archive, work);
    policies(&device, &archive, work, required);
    windows(GPGPU_QWEN_WINDOW_BYTES);
    destroy_fixture(&archive);
    fixture(&archive, 1, 0);
    required = packed_modes(&device, &archive, work);
    policies(&device, &archive, work, required);
    windows(GPGPU_QWEN_WINDOW_MIXED_BYTES);
    mixed_unmap_error(&device, &archive, work);
    destroy_fixture(&archive);
    /* mixed允许保留FP32敏感矩阵：实际最大tile决定2MiB窗口，不误拒绝，
     * stream仍保留原2MiB BO，resident逐字节结果必须与stream相同。 */
    fixture(&archive, 1, 1);
    packed_modes(&device, &archive, work);
    destroy_fixture(&archive);
    windows(GPGPU_QWEN_WORK_BYTES);
    free(work); no_resources();
    printf("QWEN_STORAGE_HOST=PASS cases=%u typed_formats=3 window_caps=64MiB,512KiB,2MiB\n", cases);
    return 0;
}
