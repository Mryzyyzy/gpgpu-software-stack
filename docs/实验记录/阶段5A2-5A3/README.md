# 5A-2／5A-3冻结证据

源代码/产物/原始日志身份见[manifest](manifest.json)。32份代码配置、16项构建产物、20份日志/反汇编。

- [新增门禁](ops.log)：57组设备场景，其中整数一组含15个独立实际执行输入，共71个叶用例；工具链/契约/字节检查另计。
- [原129项QTest](qtest.log)：官方17/17，旧自有14/49/35/6/8全部通过。
- [普通fast guest](guest-fast.log)、[普通builtin guest](guest-builtin.log)、[实际KASAN/lockdep fast guest](guest-debug.log)：3个算子和数学程序经原runtime/fence完成；fast命中3/fallback1。
- [原9项契约](guest-contract.log)：在独立5A23新镜像回归，未覆写冻结5A1镜像。
- [NaN宿主断言](device-v1-failure.log)、[错误PTE测试](device-v2-failure.log)、[时钟暂停测试](device-v3-failure.log)、[沙箱0/17汇总](qtest-sandbox-summary.log)：失败原文不删除；后两类属于测试环境/构造问题。
- [普通部署](deploy.log)、[诊断部署](deploy-debug.log)、[QEMU构建](qemu-build.log)、[原host门禁](old-host.log)、[runtime门禁](runtime.log)。
- [工具链](toolchain.txt)、[栈报告](math-stack.su)、[数学反汇编](math.dis)、[vector反汇编](vector-add.dis)、[GEMM反汇编](gemm.dis)。

串口日志按原始字节保存，保留CRLF。HEAD为本次测试父提交、源码dirty SHA为实际工作身份，不在以后commit时倒填。生命周期注释后的最终二进制重新跑完整新增门禁与fast guest；builtin/诊断/旧129项的功能代码相同。

QTest时延包含协议往返；计数是本次有界执行的观察值，不能视为实际GPU吞吐或完整模型性能报告。完整问题解释和操作步骤见[实现记录](../../阶段5A2-5A3实现记录.md)。
