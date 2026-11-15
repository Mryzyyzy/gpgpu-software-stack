# 阶段4A–4B整阶段复审证据

日期：2026-11-15。过程、设计与最终验收结果见[复审记录](../../阶段4A-4B复审记录.md)。本目录保存本轮新增证据，不修改各阶段历史manifest、HEAD或原始日志。

## 阅读顺序

1. `失败/`：LOST真实断言、同名头文件编译错误、旧负例随机顺序失败，以及探索产物缺新增trace被拒收。它们来自不同检查层，不混写为三次驱动崩溃。
2. `guest-1.log`：实际HMM+KASAN/lockdep guest，明确跳过性能采样。
3. `guest-0.log`：普通内核功能、trace、972+270旧样本及6条新增热页A/B；QEMU须正常退出。
4. `review-performance.json`：热页工作量/时延与完整内存事件；`performance.json`保留原迁移性能矩阵。
5. `host.log`、`runtime-host.log`、`qtest.log`：71项Python、布局/副本、runtime两组契约及129题设备回归。
6. `compat-build.log`、`no-hmm-build.log`：无DEVICE_PRIVATE与无HMM的实际兼容模块构建。
7. `run-accel.log`、`run-abi1.0.log`、`run-legacy.log`：本轮真实启动的旧accel ABI1.1/1.0与legacy cdev。
8. `manifest.json`：冻结时真实Git HEAD/dirty、源码hash、独立构建产物/镜像hash及本目录证据hash。

最终RUN_DIR为`gpgpu-accel/build/4ab-review-final-v2`。它的模块/镜像保留在各自子目录；collector拒绝覆盖已有manifest，完整门禁拒绝复用已运行目录。清单不会把未提交改动伪装成一个新commit，也不会倒填历史HEAD。

`hash-seeds.log`保存六种hash seed复验，`qemu-build.log`保存本轮QEMU增量构建输出；它们不替代正式完整门禁。

trace事件只有授权VA和逻辑身份，无PFN、DMA地址或页表根。phase7 STOP依实际QUIESCE触发，不要求每轮功能样本一定出现；1/2/3/4/5/6/8实际观察与顺序由解析器检查。三轮p95取最大样本，不做统计显著性或实体GPU带宽推断。
