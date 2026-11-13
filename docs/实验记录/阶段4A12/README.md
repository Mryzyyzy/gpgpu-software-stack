# 阶段4A-1/2与4A-3最终组合验收证据

日期：2026-10-30。交付范围和真实问题见[实现记录](../../阶段4A1-4A3实现记录.md)。本目录保存本轮最终源码的设备、HMM guest和旧驱动回归组合证据；驱动此前独立实现过程另见[阶段4A3](../阶段4A3/README.md)，历史证据不覆盖。

- `final-qtests.log`及`QTest逐题/`：官方17/17、阶段1自有14/14、GPUVM49/49、新恢复35/35，共115项。官方camp测试源码未修改。新增自身MMIO DMA用例中“Blocked re-entrant IO”是预期保护生效，不是guest内核告警。
- `final-userptr-guest.log`、`final-userptr-run.log`：补齐最终中文注释、重编模块、重新部署后，11项userptr及reset/unbind两组、三次三算子smoke通过；guest/QEMU均0。
- `final-legacy-guest.log`、`final-legacy-run.log`：最终QEMU的旧cdev配套镜像回归，guest/QEMU均0。
- `final-host-check.log`：UAPI布局、v2/v3 ABI副本、9个guest日志解析、3个性能解析、2个配置工具测试。
- `final-kernel-prepare.log`、`final-hmm-modules.log`、`final-hmm-off.log`、`final-deploy.log`与`kernel.config`：独立HMM内核、模块和部署；普通内核配置未覆盖。
- `失败现场/`：实际FCSR位序失败、旧自有NV错误断言、预算测试误用XOR以及历史baseline镜像提前关机缺少RESULT；均独立保存原文。修复前未实际复现的静态风险只在实现记录中说明，不伪造失败日志。

`manifest.json`记录基线commit与dirty源码/产物hash、各日志hash和完成边界。不提交 `.ko`、QEMU二进制、测试裸二进制或rootfs；镜像用snapshot验收。设备测试是手工补页恢复，Linux测试是主动HMM镜像，两者不等于4A-4自动fault worker。当前普通HMM配置未启用KASAN/lockdep，本目录不是4A-5诊断压力或4B迁移验收。

阶段4A3旧manifest保留当时的源码/产物hash；主agent之后补过中文注释和构建脚本集成检查，当前源码hash以本目录为准，并重新构建/部署/运行。不要把历史hash不再匹配解释成新的功能失败。
