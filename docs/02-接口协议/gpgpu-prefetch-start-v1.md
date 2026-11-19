# 提交前PTE准备与性能观测契约

[返回分类索引](README.md) · [返回文档总目录](../README.md)

本契约对应5B-5/6，先冻结接口和门禁，再运行真实guest；不改旧5B34资产、参考结果或证据。

小目录：[准备](#准备) · [失效与失败](#失效与失败) · [参数策略](#参数策略) · [实验](#实验)

## 准备

新增accel能力bit13 `GPGPU_ACCEL_CAP_PREFETCH_ON_START`，只在replay/HMM可用时返回。
原96B SUBMIT增加flag bit4 `GPGPU_SUBMIT_PREFETCH_ON_START`；须同时设置MANAGED，
由已有userptr_handle明确指定整个登记范围，不使用非零reserved表达范围。
授权仍为低于2GiB、匿名私有、4KiB页、一个范围/一个在途租期；新准备最多64页，
大于256KiB返回E2BIG。runtime使用显式ManagedRegister登记小范围，普通ManagedAlloc
会登记整1MiB，因此不能拿它绕过新上限。

准备发生在scheduler确认依赖成功之后、安装任务私有根并发布COMPUTE之前。
每页复用同一HMM/read_retry/remote GUP/DMA map或PRIVATE普通引用提交点；不伪造
设备fault记录、不增加fault_received，不调用另一个同引擎job等待自己。
PRIVATE控制驻留，PREFETCH_4/16控制真实fault后的邻页；新flag不重新解释这些位。
准备预算2000ms，逐页/重试检查，竞争mmap写锁时trylock有限重试；这不是MM阻塞的
硬实时保证。不扩大原COMPUTE/repair/scheduler watchdog，所有准备成本计入任务端到端。

## 失效与失败

未发布根的失效与run_job共用ring_lock裁决started转换。尚未发布时取消并清私有PTE，
先证明硬件不可达再unmap/unpin；已运行仍走原QUIESCE、INSTALL_ROOT ACK及恢复路径。
准备中失效可使完成fence报ECANCELED/ESTALE；不继续使用旧页，也不伪称准备成功。
准备失败仍由job终态统一释放已准备页；实际硬件访问已发生而ACK不可信时沿原fatal/reset。
每任务结束撤销根并释放pin/PRIVATE引用，跨任务重新HMM；页驻留不等于下一任务PTE有效。

新debugfs累计量：start_prepare_jobs/pages/ns/errors；原fault_received只统计真实设备缺页。
peak_userptr_pins仍使用真实短pin高水位。ns来自内核单调时钟。页表pt_build_ns包含普通
VM batch的元数据clone/填表及失败收尾；sync_objects/ns记录完整保守同步集合及准备成本，
queue_ns为发布至实际run，run_ns为原硬件完成路径计时。它们不是纯宿主数值循环耗时。

## 参数策略

旧LaunchKernel必须复制可能被GPU改写的args BO，保持原语义。新增LaunchValues仅用于
调用者持有的8个CPU标量：返回前拍入独占64B SYSTEM BO，BO指针槽由runtime重定位。
两条路径共用SUBMIT、sync_file导出、LOST隔离及终态释放。算子session默认保留旧策略，
只有空闲时显式切换direct；未减少任何权重、GPU数学、访问对象或dma_resv依赖。

模型剖析默认关闭，固定26×20累计桶，0..23为层、24为embedding、25为head/greedy。
submit包括参数准备与ioctl，wait包括原fence/收尾，观察器开销单列且计入总时延。
LM head仍计算完整151936词表；CPU选行/打包和文本解码明确归属CPU。

## 实验

冻结清单：gpgpu-llm/config/qwen-performance-managed-v2.json。完整24层mixed模型，
相同Hello输入、8步、snapshot/direct/direct/snapshot/snapshot/direct交错，至少每边三轮。
Create/首次H2D与warm推理分别记录，完整logits和GPU token逐步核对同一冻结CPU参考。
报告原始CSV/JSON、median/p95、负结果及实际宿主/QEMU/TCG/guest/线程身份，不承诺倍率。

真实片段为layer0 q_proj前48个输出、完整896个K元素，输入来自Hello embedding后的
真实input RMSNorm。M=2时两行相同输入，权重在同任务内再次访问；A两页、W42页、C一页，
共45个数据页，另加正式包要求的独立栈页，登记范围共46页。独立CPU生成输出和资产来源（原tensor offset/hash、片段SHA、revision）。
SYSTEM demand、PRIVATE demand、PRIVATE驻留预取、PTE准备及跨任务重复分别核对数据。
冷模式至少16个真实fault，准备模式计算fault下降至少50%；记录准备页数、迁移、回迁、
pin和总时间。另测M=1与M=2权重重复访问、mprotect/munmap/reset/退出等生命周期，正常与
真实KASAN/lockdep内核分开。没有真实fault或PRIVATE PTE时不能报告通过。

首轮夹具遗漏正式QMAT包必需栈，contract在执行前拒绝（fast=0/fault=0）。保留v1锁及失败，v2仅补一页栈，原M/N/K、阈值、64页上限和所有watchdog未改。


诊断gate6用于首张准备PTE后的失效竞争，没人放行时耗尽原2秒准备预算并失败；
最后一页也检查deadline，单页范围不会漏检。新增失败测试要求取消/准备超时任务
fast/fallback均为零；此前500ms自动放行导致的一轮诊断窗口失真作为失败保留。

片段primary行按模式取迁移差分及重试；peak_pin为probe以来实验整体高水位。
MANAGED_FINAL额外包含输入/权重CPU核对及关闭的生命周期成本；mode1含第二任务，
明确打印jobs=2，不把它和一次计算的elapsed混成同一性能样本。
