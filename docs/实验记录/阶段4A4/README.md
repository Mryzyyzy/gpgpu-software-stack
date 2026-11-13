# 4A-4验收证据

日期：2026-11-13。设计、真实问题及复现命令见[实现记录](../../阶段4A4缺页闭环实现记录.md)。本目录仅保存少量合并日志和最终串口；不复制镜像/模块/编译产物。

| 文件 | 内容/结论 |
| --- | --- |
| `guest-abi12.log` | 最终模块，ABI1.2、四MSI-X；新21项、569条fault received/repaired、stale/fatal不增、pin/map归零；旧主动11项/reset/unbind/四次算子、模块重载，guest/QEMU退出0 |
| `guest-compat-abi11.log` | 同一最终镜像关闭replay、三设备ABI1.1；正式GPUVM/PRIME/计算/scheduler及重载验收，guest/QEMU退出0 |
| `guest-compat-abi10.log` | 同一最终镜像使用默认三设备ABI1.0；BO/PRIME、引用/解绑及重载，guest/QEMU退出0 |
| `qtest-camp-stage1.log` | 原官方17项与自有14项的逐题原始TAP，按原文件名分节合并；17/17、14/14 |
| `qtest-gpuvm.log`、`qtest-replay.log` | 本轮实际重跑49/49、35/35，未修改原字节/换行 |
| `build-hmm.log`、`build-nohmm.log` | 最终源码在HMM开/关两份内核输出目录W=1编译成功，无编译warning/error；外部MO均位于驱动build/内 |
| `host-check.log` | UAPI布局、ABI双副本一致性；19个runner+3个perf parser+4个setup/MO路径自测，共26项 |
| `deploy.log` | 最终部署成功，模块/镜像/内核SHA256；所有写入项逐字节导出比较 |
| `deploy-before-build-path-fix.log` | 本轮中间真实部署失败，退出1；相对MO误落内核目录导致同名模块选择错误，不计入成功验收 |
| `manifest.json` | 实际仓库HEAD与dirty状态、源码/hash、最终产物/hash、配置要点及证据/hash；不修改历史阶段manifest |

最终1MiB双向DEMAND COPY分别修复256页，约257.491/256.410ms；含周边检查的两次复合计时569.443ms。这是单轮正确性/预算样本，不是吞吐基准或性能提升结论。poll-only期间缺页IRQ累计557→557，数据与逐页修复断言均通过。

最终镜像使用外部 `gpgpu-accel/build/4a4-module/gpgpu_accel.ko`，不是旧intree模块；部署先提供依赖，再用显式外部模块替换并重做depmod。相对BUILD_DIR错误修正前的旧镜像通过结果不计入本目录最终三份串口。相关旧运行仍留在忽略的build目录供排查。

QTest使用未改动的QEMU设备源码，HEAD为6372678；其35项包含非幂等执行状态恢复、mailbox身份、IRQ mask/PBA和超时。Linux本轮正式自动恢复入口只限同步COPY，不能把这些设备测试说成Linux通用userptr kernel验收。

当前HMM内核配置没有USERFAULTFD、KASAN、PROVE_LOCKING；相关潜在死锁来自源码复查，未作运行复现。新路径的专用诊断压力仍属4A-5，禁止借历史3F证据替代。原始日志中的固件/网络/文件系统提示保留，不为了“全绿”重写串口。
