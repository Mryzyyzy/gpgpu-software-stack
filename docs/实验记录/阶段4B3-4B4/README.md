# 阶段4B-3/4原始验收证据

最终代码普通/实际HMM+DEVICE_PRIVATE+KASAN/lockdep各18项与三次模块重载通过，完整入口`4B34_ALL=PASS`。实验默认关闭；本轮未commit/push。设计、锁/引用、真实失败及带注释的命令见[实现记录](../../阶段4B3-4B4实现记录.md)。

## 最终门禁

| 文件 | 内容 |
| --- | --- |
| [guest-0.log](guest-0.log) | 普通18项/三次重载、旧批量26/单页14/HMM3/完整4A，guest/QEMU均0 |
| [guest-1.log](guest-1.log) | 实际KASAN/lockdep内核同样完整门禁，诊断正确跳过旧性能样本 |
| [qtest.log](qtest.log) | 官方17题100分、阶段1 14、GPUVM49、replay35、维护6、访问8，共129题 |
| [host.log](host.log) | 布局/ABI副本，39+3+3+4共49项主机自测 |
| [deploy-0.log](deploy-0.log)、[deploy-1.log](deploy-1.log) | 当前模块W=1、独立镜像写入后dump/cmp和hash |
| [compat-build.log](compat-build.log) | 未启用DEVICE_PRIVATE的旧内核仍可W=1构建 |
| [kernel-0.config](kernel-0.config)、[kernel-1.config](kernel-1.config) | 复用4B0真实完整构建的两内核实际配置 |
| [gate-summary.log](gate-summary.log) | 两模式及最终总PASS |
| [manifest.json](manifest.json) | 当时三仓HEAD/dirty、源码/产物/原始日志SHA-256，冻结后不倒填新HEAD |

最终RUN_DIR为`gpgpu-accel/build/4b34-accepted`。18项覆盖设备采样非迁移热度、冷热淘汰、扫描上限/真实GPU SYSTEM COPY、四倍配额、严格ENOSPC、1/4/16×map/copy/commit失败、防抖、禁止目标分配时保底、真实D2H错误/SIGBUS、确定CPU fault与reset/unbind、跨file、SIGKILL、持续失败隔离/新minor/模块保活/最后VMA和四进程反复超配额。

日志中的`4B34_PRESSURE`记录256页/64配额、90%/50%水位、驻留48/淘汰208、H2D1048576/D2H851968字节；`4B34_BOUNCE`记录4页防抖开/关额外H2D0/16384。它们是实际复制量与数据正确性证据，不是物理带宽或完整端到端性能矩阵。216样本仅旧4A回归。

## 首次失败

- [01-access-reset-failure.log](01-access-reset-failure.log)：新访问QTest前7题通过，全局RESET仍读到0x18；补全局维护/位图清理后8题通过。
- [02-quarantine-minor-failure.log](02-quarantine-minor-failure.log)：前16项通过，新设备注册minor1，但测试硬编码accel0导致ENOENT。动态发现当前单设备节点后继续通过隔离和最终清理。
- [03-window-result-reuse-failure.log](03-window-result-reuse-failure.log)：可选提交失败窗口释放的槽被后续窗口复用，末尾旧指针污染逐页结果；修复为窗口结束值快照后全部失败矩阵通过。

失败日志对应当时版本，最终manifest固定的是修复后源码/产物；不把首次日志改成全绿。不声称出现过日志未证明的内核UAF或数据损坏。

## 复跑与边界

```bash
# host：在软件栈根目录，使用新的独立日志目录和快照镜像。
RUN_DIR="$PWD/gpgpu-accel/build/4b34-next" bash gpgpu-accel/scripts/运行阶段4B34全门禁.sh
# host：冻结到新的目录；已有manifest会拒绝覆盖，保留原始验收身份。
python3 gpgpu-accel/scripts/保存阶段4B34证据.py \
  gpgpu-accel/build/4b34-next docs/实验记录/阶段4B34复跑
```

标准策略门禁为64页小池，正常候选默认8MiB，仍预留同量VRAM/应急RAM。OOM测试为驱动分配边界故意失败；DMA为真实设备模型错误注入，不是物理IOMMU/热拔或全局OOM killer压力。PRIVATE GPU PTE、GPU按需迁入、正式runtime/三算子和完整性能矩阵仍在4B-5/6。旧manifest不改，本轮没有额外重复legacy cdev完整guest，不把旧结果算作新测。模块、镜像和编译缓存不纳入源码仓库。
