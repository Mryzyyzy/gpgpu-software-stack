/* SPDX-License-Identifier: MIT */
#ifndef GPGPU_QWEN_STORAGE_H
#define GPGPU_QWEN_STORAGE_H
#include "include/gpgpu_qwen.h"
/* 纯用户态权重策略，绝不把模型名/层号交给KMD。工作区固定2MiB；
 * resident只在VRAM物理storage中预打包，始终保留一个有限GPUVA窗口。
 * archive与pack由调用者保活，store拥有tile或storage/window及小型目录。 */
#define GPGPU_QWEN_TILE_N 512U
#define GPGPU_QWEN_TILE_N_LOW 256U
#define GPGPU_QWEN_TILE_K 1024U
#define GPGPU_QWEN_WORK_BYTES (2U<<20)
/* FP32保留64MiB旧策略。mixed默认512KiB恰好容纳BF16的256*1024*2，
 * INT4+scale更小；缩小常驻GPUVA可减少临时参数BO引发的全根PTE重建成本。
 * mixed若含FP32敏感矩阵，实际窗口取此下限与最大tile span的较大值，
 * 最多使用既有2MiB工作区；不新增dtype限制、不改变tile或任何执行预算。
 */
#define GPGPU_QWEN_WINDOW_BYTES (64U<<20)
#define GPGPU_QWEN_WINDOW_MIXED_BYTES (512U<<10)
#define GPGPU_QWEN_TENSOR_COUNT (4U+24U*12U)
/* BF16/INT4的基线每MAC有三个状态步骤；256*1024*3低于1M。
 * F32保持原512列，旧少层验证的分块和dispatch数量不变。 */
static inline unsigned gpgpuQwenTileN(unsigned format)
{return format==GPGPU_WEIGHT_F32?GPGPU_QWEN_TILE_N:GPGPU_QWEN_TILE_N_LOW;}
typedef struct gpgpu_qwen_store gpgpu_qwen_store;
typedef struct gpgpu_qwen_tile {
    gpgpu_arg_binding weight,scale; /* 借用当前view或stream BO；下一次Bind可能失效。 */
    uint32_t n0,k0,n,k,format;      /* 原矩阵起点/当前形状，offset单位均为字节。 */
} gpgpu_qwen_tile;
/* 成功发布*out；失败回收已完成创建的资源。pack固定2MiB，由model
 * 持有到Destroy；resident仍需pack准备首次上传，之后不再上传大权重。 */
gpgpu_status gpgpuQwenStoreCreate(gpgpu_device *,gpgpu_qwen_archive *,unsigned mode,void *pack,gpgpu_qwen_store **);
/* 原始装载成本：累计成功路径，Create的首次预上传也包含在内。只读getter
 * 可在推理前后取差；pack/map/upload各自计时，不把容量或估算当测量。 */
typedef struct { uint64_t pack_ns, upload_ns, map_ns, binds, switches, upload_bytes; } gpgpu_qwen_store_profile;
void gpgpuQwenStoreGetProfile(const gpgpu_qwen_store *, gpgpu_qwen_store_profile *);
void gpgpuQwenStoreDestroy(gpgpu_qwen_store *);
unsigned gpgpuQwenStoreMode(const gpgpu_qwen_store *);
uint64_t gpgpuQwenStoreBytes(const gpgpu_qwen_store *);
unsigned gpgpuQwenStoreTiles(const gpgpu_qwen_store *,unsigned tensor);
/* 调用方必须Finish当前tile的所有消费者后才能再次Bind。这个接口不
 * 返回宿主GPU内存指针，而是普通runtime binding，仍经过GPUVM权限校验。 */
gpgpu_status gpgpuQwenStoreBind(gpgpu_qwen_store *,unsigned tensor,unsigned tile,gpgpu_qwen_tile *);
#endif
