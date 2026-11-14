# 4A-6/7最终验收证据

验收日期：2026-11-14。最终来源为 `gpgpu-accel/build/4a7-accepted`，总入口明确打印 `4A7_ALL=PASS`。不把第一次分配失败或早期通过当成最终版本。

## 小目录

- [验收范围](#验收范围)
- [性能A/B结论](#性能ab结论)
- [文件与复现](#文件与复现)

## 验收范围

| 证据 | 实际结果 |
| --- | --- |
| guest-0.log | 普通HMM：managed三算子+外部Register、17项异步生命周期、216条性能；随后完整20/21/11项旧缺页/竞争/主动路径及算子回归 |
| guest-1.log | 独立HMM+KASAN/PROVE_LOCKING内核：同样正确性断言，17项及完整旧链路；无本轮BUG/WARNING/KASAN/lockdep告警，性能明确跳过 |
| qtest.log | 官方17/17、100/100；阶段1 14/14；GPUVM49/49；replay35/35，共115 |
| accel-abi1.1.log | 最终模块、ABI1.1，完整3F：BO/PRIME/调度/GPUVM、fd耗尽、独立fence、32位DMA mask、多进程、解绑/重载 |
| accel-abi1.0.log | 最终模块、默认设备ABI1.0，BO/PRIME兼容；不错误声明managed能力 |
| legacy.log | 原gpgpu cdev完整阶段2及显式legacy runtime回归 |
| host.log/runtime-host.log | UAPI布局、ABI双副本、30个runner+3个旧性能+3个新性能+4个setup自测，runtime完成单测；不是GPU功能替代 |
| build-*.log | 普通HMM、诊断HMM和无HMM三份外部模块W=1编译成功 |

所有实际guest/QEMU退出码均为0。设备ABI1.2 caps=0x3ff、驱动accel_caps=0x7f有真实QUERY输出。旧设备版本不声明驱动bit5/6。两份实际内核配置摘录与完整配置hash记录在归档中。

`01-first-alloc-failure.log`是本轮真实首次失败：THP关闭使MADV_NOHUGEPAGE返回EINVAL，旧runtime误拒绝低地址分配。`02-initial-managed-pass.log`是修复后早期版本，尚不含最终17项生命周期，不能冒充最终证据。其余源码审计发现的问题没有伪造首次崩溃栈，说明见[实现记录](../../阶段4A6-4A7实现记录.md)。

## 性能A/B结论

216样本 = 2种COW × 3种窗口 × 6种访问模式 × 3轮 × cold/跨job warm。每个样本都核对两遍非幂等RMW、未触页guard和终态pin/map归零。数字来自最终普通内核，单位ms；3轮样本的nearest-rank p95即最大值，不是大样本尾延迟保证。

| cold样本 | window | fault中位数 | HMM中位数 | wall median / p95 | 本样本页表累计分配中位数 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 全根，顺序256页 | 1 | 256 | 256 | 39.802 / 40.505 | 64KiB |
| 全根，顺序256页 | 4 | 64 | 256 | 20.058 / 20.649 | 64KiB |
| 全根，顺序256页 | 16 | 16 | 256 | 14.853 / 15.660 | 64KiB |
| COW，顺序256页 | 16 | 16 | 256 | 15.202 / 15.380 | 56KiB |
| 全根，随机26页 | 1 | 26 | 26 | 7.434 / 7.519 | 64KiB |
| 全根，随机26页 | 16 | 26 | 131 | 9.267 / 10.156 | 64KiB |

有限补页对顺序访问降低fault/控制往返；随机访问会浪费HMM/DMA工作，API默认由调用者显式选择窗口。COW每任务少8KiB物理表分配，但端到端耗时没有稳定收益，因此保持 `userptr_l2_cow=N` 默认全根基线。该开关仍保留用于学习和复验，不删除负结果。

warm区分：同租期两遍RMW，单页模式总fault等于唯一触页数；跨job warm不保留pin，仍重新HMM。16MiB明确超过当前1MiB范围配额，测试要求拒绝。所有迁移字节为0，4B migration/LRU/防抖未实现。cpu_ns仅测试进程CPU时间，不能替代后台worker/宿主QEMU完整CPU成本；peak_pins是设备自probe以来峰值，并非每case峰值。

## 文件与复现

- `performance.json`保存216条原始行及72组median/p95；parser拒绝重复/缺失/负字段/COW组不匹配。
- `manifest.json`记录当时三仓库HEAD/dirty、源码/文档hash、模块/内核/镜像/测试产物hash和证据hash。验收时未commit/push，不用后来HEAD倒填历史。
- 日志中的build路径是实际运行路径；固化内容以本目录hash为准。基础rootfs和历史4A3/4A4/4A5镜像没有被新部署覆盖。

```bash
# host：重新生成独立镜像并执行全门禁，结果保留在新的RUN_DIR。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
RUN_DIR="$PWD/gpgpu-accel/build/4a7-reproduce" bash gpgpu-accel/scripts/运行阶段4A7回归.sh
# host：写入新的证据目录；已有manifest的目录会被拒绝，不能覆盖本次证据。
python3 -B gpgpu-accel/scripts/保存阶段4A6证据.py \
  gpgpu-accel/build/4a7-reproduce docs/实验记录/阶段4A6复验
```
