# 阶段4B-5/6正式证据索引

2026-11-14完成。索引与失败日志在正式冻结前写入。此前交付审查快照完整保留在`gpgpu-accel/build/4b56-delivery-snapshot`，不覆写其中manifest；正式清单还核对一键脚本自动生成UAPI/legacy构建日志。完整设计、中文注释阅读路线和实际问题见[实现记录](../../阶段4B5-4B6实现记录.md)。

| 文件 | 能证明什么 |
| --- | --- |
| [manifest.json](manifest.json) | 冻结时三个仓库HEAD/dirty、193份源码hash、24项产物hash及原始证据hash；不是提交后的HEAD |
| [all.log](all.log) | 4B56两种内核门禁、性能汇总与最终ALL=PASS |
| [guest-0.log](guest-0.log) | 普通内核，两种PRIVATE三算子、7项PRIVATE生命周期、972+270性能、旧4B/4A完整验收及QEMU exit0 |
| [guest-1.log](guest-1.log) | 实际KASAN/lockdep配置；新旧正确性通过，无性能样本冒充普通结果 |
| [performance.json](performance.json) | 1242条原始样本、3轮分组median/p95；含额外矩阵、吞吐分子及适用边界 |
| [qtest.log](qtest.log) | 官方17、自有14、GPUVM49、replay35、maintenance6、access8，全129题 |
| [host.log](host.log) | 39+3+3+4+8=57项Python日志/部署/性能自测及C布局/ABI副本检查 |
| [runtime-host.log](runtime-host.log) | 完成等待/导出失败，以及SYSTEM预取方向、arena空洞、部分成功、查询/缺能力契约；mock不冒称真实MM |
| [run-accel.log](run-accel.log)、[run-abi1.0.log](run-abi1.0.log)、[run-legacy.log](run-legacy.log) | 本轮实际重跑旧accel ABI1.1/1.0及cdev，全部QEMU exit0 |
| [kernel-0.config](kernel-0.config)、[kernel-1.config](kernel-1.config) | 真实使用的DEVICE_PRIVATE/HMM配置与诊断开关，不只是配置片段 |
| [deploy-0.log](deploy-0.log)、[deploy-1.log](deploy-1.log)、[compat-build.log](compat-build.log) | 新normal/debug模块、镜像及无DEVICE_PRIVATE兼容模块构建 |
| [header-sync.log](header-sync.log) | Linux安装源更新及实际headers_install，归一guard后与UAPI正本一致 |
| [失败目录](失败) | 四次实际失败原始串口，不通过重写/裁掉失败来制造成功记录 |

产物镜像和模块不纳入Git，清单记录它们的路径/大小/hash。使用本轮独立build/4b56-accepted和rootfs-stage4b56{,-debug}，历史4B0/B12/B34镜像与manifest保留。新增软件仍未commit/push。

```bash
# host：重新跑进一个新的目录，并保存最终全门禁输出。
cd /home/yzy/work/gpgpu/gpgpu-software-stack
mkdir -p /tmp/gpgpu-4b56-new
RUN_DIR=/tmp/gpgpu-4b56-new bash gpgpu-accel/scripts/运行阶段4B56全门禁.sh \
  > /tmp/gpgpu-4b56-new/all.log 2>&1
# host：冻结到新位置；现有manifest拒绝覆盖，不能把本轮HEAD倒填历史清单。
python3 -B gpgpu-accel/scripts/保存阶段4B56证据.py \
  /tmp/gpgpu-4b56-new /tmp/gpgpu-4b56-new-evidence
```

实验默认关闭/root；低于2GiB、4KiB匿名页、1MiB范围、单managed租期，标准64页池。8MiB默认池另留同量回迁RAM，不宣称净省主存；QEMU性能不代表真实PCIe/GPU带宽，受控故障不等于全局OOM或物理热拔证明。
