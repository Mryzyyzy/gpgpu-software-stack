# BAR2 RAM-backed 评估结论

最后更新：2026-09-21

## 结论

阶段 1A **不切换** BAR2 为 RAM-backed，继续使用当前的 IO-backed BAR2。
本结论已记录为 `03-decisions.md` 中的 D011。它不是认为 RAM-backed 没有价值，
而是当前正确性和可解释性优先于尚未测量的吞吐收益。

## 当前实现

BAR2 由 `memory_region_init_io()` 建立，真正的显存字节数组是
`GPGPUState.vram_ptr`。客户机访问 BAR2 时进入 `gpgpu_vram_read()` 或
`gpgpu_vram_write()`：

- 支持 1、2、4、8 字节的小端序访问；
- 检查 `addr + size` 的溢出和 VRAM 边界；
- 越界时不修改显存，设置 `GPGPU_ERR_VRAM_FAULT`、全局 error 和 error IRQ；
- 内置解释器、DMA 路径和 BAR2 MMIO 共用同一份 `vram_ptr`。

这使阶段 0 的 BAR2 QTest 和阶段 1 的 kernel/DMA 都有清晰且一致的可观察语义。

## RAM-backed 候选方案

候选实现是以 `memory_region_init_ram()` 取代 `memory_region_init_io()`，再用
`memory_region_get_ram_ptr()` 取得后端指针。这样客户机顺序访问 BAR2 时可少走
一次设备回调，未来大块 tensor 上传时可能更快。

但它会改变以下行为：

| 项目 | IO-backed 当前语义 | RAM-backed 需要补做的工作 |
|---|---|---|
| 越界 fault | 回调中明确设置设备错误与 IRQ | 不再逐次进入回调，需定义等价 fault 路径 |
| 内存所有权 | `g_malloc0()`/`g_free()` 由设备管理 | 交由 `MemoryRegion` 管理，避免重复释放 |
| reset | 直接 `memset(vram_ptr)` | 验证 RAM 区清零和可见性 |
| migration | 当前未迁移 VRAM 状态 | 验证 RAM dirty tracking、保存/恢复和版本兼容 |
| 性能收益 | 尚未测量 | 对 64 MiB、512 MiB 顺序读写建立可复现实验 |

## 已完成的判断与后续门槛

本轮已通过当前 IO-backed 路径的阶段 1 QTest 与阶段 0 回归，因而没有用一个
未完成 migration 设计的性能改造替换稳定功能。这里**没有声称已经测得性能提升或
下降**，因为尚未建立可信的 guest 驱动 mmap/tensor 基准。

在阶段 2 前可开一个独立实验分支切换 RAM-backed BAR2；只有同时满足以下条件才
允许合入主线：

1. camp 官方 GPGPU 17 项和阶段 1 自有测试全部不回退；
2. 越界访问有明确、可测试的替代错误语义；
3. reset 和 migration 行为有自动化测试；
4. 64 MiB、512 MiB 读写基准显示可重复且值得承担复杂度的收益。
