# 4A3最小主动镜像证据

最终13组真实guest、3次普通算子smoke、HMM开启/关闭两套W=1、布局/头一致性与14项host Python单测通过。范围与复盘见[实现记录](../../阶段4A3最小镜像实现记录.md)。

`final-guest.log`为未经格式化的原始串口；`final-run.log`包含同一串口和runner最终guest/QEMU结果。失败日志独立保留。`manifest.json`记录内核/模块/测试/镜像/QEMU产物以及驱动源码hash，不提交这些二进制。部署日志记录的是覆盖测试程序前镜像hash，最终实际验收镜像hash以manifest为准。

`fail-ioctl-number-excerpt.md`明确只是首次对话诊断摘录：首次完整log已被后续构建复用，不当成完整原文。两个sandbox失败发生在guest启动前。NOHUGEPAGE与debugfs失败是实际guest测试预期问题，均保留失败场景和修复边界。

当前没有4A-4自动补页/恢复或4B迁移证据；没有本轮KASAN/lockdep验收。源码未commit。原始设备QTest由主agent另行汇总，不混入此目录通过数。

后续主agent补齐中文注释、内核准备脚本集成检查并重新构建/部署/验收；本目录manifest冻结本次独立实现时的真实快照，不倒填新hash。当前源码与最终设备/guest组合证据见[阶段4A12](../阶段4A12/README.md)。
