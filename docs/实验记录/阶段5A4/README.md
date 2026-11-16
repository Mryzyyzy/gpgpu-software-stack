# 阶段5A-4冻结证据

收尾日期2026-11-16。源码父提交/dirty快照、34份代码配置、29项产物和36份日志/反汇编身份见[manifest](manifest.json)。以后commit不倒填本次HEAD。

- [host门禁](host.log)、[设备门禁](ops-device.log)：新增65次数值、18坏输入、7恢复和DIVU/REMU四输入，共94个叶输入；旧5A23单列通过，不混入新计数。
- [原129题](qtest.log)、[原host/布局](old-host.log)、[runtime](runtime.log)、[legacy构建](legacy-build.log)。
- [普通fast](guest-fast.log)、[普通builtin](guest-builtin.log)、[真实KASAN/lockdep fast](guest-debug.log)：14fixture、真实别名/共享权重/显式attention链，fast命中21、fallback0。
- [旧9契约与3基础算子/数学](guest-old.log)、[退出存活量归零](guest-resources.log)。
- [页末测试KeyError](device-first-failure.log)、[头搜索路径失败](host-first-failure.log)、[stdio声明失败](host-second-failure.log)、[沙箱0/17汇总](qtest-sandbox.log)：失败原文和成功结果分开。
- [普通部署](deploy.log)、[诊断部署](deploy-debug.log)、[QEMU构建](qemu-build.log)；每个算子的`.dis`和`.su`分别保存最终反汇编和静态栈。

二进制只保存hash、不放进Git；串口保留原始CRLF。旧5P/5A1/5A23日志与manifest不改。当前是连续FP32基线，不是量化/online attention/完整Qwen，也没有把QTest时延当模型吞吐。

详细实现/问题/操作入口见[实现记录](../../阶段5A4实现记录.md)。
