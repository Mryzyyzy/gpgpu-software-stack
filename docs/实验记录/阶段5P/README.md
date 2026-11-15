# 阶段5P冻结证据

日期：2026-11-15。最终主门禁目录`gpgpu-accel/build/5p-final-v3`，`final-gate-v3.log`为实际`5P_ALL=PASS`。证据按原始字节保存，串口含CRLF；不要为Markdown空白检查改写日志。

`manifest.json`记录164份代码/脚本、8项实际产物、19份正式日志的SHA-256及三个仓库验收时HEAD/dirty。本次尚未commit，历史HEAD不倒填。后续文档增加结果不改变冻结的代码身份。

| 文件 | 内容 |
| --- | --- |
| device-1/2/3.log | 各轮64MiB/1/8/16GiB容量、RSS/Swap/读零/reset/动态位图/清零与负例 |
| guest-64M/1G/8G/16G.log | 真正固件/Linux分配的大BAR、容量查询、COPY、RV32加一、重绑与跨file复用零化 |
| guest-debug.log | 实际KASAN+lockdep内核的8GiB同一套测试，无告警、正常关机 |
| guest-zero-failure.log | 第二段清零失败，未发布storage、LOST后Close/Open并重新成功分配 |
| guest-unbind.log | 持有storage/view解绑后不能继续访问已撤BAR，Close完成 |
| guest-old-private.log | 旧ABI1.2/64MiB、PRIVATE生命周期及private/demand算子 |
| guest-high-private.log | ABI1.3/8GiB，PRIVATE池offset=0x1fffc0000，采样/CPU回迁/算子通过 |
| qtest.log | 官方17/17=100分；自有14/49/35/6/8，总129项通过 |
| host.log、runtime.log | 原71项Python及布局/ABI副本、新56B布局/副本、runtime两组契约 |
| deploy*.log、nohmm-build.log、legacy-build.log | 普通/诊断/无HMM W=1模块、runtime legacy构建与镜像身份 |

补充文件由`supplemental.json`单独记录，不修改主manifest：

- `guest-8g.log`：首次insmod缺DRM依赖而失败，后续runner显式modprobe解决。
- `guest-legacy-private.log`：debugfs未挂载导致control不存在；后续自动挂载。
- `guest-zero-fail.log`：测试误期待IO，实际原runtime合同为DEVICE_LOST；修正测试并补LOST状态收尾。
- `guest-old-cdev.log`：使用原`linux-7.2/build`内核与`rootfs-stage2-baseline.ext2`，默认ABI1.0/64MiB，原cdev BO/DMA/COMPUTE和smoke的timeout/reset恢复真实通过。未改旧镜像。
- `device-extra.log`：256/512MiB、2/4GiB的补充设备容量与负例通过。
- `final-gate-v3.log`：最终统一脚本退出通过标记。

早期构建头文件错误和QTest沙箱socket问题已在[实现记录](../../阶段5P实现记录.md)解释；部分早期构建输出被后续工作日志覆盖，不伪称有完整原始失败日志。QTest的最终通过由获准创建本地socket后运行的正式记录证明。

本阶段证明容量、稀疏驻留、协议和引用安全；不代表Qwen、fast-kernel、64位GPUVA、在线热扩容或宿主全局OOM恢复已经实现。
