# GPGPU DRM/accel UAPI v1（阶段 3A 冻结）

> **状态**：布局和命令号已冻结；当前 3A 驱动只注册 `QUERY`。其余接口属于 3B–3E，调用应失败，不能把本文误读为已经实现。

## 1. 边界与四种地址

| 地址 | 由谁持有 | 用途 | 能否作为用户 GPUVA |
| --- | --- | --- | --- |
| CPU 用户虚拟地址 | 进程 | `mmap`、应用指针 | 否 |
| CPU 内核虚拟地址 | KMD | MMIO/页表的 CPU 访问 | 否 |
| PCI DMA 地址/IOVA | KMD + DMA API | ring、SYSTEM 页、设备页表 | 否 |
| GPUVA | 每个 DRM file 的 GPUVM | COMPUTE/COPY 参数 | 是，仅设备 ABI v2 启用后 |
| VRAM offset | 设备和 KMD | BAR2 内部位置 | 否 |

前四项是必须明确区分的四类地址；VRAM offset 是第五个设备内部坐标，不能混用。用户接口绝不接受物理 DMA 地址、页表根或原始 descriptor。初版每 file 一个逻辑 context；当前 3A 的逻辑 ID **不代表** v1 QEMU 已支持硬件 context。

## 2. 通用规则

公共头：[gpgpu_accel.h](../include/uapi/drm/gpgpu_accel.h)。所有自定义请求前 16 字节都是 `size:u32, version:u32, flags:u32, reserved:u32`。v1 要求 `size == sizeof(对应结构)`、`version == 1`、未定义 flags 和所有 reserved 为零；不接受更长结构，不静默忽略未知尾部。用户 ioctl 沿当前 Linux native ABI；固定宽度 `__aligned_u64` 使 32/64 位布局一致。设备协议另用 little-endian，KMD 必须转换。

| ioctl 编号 | 请求 | 结构大小 | 3A 状态 | 后续阶段 |
| ---: | --- | ---: | --- | --- |
| `0x00` | QUERY | 72 | 已实现 | 3A |
| `0x01` | BO_CREATE | 32 | 未注册 | 3B |
| `0x02` | BO_INFO | 32 | 未注册 | 3B |
| `0x03` | BO_MMAP_OFFSET | 32 | 未注册 | 3B |
| `0x04` | CPU_PREP | 32 | 未注册 | 3B |
| `0x05` | CPU_FINI | 32 | 未注册 | 3B |
| `0x06` | VM_BIND | 56 | 未注册 | 3D/3E |
| `0x07` | SUBMIT | 96 | 未注册 | 3E |
| `0x08` | COPY | 64 | 未注册 | 3E |
| `0x09` | CONTEXT_STATUS | 40 | 未注册 | 3D/3E |

标准 `GEM_CLOSE`、PRIME、SYNCOBJ 继续用 DRM 自带 ioctl；声明 `DRIVER_GEM/SYNCOBJ` 只是接入框架，不代表 3A 已能创建 BO 或执行 GPU 作业。

## 3. QUERY 与能力位

输入除 `size=72,version=1` 外全部清零；输出包含 `device_abi`（QEMU 当前 `0x00010000`）、设备 caps、`vram_bytes` 和 file 的 `context_id`。3A 的 `accel_caps=0`、`gpuva_bits=0`、`page_size=0`、`max_bind_ops=0`、`max_pending_jobs=0`，含义是 GPUVM/调度尚不可调用。`max_contexts=1` 表示每 file 的逻辑 context 数，不表示可分配的硬件 context 总数。未来逐项完成并通过测试才设置 `BO/GPUVM/SCHED/PRIME` 位；支持 GPUVA 时返回 32 bits、4096 bytes/page、每批最多 64 bind ops、最多 1024 未完成作业、最多 64 硬件 context。

## 4. 后续请求的约束

- BO_CREATE 的 `bytes` 必须非零、页对齐，`domain` 仅 SYSTEM/VRAM；权限、大小、每 file 配额和溢出在 KMD 校验。BO_INFO、MMAP_OFFSET 只对本 file 可见 handle 生效。
- CPU_PREP/FINI 的 `access` 是 READ/WRITE 掩码；PREP 有界等待 GPU 使用完成，FINI 完成 cache 可见性步骤。不能把 fence 顺序与 cache 同步混为一谈。
- VM_BIND 的 `ops_ptr` 指向至多 64 个 32B `drm_gpgpu_bind_op`；KMD 必须只复制一次后整体预检。GPUVA 范围为 `[0x10000, 0x100000000)`，使用 u64 做 `gpuva+bytes` 溢出检查，4KiB 对齐。MAP 重叠拒绝，REMAP 显式替换，UNMAP 允许合法子范围；UNMAP 不读 handle。R/W/X 权限独立，W 需要 R。一个 batch 失败不发布部分映射。
- SUBMIT 的 kernel/args 都是 GPUVA；grid/block 不能为零；依赖 syncobj point 必须在同 file 有效，`max_cycles` 须有界。`accesses_ptr` 指向至多 64 个 8B `(handle, READ/WRITE)`，`access_count` 与 `reserved2` 严格校验；KMD 只复制一次，给每个 BO 建立 `dma_resv` 依赖，访问声明不替代 GPUVM 权限与 owner 校验。COPY 的 src/dst 也都是 GPUVA，不是 BAR2 offset。
- 同步点输入/输出用标准 DRM timeline syncobj handle+point，不能由用户伪造设备 seqno。BO 的 `dma_resv` 负责共享对象的 RAW/WAR/WAW 顺序。
- CONTEXT_STATUS 区分 READY/FAULT/LOST，附故障地址、原因和 reset epoch；故障后旧用户 fence 必须带错误完成。

## 5. 负向测试门禁

`gpgpu-accel/tests/gpgpu-query.c` 已验证 QUERY 的未知版本、错误长度、非零 flags/reserved、未注册 BO_CREATE。3B–3E 扩展时还须验证：32 位 compat 布局、非零所有 reserved、错 handle/跨 file handle、`ops_ptr` 无效、`count=0/65`、乘法与加法溢出、低 64KiB/越过 4GiB、未对齐、重叠 MAP、越界 BO offset、W 无 R、乱序 syncobj、超限 pending job、设备热拔后 ioctl。失败必须可见且不改变旧映射，不可仅靠 QEMU 不崩溃判断通过。
