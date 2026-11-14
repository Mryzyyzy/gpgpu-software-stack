# 阶段4B-1/2真实迁移验收证据

最终代码在普通与实际DEVICE_PRIVATE+HMM+KASAN/lockdep内核各通过26项；完整入口`4B12_ALL=PASS`。实验默认关闭，本轮未commit/push。设计、锁与引用、真实问题及带注释的手工命令见[实现记录](../../阶段4B1-4B2实现记录.md)。

## 最终日志

| 文件 | 证明什么 |
| --- | --- |
| [guest-0.log](guest-0.log) | 普通26项、旧单页14/HMM3/完整4A，guest及QEMU均0 |
| [guest-1.log](guest-1.log) | 实际KASAN/lockdep内核，同样完整门禁；性能模式正确诊断跳过 |
| [host.log](host.log) | 布局/ABI副本及36+3+3+4共46项主机自测 |
| [qtest.log](qtest.log) | 官方17题100分、阶段1 14、GPUVM49、replay35、维护6，共121题 |
| [deploy-0.log](deploy-0.log)、[deploy-1.log](deploy-1.log) | 匹配内核模块W=1、独立镜像部署dump/cmp和产物hash |
| [compat-build.log](compat-build.log) | 无DEVICE_PRIVATE的旧内核仍可W=1构建，不冒称该内核支持迁移 |
| [kernel-0.config](kernel-0.config)、[kernel-1.config](kernel-1.config) | 复用4B0已完整构建的两实际内核，非仅配置fragment |
| [gate-summary.log](gate-summary.log) | 最终完整入口两模式通过及总PASS |
| [manifest.json](manifest.json) | 当时三仓HEAD/dirty、源码/产物/原始日志SHA-256，冻结不倒填新HEAD |

最终运行目录为`gpgpu-accel/build/4b12-final-pfn`。26项包含8页唯一代次及幂等、实际设备写/CPU回迁、批量回迁、五种部分失败、未触达/共享零页、只读/权限跨VMA、真实FOLL_PIN、旧代次、owner通知/真实HMM COPY、fork前后COW、同VA不同mm、CPU并发32轮、2048页与普通BO硬预算、CPU跨页非对齐写、close、正常unbind、无效字段/输出/错误mm、真实D2H错误和mremap旧VA复用。

## 真实失败与验证演进

- [01-copy-page-build-failure.log](01-copy-page-build-failure.log)：辅助函数与x86架构copy_page重名，按本模块前缀改名。
- [02-mapcount-build-failure.log](02-mapcount-build-failure.log)：本地内核提供folio_mapcount，旧page_mapcount未声明，改用实际API。
- [03-mremap-identity-failure.log](03-mremap-identity-failure.log)：新增第26题要求旧VA复用时ESTALE，旧实现未正确拒绝。guest失败但QEMU退出0，host不能只检查进程退出码。
- [04-pre-identity-25-case-pass.log](04-pre-identity-25-case-pass.log)：旧25题版本通过的过程记录，说明“现有测试全绿”不代表新增地址身份场景已覆盖；不能代替最终26题。

修复把XOR、INSPECT与幂等驻留判断移到实际PTE/PFN事实，临时隔离后原样finalize；没有放宽断言或禁用mremap。第26题同时要求旧VA的新RAM被pin时EBUSY，INSPECT准确区分新RAM和移动后的PRIVATE页。最终两内核重新全门禁通过。

## 边界和复跑

固定8MiB VRAM及同量应急RAM保留有成本，128MiB PFN身份区间/约2MiB struct page不代表额外128MiB显存。COPY/BAD_DMA是模型中的真实设备路径，不是物理IOMMU故障证据。普通日志216性能样本只作旧4A完整性回归。PRIVATE GPU PTE、SIMT直接计算、按需迁入、LRU/超售/runtime、完整swap/OOM及永久物理故障压力尚未完成。

```bash
# host：在软件栈根目录运行，写入新的RUN_DIR，VM使用快照。
RUN_DIR="$PWD/gpgpu-accel/build/4b12-next" bash gpgpu-accel/scripts/运行阶段4B12全门禁.sh
# host：只冻结到新目录；已有manifest被拒绝，不覆盖本轮或旧4B0证据。
python3 gpgpu-accel/scripts/保存阶段4B12证据.py \
  gpgpu-accel/build/4b12-next docs/实验记录/阶段4B12复跑
```

本轮没有额外重复legacy cdev完整guest；历史阶段证据保持原样，不能把旧结果算作本轮新测。仓库不提交ko、镜像和Python编译缓存，manifest产物路径仅用于核验本地当时构建。
