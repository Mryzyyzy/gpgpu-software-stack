# 阶段5A-7/8冻结证据

日期2026-11-16。三仓库父HEAD/dirty、源码/产物/原始日志身份见[manifest](manifest.json)；以后commit不倒填旧快照。

- [17步真实总门禁](steps.json)，每步退出码均0，无skip通过。[QTest](qtest.log)为原129项，官方17题源码未改。
- [普通fast](tiny-fast.log)、[普通builtin](tiny-builtin.log)、[实际KASAN/lockdep fast](tiny-debug.log)：每guest 1/2/4层、27个case、1152个tensor、9轮greedy/72个token。fast各5499命中/fallback0，builtin全链路；退出资源归零。
- 三个模型都比较完整prefill与5次单token decode，检查输入/权重变化、真实显存耗尽后的部分初始化回收、模型poison/reset、大数有限权重产生非有限logits时禁止发布token。明确未把tap中止称作硬件fault。
- [原算子设备/恢复](ops-device.log)、[原host](ops-host.log)、[runtime](runtime.log)、[布局/脚本](old-host.log)。
- [旧契约/算子真实guest](old-ops.log)、[默认设备的旧cdev/UMD](legacy.log)、[生命周期/故障注入](lifecycle.log)及[诊断生命周期](lifecycle-debug.log)。
- [性能报告](性能报告.md)、[27条模型+72条算子A/B](performance.json)。普通/诊断独立，未测字段null，tiny不冒充真实Qwen吞吐。
- [链接依赖失败](link-first-failure.log)、[runner拼接错误](runner-first-failure.log)是本轮真实失败原文；host-final补充CLI/语法门禁。
- 构建镜像/模块/随机权重/golden二进制只保存hash，资产可用固定seed工具重建；原始串口保留CRLF，旧5A1/5A23/5A4/5A56证据不改。

详见[契约](../../gpgpu-tiny-v1.md)、[实现与调试记录](../../阶段5A7-5A8实现记录.md)。5A完成不代表5B真实Qwen已运行，Vortex按用户要求跳过。
