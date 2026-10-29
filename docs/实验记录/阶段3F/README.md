# 阶段3F原始证据

运行日期2026-10-29。由 `gpgpu-accel/scripts/运行阶段3F完整验收.sh` 生成/刷新数据；设计和真实问题见 [3F实现记录](../../阶段3F实现记录.md)。大型二进制不入Git，manifest提供hash和配置。

| 文件 | 说明 |
|---|---|
| [stage3f-guest.log](stage3f-guest.log) | 普通内核3B/3C/3E/3F，生命周期、配额、热拔、trace与2轮8进程压力 |
| [stage3f-debug-guest.log](stage3f-debug-guest.log) | 真正启动7.2.0-gpgpu-debug的KASAN/lockdep同组测试 |
| [stage2-guest.log](stage2-guest.log) | 默认设备ABI1.0、旧cdev驱动/UMD完整回归 |
| [gpgpu-gpuvm.log](gpgpu-gpuvm.log) | 自有GPUVM QTest49项，包括新增TLB计数 |
| [stage3f-qtest.log](stage3f-qtest.log) | 官方17/17、阶段1为14/14、GPUVM49/49的宿主回归输出 |
| [stage3f-perf-guest.log](stage3f-perf-guest.log) | 普通内核、单设备、3轮direct复用开关/两种runtime/算子原始串口 |
| [传输原始样本.csv](传输原始样本.csv) | 2772个往返样本，每条校验全部字节，并保存checksum与设备计数差 |
| [算子原始样本.csv](算子原始样本.csv) | 189个算子端到端样本，包含CPU reference |
| [性能摘要.md](性能摘要.md) | nearest-rank median/P95/P99、CPU时间、吞吐和额外copy字节 |
| [manifest.json](manifest.json) | 提交基线、代码/测试/脚本hash、内核/模块/镜像hash、运行配置 |
| [build.config](build.config) | 普通内核实际配置 |
| [build-gpgpu-debug.config](build-gpgpu-debug.config) | KASAN/PROVE_LOCKING等真实调试配置 |

传输矩阵：direct复用0/1各3轮；单进程4个尺寸，多进程2/4/8各64 KiB；accel/legacy各3轮4个尺寸。每轮每worker预热3次、计21次。两种runtime统一256 KiB有界分块；direct使用预绑定对象。日志中的phase3P表示性能套件，不是新增项目阶段。

并发设备计数差不是worker专属，不能把所有样本差值相加当设备总数；legacy组未采集accel debugfs的计数，CSV中0表示未采集，不表示没有IRQ/页表操作。TCG数据只用于分析软件协议，不代表真实PCIe带宽或显卡性能。

阶段3故障测试都跑在快照，full reset/解绑不影响用户工作VM。成功要求guest标记+结果0、无KASAN/lockdep/BUG/WARNING、QEMU exit=0。本轮保留下来的 [失败日志](失败日志/) 单独归档，不混进最终成功样本；fairness的失败断言及调用顺序根因见实现记录，未宣称所有中间尝试都保有完整镜像。
