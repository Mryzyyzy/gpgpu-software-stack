# 阶段5A-5/6冻结证据

2026-11-16。父HEAD与dirty源码身份、产物/证据hash见[manifest](manifest.json)。以后commit不倒填本次HEAD；旧5P/5A1/5A23/5A4证据不变。

- [host](host.log)：67,212 codec检查、固定字节/RNE/非法资产和tile/生命期规划。
- [设备](ops-device.log)：新120数值、14拒绝、4非幂等恢复、16生命周期测试；旧5A23/5A4也通过。原[129题](qtest.log)单列。
- [普通fast](guest-fast.log)、[普通builtin](guest-builtin.log)、[实际KASAN/lockdep fast](guest-debug.log)：各30fixture、2三重尾块、72个三轮bench样本。fast各命中467、fallback0；退出存活资源归零。
- [64MiB大权重](guest-large.log)：W=67,141,636B、645 dispatch，VRAM工作区峰值155,648B；没有把完整权重展开为FP32设备副本。
- [217条原始JSON及汇总](benchmark.json)：普通/诊断分组，不把缺测时间补0，不丢较慢轮次。
- [旧guest](guest-old.log)、[原host布局/脚本](old-host.log)、[runtime](runtime.log)、[legacy构建](legacy-build.log)。
- [编译宏冲突](build-first-failure.log)、[oracle大数精度问题](oracle-first-failure.log)、[沙箱启动失败](qtest-sandbox.log)保留失败原文，成功日志单独存放。
- 普通/诊断部署和QEMU构建日志、五个新算子反汇编/静态栈报告均在同目录。二进制只存hash。

详见[实现、调试与负结果](../../阶段5A5-5A6实现记录.md)和[契约](../../gpgpu-stream-v1.md)。这是算子与有界执行门禁，未声称tiny transformer/真实Qwen已运行。
