# 阶段5A-1冻结证据

日期：2026-11-15。代码基线为QEMU a626f56、软件栈b436bb9、GPU-guide 481af94加本轮dirty；不倒填未来提交身份。manifest只记录本次改动的代码/配置和实际产物，不改旧5P清单。

- `guest.log`：普通8GiB，9个真实SUBMIT/完成用例，合法包42、7个负例、普通程序42。
- `guest-debug.log`：实际KASAN/lockdep内核的同一九项，无告警、正常关机。
- `guest-no-cap.log`：关闭包能力，新查询拒绝，探针明确UNSUPPORTED。
- `probe-16g.log`：16GiB实际容量/配额，builtin=1、fast=0。
- `ops.log`：C布局/边界、独立字节生成、数据/预算格式及副本检查；`ops-device.log`另含真实QEMU只读信息和后端拒绝。
- `qtest.log`：原17/14/49/35/6/8=129项通过，官方100分。
- `old-host.log`、`runtime.log`、`legacy-build.log`：原host/布局、副本、runtime两组和legacy构建。
- `deploy*.log`、`nohmm-build.log`、`qemu-build.log`：实际模块/设备构建及部署身份。
- `first-property-build-failure.log`：首次错误使用四参数DEFINE_PROP_STRING；本树宏只有三个参数，已修复并保存原文。

本阶段完成契约与最小builtin登记样例，不代表GEMM/RV32F数学库、fast、低精度数值路径或Qwen已实现。冻结日志保持原始CRLF字节，不为格式检查改写。

协议与源码入口见[计算包ABI](../../gpgpu-kernel-abi-v1.md)、[实现记录](../../阶段5A1实现记录.md)。
