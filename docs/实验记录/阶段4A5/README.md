# 4A-5验收证据

实施与验收：2026-11-13至14。设计、代码路线、实际问题与命令见[实现记录](../../阶段4A5并发撤销实现记录.md)。不复制镜像、ko或内核产物入Git，只记录hash。

| 记录 | 内容 |
| --- | --- |
| `首次普通-SRCU等待环.log` | 初版新20项已通过，旧主动路径unbind卡住，无总成功/RESULT，host超时拒绝 |
| `首次诊断-lockdep与SRCU等待环.log` | 实际lockdep循环：lease→GFP_KERNEL回收→MMU notifier→lease；另有旧主动收尾SRCU等待环，非成功验收 |
| `最终普通.log` | 最终普通HMM：20项竞争+21项缺页+11项主动镜像，旧reset/unbind、四次算子与模块重载；guest/QEMU退出0 |
| `最终诊断.log` | 同一套完整行为门禁，独立HMM+KASAN/lockdep内核；检查真实kasan_report/lock_acquire符号，无BUG/WARNING/KASAN/锁循环，guest/QEMU退出0 |
| `兼容ABI1.1.log` | 最终普通镜像关闭replay，旧主动11项/reset/unbind及三次算子，guest/QEMU退出0 |
| `兼容ABI1.0.log` | 最终模块默认三设备BO/PRIME、引用/解绑/重载回归，guest/QEMU退出0 |
| `QTest-官方与阶段1.log` | 本轮官方17项+自有14项逐题TAP，按文件名分节合并 |
| `QTest-GPUVM.log`、`QTest-replay.log` | 本轮49/49及35/35；设备源码和官方测题未改 |
| `编译-普通.log`、`编译-诊断.log`、`编译-无HMM.log` | 三份KDIR外部模块W=1成功，无编译warning/error |
| `主机自测.log` | UAPI布局/设备头双副本一致；27个runner、3个性能parser、4个setup/MO测试，共34项 |
| `部署-普通.log`、`部署-诊断.log` | 独立镜像、依赖、显式外部模块替换、debugfs导出逐字节cmp与SHA256 |
| `诊断内核构建.log` | 独立 `build-gpgpu-4a5-debug` 完整内核/模块构建，保留正常与历史3F配置 |
| `manifest.json` | 实际HEAD/dirty、最终源码、产物、配置要点与证据hash；不倒填历史manifest |

每套新20项包含queued空根重基、pin/PTE/RESUME窗口、真实madvise/mprotect/munmap/fork、前缀不重做、注销、非阻塞callback契约探针、旧token、DMA/ACK失败、timeout/reset、保留fd的mm退出、SIGKILL、四进程各8轮storm及在途unbind/rebind。资源断言检查实际pin/map/worker归零；数据由真实设备COPY产生。

非阻塞探针只调用同一个真实callback，不调用未导出的MM core接口，不声称已重现真实OOM/rmap完整流程。注入DMA map准备失败与ACK不可信测试的是驱动回滚/停止顺序，不是制造物理IOMMU故障。driver unbind不等于PCIe surprise removal。

普通和诊断rootfs都使用外部4a5模块目录的ko，部署后重新导出核对；不是将旧树内模块的存在误当新模块已部署。完成前修正UAPI注释后再次W=1编译，三份ko与已验收版本逐字节hash相同，因此不把同样的功能重复运行当额外覆盖。

首次失败日志只对应初版现场，不与最终源码/产物hash混为一个通过版本。原始串口换行与失败堆栈保持不变，未删除告警以制造“全绿”。本轮未重做性能A/B，KASAN耗时不用于吞吐结论。
