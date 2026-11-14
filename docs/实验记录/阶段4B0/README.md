# 阶段4B-0真实迁移证据

最终代码已通过双内核完整门禁。结论是继续**受限真迁移**，实验默认关闭；本轮没有提交或推送。实现、问题复盘和带注释的命令见[可行性报告](../../阶段4B0真实迁移可行性报告.md)。

## 最终验收

| 证据 | 内容 |
| --- | --- |
| [guest-0.log](guest-0.log) | 普通内核14项单页测试、3项上游HMM PRIVATE自测、完整旧4A；guest/QEMU退出0 |
| [guest-1.log](guest-1.log) | 独立DEVICE_PRIVATE+HMM+KASAN/lockdep内核，同样14+3及旧4A；诊断模式跳过性能 |
| [qtest.log](qtest.log) | 官方17题100分、阶段1 14题、GPUVM49题、replay35题、维护6题，共121题 |
| [host.log](host.log) | UAPI布局、ABI双副本，以及33+3+3+4共43项Python自测 |
| [deploy-0.log](deploy-0.log)、[deploy-1.log](deploy-1.log) | W=1模块构建、匹配镜像写入后dump/cmp及产物hash |
| [kernel-0.log](kernel-0.log)、[kernel-1.log](kernel-1.log) | 最终增量构建检查；两内核此前已完成独立完整构建 |
| [kernel-0.config](kernel-0.config)、[kernel-1.config](kernel-1.config) | 实际构建配置，不是仅供合并的配置fragment |
| [compat-build.log](compat-build.log) | 无DEVICE_PRIVATE的旧4A内核仍可W=1编译；不是声称旧内核支持真迁移 |
| [gate-summary.log](gate-summary.log) | 完整入口4B0_ALL=PASS |
| [manifest.json](manifest.json) | 当时三仓HEAD/dirty、源码/产物/证据SHA-256；冻结后不倒填新HEAD |

14项覆盖：cap与实际元数据、真实迁入/设备XOR/CPU fault回迁、显式回迁、fd关闭、munmap、三种准备失败、32次复用、full-reset拒绝、进程退出、无fd解绑/重绑、参数/单槽背压、D2H失败SIGBUS、解绑瞬时复制失败重试，以及未触达匿名零页的清零和设备修改往返。每次数据校验覆盖整页及左右guard。

最终零页测试与保守dirty标记一起在两内核重跑；没有声称复现过swap数据丢失，也没有声称全面swap/OOM压力已验证。普通内核日志中的216条性能样本仅是旧4A正确性回归，不是PRIVATE性能结论。QTest的Blocked re-entrant IO是显式错误测试的预期设备框架保护，不能与guest KASAN/lockdep告警混为一谈。

## 真实失败与早期运行

- [01-initial-normal-pass.log](01-initial-normal-pass.log)：最初11项版本，仅作过程记录，不能替代最终14项证据。
- [02-first-build-failure.log](02-first-build-failure.log)：新文件误用另一个C文件局部寄存器宏别名，改公共宏后编译通过。
- [03-self-mmio-assertion-failure.log](03-self-mmio-assertion-failure.log)：框架阻止重入返回DMA_ERROR，初版测试错要求DONE；修正预期并验证后续合法DMA成功。
- [04-debug-mode-gate-failure.log](04-debug-mode-gate-failure.log)：早期13项已过，但旧4A6漏识别新debug后缀，host拒绝；最终模式/计数均正确。
- [05-empty-qtest-filter-failure.log](05-empty-qtest-filter-failure.log)：过滤器选中零题，被固定题数门禁拒绝，随后修正真实graph路径。

资源实测：请求2MiB PRIVATE身份区间，资源分配器按SECTION扩为128MiB；struct page算术估算约2MiB。真正VRAM数据槽只有4KiB，回迁保底也为4KiB，不是多分配128MiB显存。完整SIMT PRIVATE映射、批量/超售/LRU、private fork/COW矩阵、永久总线故障隔离实测仍属于后续。

## 复跑与另存证据

```bash
# host：在软件栈仓库运行，输出独立日志目录；guest使用快照，不写基础镜像。
RUN_DIR="$PWD/gpgpu-accel/build/4b0-next" bash gpgpu-accel/scripts/运行阶段4B0全门禁.sh
# host：只向新目录冻结；已有manifest会被拒绝，避免覆盖历史验收身份。
python3 gpgpu-accel/scripts/保存阶段4B0证据.py \
  gpgpu-accel/build/4b0-next docs/实验记录/阶段4B0复跑
```

本轮最终运行目录为`gpgpu-accel/build/4b0-final`。4A6的旧manifest及当时HEAD保持原样；本轮没有额外重复legacy cdev完整guest，保留上一阶段冻结结果，不把它算作本轮新测。
