# 阶段3复审原始证据

2026-10-29。对应 [3C–3F学习总结](../../../项目总结文档/阶段3C-3F任务总结报告.md)，独立于 [历史3F证据](../阶段3F/README.md)，不覆盖以前的CSV和失败日志。

复审运行使用 `STAGE3_EVIDENCE` 指定本目录。代码尚未提交时，manifest的revision只是基线；source_sha256冻结实际实现，binary_sha256标识实际运行产物。失败日志也单独计算hash，不能拿旧HEAD冒充本轮二进制。

## 验收状态

最终复验通过：普通与KASAN/lockdep guest、旧阶段2guest、性能guest均结果0/QEMU退出0，无内核诊断报告；传输2772条、算子189条。末尾核对发现旧计分16/17仍成功后，修正汇总并单独严格重跑为官方17/17、阶段1为14/14、GPUVM49/49。原计分现场保留，不把这次组合验证写成从未失败的单次运行。host12项解析/准备单测、布局/副本及runtime sanitizer通过。中间失败不混入最终性能样本。

| 文件 | 用途 |
|---|---|
| [stage3f-guest.log](stage3f-guest.log) | 新代码普通内核全链路，包含暂停调度配额、EMFILE、CPU接管、解绑与跨卸载fd |
| [stage3f-debug-guest.log](stage3f-debug-guest.log) | KASAN/lockdep真实guest，验证同一组生命周期边界 |
| [stage2-guest.log](stage2-guest.log) | 默认设备ABI1.0旧cdev完整回归 |
| [stage3f-qtest.log](stage3f-qtest.log) | camp17、阶段1的14、GPUVM49项回归 |
| [gpgpu-gpuvm.log](gpgpu-gpuvm.log) | 设备GPUVM逐项QTest |
| [QTest逐题](QTest逐题/) | 严格重跑的官方/阶段1逐题stdout/stderr与计数，保留原始断言 |
| [review-host-sanitizers-native.log](review-host-sanitizers-native.log) | 无设备runtime完成单测，宿主ASan/UBSan/LSan |
| [review-host-check.log](review-host-check.log) | 两份布局、ABI头副本与7+3+2共12个host解析/准备脚本单测 |
| [review-scoring-check.log](review-scoring-check.log) | SIGPIPE机制复现、两种计分target缺失子测试必须失败的负向验证 |
| [stage3f-perf-guest.log](stage3f-perf-guest.log) | 三轮性能原始串口 |
| [传输原始样本.csv](传输原始样本.csv) | 2772条内容校验后的传输样本 |
| [算子原始样本.csv](算子原始样本.csv) | 189条CPU reference算子样本 |
| [性能摘要.md](性能摘要.md) | 本轮median/P95/P99、CPU时间与额外copy；非历史数据 |
| [manifest.json](manifest.json) | 源码/二进制/日志hash、模块vermagic、配置与环境 |
| [build.config](build.config)、[build-gpgpu-debug.config](build-gpgpu-debug.config) | 实际普通与诊断内核配置 |

## 失败现场

| 日志 | 事实与边界 |
|---|---|
| [review-before-kasan.log](失败日志/review-before-kasan.log) | 原实现：仅剩sync_file后查询触发scheduler名称回调UAF；程序标记成功不能盖住KASAN |
| [review-after-fence.log](失败日志/review-after-fence.log) | 中间修复每job新fence context导致依赖积累；不是原实现的故障经历 |
| [review-inline-lock-before.log](失败日志/review-inline-lock-before.log) | 中间修复独立锁仍借用模块lockdep key，卸载后查询触发WARNING/Oops |
| [review-budget-deadline-before.log](失败日志/review-budget-deadline-before.log) | 调试开销下128次提交跨过首job1秒deadline；配额测试混入时间假设 |
| [review-host-sanitizers.log](失败日志/review-host-sanitizers.log) | 受限环境ptrace使LSan无法运行；已另在原生环境执行，不误称内存缺陷 |
| [review-qtest-scoring-before.log](失败日志/review-qtest-scoring-before.log) | 旧目标16/17却退出成功；已修正完整消费管道、逐题留证与非满分失败 |

本目录同时收集构建目录仍存留的3C/3E真实失败与历史3F失败；未存留的日志不虚构补写。大型ko、内核和镜像只记录hash，不加入Git。

## 解释边界

成功标准是guest结果0、正确标记、无BUG/WARNING/KASAN/lockdep、QEMU退出0同时满足。32位DMA mask不等于32位用户compat；cache ownership顺序测试不等于真实非一致性硬件验证；driver unbind不等于物理surprise removal。

性能矩阵与历史3F保持同一规则，但宿主负载可能不同，不把跨轮差值全部归因于本次某一优化。direct复用开关才是本轮同组机制比较；runtime与legacy有不同内存路径。并发计数差含其他worker，不能逐样本相加当设备总数。

后续中文注释轮次：29个C/头文件新增四百余行函数契约、成员/地址含义、锁与引用、错误回收及测试意图说明，非注释代码token与修改前完全一致。本目录继续冻结当时的源码/产物hash，不因注释更新而刷新历史manifest；当前源码文本hash或重编后二进制hash不同是预期现象。该轮仅重跑构建、host/runtime单测及17/14/49项QTest，没有重新执行完整guest压力/性能；记录见GPU-guide会话日志。
