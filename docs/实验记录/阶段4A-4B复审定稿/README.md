# 阶段4A–4B复审定稿证据

过程与全部最终结果见[复审记录](../../阶段4A-4B复审记录.md)。该目录沿用已通过的`4ab-review-final-v2`运行产物；只在文档末尾格式修正后重新冻结源码身份，不重复运行已通过且代码未变的完整测试。

本目录的`manifest.json`为最终源码/产物/日志清单。首次快照保留在[复审初次证据](../阶段4A-4B复审/README.md)，其清单和证据字节均未修改。两个manifest记录各自冻结时的实际HEAD/dirty，不能拿历史源码hash要求当前工作区完全相同。

`guest-0/1.log`分别为普通与KASAN/lockdep，`review-performance.json`含6条热页A/B及33条真实内存事件，`performance.json`含972+270迁移样本；旧4A另有216条普通样本。诊断明确跳过性能。`host.log`为71项Python与布局/副本，`qtest.log`为129题，`runtime-host.log`为两组runtime契约，`compat-build.log/no-hmm-build.log`为兼容构建，`run-accel/run-abi1.0/run-legacy.log`为本轮旧链路。

`失败/`保留四份真实失败原文，`hash-seeds.log`保存六种随机种子检查，`qemu-build.log`保存QEMU增量构建。负例、源码审计和真实guest现象分别在报告中说明。固定预算、低VA/单范围/单租期、默认关闭/root等合同不变，不以QEMU时延声称物理GPU性能。
