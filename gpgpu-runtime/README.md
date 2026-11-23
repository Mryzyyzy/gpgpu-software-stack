# GPGPU Runtime（默认 accel）

当前 accel runtime 的文件分工、主路径调用树和 guest 调试见[《当前 GPGPU UMD 架构与函数调用详解》](../docs/01-学习指南/02-阶段3及之后/09-GPGPU-UMD架构与函数调用详解.md)。

5P新增`gpgpuStorageAlloc/Free/Map/Unmap`，存储不全量占GPUVA，view可用于原Memcpy/Launch；需要驱动VRAM_STORAGE能力。普通GPUVA窗口仍2GiB，managed仍1MiB。使用与生命周期见[显存协议](../docs/02-接口协议/06-gpgpu-vram-v1.md)。

默认使用 `/dev/accel/accel0` 的正式 GPUVA UAPI，需要研究线 ABI1.1。
不向应用暴露 ring、doorbell、页表根或 DMA 地址。`TRANSPORT=legacy` 显式构建旧 `/dev/gpgpu0`
路径，**不会在 accel 打开失败时自动降级**。设计和调试见 [3E实现记录](../docs/03-实现与复审/阶段3-DRM与GPUVM/03-阶段3E实现记录.md)。

阶段 2 原版的实现和调用树见[阶段 2 UMD 架构与函数调用详解](../docs/01-学习指南/01-阶段2-KMD与UMD/14-阶段2-UMD架构与函数调用详解.md)，手册中的行号对应提交 `9146f2a`。

## API

- `gpgpuOpen/Close`：打开设备、协商 UAPI 并管理 runtime mutex；
- `gpgpuGetInfo` 返回打开时协商得到的 ABI、设备 capability 和 VRAM 容量，accel 的 `queue_entries` 为 0。
- `gpgpuMalloc/Free`：管理当前 file 私有 BO handle；
- `gpgpuMemcpyH2D/D2H`：返回可等待的异步 job；
- `gpgpuLaunchKernel`：提交 RV32 kernel、64B args BO 和地址参数绑定；
- `gpgpuWait/DeviceSynchronize`：等待精确的 sync_file，并收尾全部待完成 D2H CPU copy；
- `gpgpuReset`：仅 legacy 请求设备 reset；accel 返回 DEVICE_LOST，需 Close/Open。

`gpgpu_arg_binding` 使用 `buffer + offset`，accel runtime 将它重定位为当前 file 的 GPUVA。
`gpgpuLaunchKernel()` 同步 COPY 最新参数到独立 SYSTEM BO，再重定位地址槽，实际计算仍异步。
`gpgpuLaunchValues()` 直接从 CPU 值准备参数，可通过 `gpgpuSetLaunchCache()` 复用已完成的参数页，默认容量为 0。
KMD 页表只映射授权 BO，设备检查每次访存的 R/W/X 权限。Malloc/Free 同步等待 MAP/UNMAP 完成，4A-6 的可选 L2 COW 作用于 managed 临时根。

同一 `gpgpu_device` 可供多个提交线程使用；但 `gpgpuClose()` 是所有持有该 device 或其 buffer
的线程都结束后的最终操作，不能与其他 runtime API 并发调用。

每个操作独占staging/args和sync_file，允许逆序Wait。H2D返回前已拍下输入；D2H目标内存须
存活到Wait/Synchronize返回。Synchronize逐个执行CPU收尾，不消费各job的缓存终态；最多
1024个未消费条目，应用应逐项Wait。临时BO峰值另受KMD映射/内存限额约束。

## 构建与验收

九个测试的目的、执行流程、通过条件和运行命令见 [GPGPU runtime 测试逐项详解](../docs/01-学习指南/02-阶段3及之后/22-GPGPU-runtime测试逐项详解.md)。

```sh
# 默认accel：使用Buildroot交叉工具链构建，不能直接在宿主上运行guest程序。
make -C /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-runtime \
  CC=/home/yzy/work/gpgpu/buildroot-2025.02/output/host/bin/x86_64-buildroot-linux-gnu-gcc

# 正式GPUVA：部署独立3E镜像，不改阶段2基础镜像。
PHASE=3e bash /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/部署阶段3A镜像.sh
# 正式GPUVA：自动启动三设备guest并验收；必须显式启用研究线。
python3 /home/yzy/work/gpgpu/gpgpu-software-stack/gpgpu-accel/scripts/运行阶段3B验收.py --phase 3e --gpuvm

# 旧阶段2：部署脚本已显式选择TRANSPORT=legacy，不影响旧cdev回归。
bash /home/yzy/work/gpgpu/gpgpu-software-stack/scripts/部署阶段2A测试模块.sh
```

在 guest 内：

```sh
# 3E镜像中：由modprobe加载DRM依赖及新accel驱动，不可与旧gpgpu.ko同时加载。
modprobe gpgpu_accel

# 验证GPUVA runtime的三个算子、尾部、并发args与D2H收尾。
/usr/bin/gpgpu-stage3e-smoke
# 选择另一块设备；每次open都有独立GPUVA。
GPGPU_DEVICE=/dev/accel/accel1 /usr/bin/gpgpu-stage3e-smoke
```

## 4A managed API

`gpgpuManagedAlloc/Free`在1MiB低地址匿名arena内按页分配/回收；`gpgpuManagedRegister/Unregister`登记已有低地址范围，原mmap仍归应用。两种模式互斥。4A模式数据映射SYSTEM，不永久pin；4B允许真实PRIVATE backing，见下节。CPU VA就是kernel使用的GPUVA，普通BO分配在高半GPUVA避免冲突。

`gpgpuLaunchManaged(dev, &info, args, prefetch_pages, &job)`只使用info的kernel、offset、grid/block/max_cycles；info.args与address_arg_mask必须清零。args是8个主机u64值，数据地址槽填managed CPU指针，runtime生成独占小端快照。prefetch_pages只允许1/4/16，下一次真实fault时尝试邻页，不表示提前完成迁移。提交成功后用原`gpgpuWait`等待，再读取CPU数据；任务执行期间应用不得并发改写相关CPU数据。

每设备最多一个managed任务，满时BUSY；一个任务授权一个范围，arena内可容纳多个数组。范围最多1MiB，RV32只接受低于2GiB的匿名私有普通页。legacy/缺capability时明确拒绝；本接口不声称cudaMallocManaged全功能。

```c
/* CPU初始化managed数组，p数值可直接放入kernel的指针参数槽。 */
void *p;
gpgpu_status status = gpgpuManagedAlloc(dev, 4096, &p);
if (status == GPGPU_STATUS_OK) {
    ((unsigned *)p)[0] = 41;
    /* code是已经上传的RV32 kernel BO；此例约定它对args[0]指向的数加1。 */
    uint64_t args[8] = {(uintptr_t)p};
    gpgpu_launch_info info = {.kernel = code, .grid = {1,1,1}, .block = {1,1,1}};
    gpgpu_job job;
    status = gpgpuLaunchManaged(dev, &info, args, 1, &job);
    if (status == GPGPU_STATUS_OK) status = gpgpuWait(dev, job, UINT64_MAX);
    /* 只有status为OK才读取GPU结果；Free先同步并注销授权，再归还自有CPU映射。 */
    gpgpuManagedFree(dev, p);
}
```

真实三算子与非幂等性能测试在[managed测试](tests/gpgpu-managed-test.c)，完整设计和原始证据入口在[4A-6/7记录](../docs/03-实现与复审/阶段4-统一内存/05-阶段4A6-4A7实现记录.md)。


## 4B：显式PRIVATE预取与按需迁入

`gpgpuManagedQuery/Prefetch`查询预算/实际复制量、按1/4/16页窗口迁入或回迁。`gpgpuLaunchManagedPrivate`与原managed共用SUBMIT/sync_file，只增加尝试PRIVATE的标志；已驻留PRIVATE通过真实VRAM PTE访问，容量不足保留SYSTEM。都需要实验能力/权限，旧legacy明确拒绝；CPU读取仍须Wait成功。

预取先同步本device任务，输入必须属于已分配子块或Register范围。PRIVATE为尽力策略，返回成功不保证所有页最终驻留；结果中保留窗口部分成功。单范围1MiB、低于2GiB和单managed租期限制不变，16MiB明确拒绝；固定VRAM池另保留等量回迁RAM，不宣称净RAM节省。

源码中`launch_managed`共用提交，`migration_snapshot`区分累计复制/当前驻留；测试`private/demand`复用三算子CPU reference，`migration-perf`执行972+270条普通内核样本。详细示例、源码顺序和真实失败见[4B-5/6记录](../docs/03-实现与复审/阶段4-统一内存/09-阶段4B5-4B6实现记录.md)。


## LOST与清理合同（4A–4B复审）

device已LOST时，ManagedAlloc/Register/Query/Prefetch/Launch拒绝新工作，有效参数的分配请求因LOST被拒绝时，输出为NULL。空任务表不能证明内核未接受过任务；DeviceSynchronize在没有更具体的缓存任务错误时返回DEVICE_LOST，既有TIMEOUT等仍保留。ManagedFree不会将无法同步的块重新出借；Unregister/Close继续尝试撤销授权和归还资源。

权限、跨mm、越界与缺能力的EPERM/EXDEV/ERANGE/EOPNOTSUPP归为INVALID，不能据此声称设备丢失；该枚举不提供细分errno ABI。根因、主机契约测试及真实PRIVATE测试见[复审记录](../docs/03-实现与复审/阶段4-统一内存/10-阶段4A-4B复审记录.md)。


## 5B-5/6：CPU值参数与任务前准备

`gpgpuLaunchValues()`只接8个CPU标量，info中的args/args_size/args_offset必须为空。
地址仍用address_arg_mask及本device的BO+offset重定位；独占SYSTEM参数快照直到原fence终态。
它减少旧算子路径重复COPY，但不替代可能读取GPU已写参数BO的`gpgpuLaunchKernel()`。
`gpgpuGetRuntimeProfile()`返回累计被内核接受的VM_BIND/COPY/COMPUTE数及COPY字节，不等于已完成次数。

`gpgpuLaunchManagedStart()`需要新PREFETCH_ON_START能力，显式ManagedRegister整个≤64页低地址范围。
普通ManagedAlloc会登记整1MiB，超过新准备上限；不能只Alloc小块便假设登记范围也变小。
SYSTEM/PRIVATE仅选驻留策略，新flag不永久pin；Wait后才读取结果，跨任务重新验证。
准备失败、完成fd导出失败等仍沿原LOST/Close合同，不因参数策略额外“自动恢复”。
本轮实现位于正式accel runtime，旧legacy没有自动降级。契约和带注释操作见
[准备/参数合同](../docs/02-接口协议/07-gpgpu-prefetch-start-v1.md)、[真实问题与调试](../docs/03-实现与复审/阶段5-算子与模型/09-阶段5B5-5B6实现记录.md)。


共用头的新LaunchValues/LaunchManagedStart/GetRuntimeProfile在legacy也提供可链接符号，但明确返回INVALID。
`gpgpu-legacy-extension-test`只检查这个后端契约；它不充当真实旧cdev的GPU功能测试。

### VM_BIND接受后的错误与LOST

同步MAP/UNMAP也经过异步scheduler/fence。ioctl准入前的ENOMEM/ENOSPC没有接受任务，保留原状态并返回NO_MEMORY；ioctl成功后出现错误fence、终态超时或完成fd导出失败，则保留本次错误并把runtime置为LOST。下一次调用拒绝，必须Close/Open重建；不能通过模型逻辑Reset复用可能不可信的映射。有限Wait到期但任务仍在途则继续保活job/fd/临时BO，不当作终态释放。

回归：[8项真实bind_one边界](tests/gpgpu-bind-failure-test.c)、[真实guest的模型错误/恢复](../gpgpu-llm/tests/gpgpu-llm-recovery.c)，问题定位见[5B-7/8记录](../docs/03-实现与复审/阶段5-算子与模型/10-阶段5B7-5B8实现记录.md)。
