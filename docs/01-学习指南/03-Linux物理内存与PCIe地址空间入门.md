# Linux 物理内存与 PCIe 地址空间入门

[返回分类索引](README.md) · [返回文档总目录](../README.md)

> 目标：看懂 `/proc/iomem`、`lspci -vv` 和 sysfs 中的地址；分清 RAM、PCIe BAR、配置空间、虚拟地址和 DMA 地址。
>
> 本文使用本项目 Q35 guest 中的自定义 GPGPU（`0000:00:04.0`）举例。地址会随 QEMU 参数、设备数量和 BIOS 分配而变化，因此应以实际命令输出为准。

## 目录

- [1. 先建立一张地址地图](#1-先建立一张地址地图)
- [2. 一台机器中常见的五种地址](#2-一台机器中常见的五种地址)
- [3. 怎样读 `/proc/iomem`](#3-怎样读-prociomem)
- [4. 用当前 GPGPU 输出做一次解读](#4-用当前-gpgpu-输出做一次解读)
- [5. PCIe BAR：把设备能力映射到 CPU 地址](#5-pcie-bar把设备能力映射到-cpu-地址)
- [6. PCI 配置空间与 ECAM](#6-pci-配置空间与-ecam)
- [7. Linux 驱动如何使用这些地址](#7-linux-驱动如何使用这些地址)
- [8. DMA 地址与普通内存](#8-dma-地址与普通内存)
- [9. 常用查看和验证命令](#9-常用查看和验证命令)
- [10. 排错顺序与常见误区](#10-排错顺序与常见误区)

## 1. 先建立一张地址地图

不要把“地址”理解成只有一种东西。程序、CPU、PCIe 设备和内核，各自可能在谈不同的地址空间。

```text
用户程序中的指针（用户虚拟地址）
             |
             | CPU 页表翻译
             v
CPU 物理地址 --------------------> System RAM：普通内存条/虚拟机内存
             |
             +--------------------> PCIe MMIO：设备 BAR，例如 GPGPU 寄存器
             |
             +--------------------> PCI ECAM：PCIe 配置空间访问窗口

设备发起 DMA 时使用的地址（DMA 地址）
             |
             +--------------------> 经 IOMMU 翻译或直接到达 System RAM
```

在本项目中：

```text
CPU 物理地址 0xfea00000  -> GPGPU BAR0 -> 控制寄存器
CPU 物理地址 0xf8000000  -> GPGPU BAR2 -> 64 MiB 模拟 VRAM
CPU 物理地址 0xfeb90000  -> GPGPU BAR4 -> doorbell
```

它们都不是普通 RAM。CPU 对这些地址执行读写时，访问会通过 PCIe 送往 QEMU 中的 GPGPU 设备模型。

## 2. 一台机器中常见的五种地址

| 名称 | 谁在使用 | 示例 | 需要记住的事 |
| --- | --- | --- | --- |
| 用户虚拟地址 | 用户态程序 | C 指针 `buf` | 每个进程看到的地址可相同；不能直接交给设备 DMA。 |
| 内核虚拟地址 | 内核代码、`kzalloc()` 返回值 | `void *cpu_addr` | 内核可用的指针，不等于物理地址。 |
| CPU 物理地址 | CPU 总线、`/proc/iomem` | `0xfea00000` | RAM、BAR、APIC、HPET 都可占用此空间。 |
| DMA 地址 | PCIe 设备 | `dma_addr_t` | 设备实际应使用的地址；有 IOMMU 时可能与 CPU 物理地址不同。 |
| PCI BDF 地址 | PCIe 拓扑 | `0000:00:04.0` | 这是“哪一个设备”，不是内存地址。格式为 `domain:bus:device.function`。 |

还有一种很重要但容易混淆的“PCI 配置空间偏移”：例如 Command 寄存器在配置空间偏移 `0x04`。它是**设备内部配置空间中的偏移**，不是 CPU 物理地址 `0x00000004`。

## 3. 怎样读 `/proc/iomem`

`/proc/iomem` 是 Linux 内核登记的 CPU 物理地址资源树。每行格式如下：

```text
起始物理地址-结束物理地址 : 资源拥有者或资源类型
```

范围大小的计算公式是：

```text
大小 = 结束地址 - 起始地址 + 1
```

例如：

```text
f8000000-fbffffff
```

大小为：`0xfbffffff - 0xf8000000 + 1 = 0x04000000 = 64 MiB`。

### 3.1 看父子关系，而不是只看单行

真实输出通常有缩进；终端复制后缩进有时不明显。逻辑上它是一棵树：

```text
c0000000-febfffff : PCI Bus 0000:00        <- PCI 总线的可分配 MMIO 大窗口
  f8000000-fbffffff : 0000:00:04.0          <- 其中 64 MiB 给了 GPGPU
  fea00000-feafffff : 0000:00:04.0          <- 其中 1 MiB 给了 GPGPU
  feb90000-feb9ffff : 0000:00:04.0          <- 其中 64 KiB 给了 GPGPU
```

父窗口描述的是“PCIe 根总线可分配的地址池”；子项才是已经分给具体设备的 BAR。父窗口很大，不代表其中每一字节都是空闲的。

### 3.2 常见资源类型

| 输出中的名字 | 含义 | 是否可当作普通内存使用 |
| --- | --- | --- |
| `System RAM` | guest 的普通主内存 | 可以，但必须通过内核内存管理或用户态分配器使用。 |
| `Reserved` | BIOS、固件或内核保留区域 | 不可以随意访问。 |
| `PCI Bus 0000:00` | PCIe BAR 可使用的 MMIO 窗口 | 不能当 RAM；其中一部分会分给设备 BAR。 |
| `PCI ECAM` | PCIe 配置空间的 CPU 映射窗口 | 供内核 PCI 子系统访问，驱动通常用 PCI API，不直接碰它。 |
| `IOAPIC` | 中断控制器寄存器 | 内核中断子系统使用。 |
| `HPET` | 高精度定时器寄存器 | 内核时间子系统使用。 |
| `Video ROM`、`System ROM` | 固件 ROM 区域 | 通常只读，不能当 RAM。 |

## 4. 用当前 GPGPU 输出做一次解读

你的 guest 中出现过下面这些关键行：

```text
00100000-7ffdbfff : System RAM
80000000-afffffff : PCI Bus 0000:00
b0000000-bfffffff : PCI ECAM 0000 [bus 00-ff]
c0000000-febfffff : PCI Bus 0000:00
f8000000-fbffffff : 0000:00:04.0
fea00000-feafffff : 0000:00:04.0
feb90000-feb9ffff : 0000:00:04.0
100000000-8ffffffff : PCI Bus 0000:00
```

可以这样理解：

| 范围 | 大小 | 解释 |
| --- | ---: | --- |
| `00100000-7ffdbfff` | 约 2 GiB 减去低端保留区 | guest 的主要普通 RAM。这里由伙伴系统、slab、页缓存等内核机制管理。 |
| `80000000-afffffff` | 768 MiB | 32 位地址范围内的一个 PCI MMIO 窗口。 |
| `b0000000-bfffffff` | 256 MiB | ECAM 窗口，覆盖 bus `00-ff` 的 PCIe 配置空间访问。 |
| `c0000000-febfffff` | 约 1004 MiB | 另一个低于 4 GiB 的 PCI MMIO 窗口；当前 GPGPU 三个 BAR 都在这里。 |
| `100000000-8ffffffff` | 32 GiB | 4 GiB 以上的 64 位 PCI MMIO 窗口，可用于未来更大的 64 位 BAR。 |

GPGPU 的三块资源为：

| `/proc/iomem` 范围 | lspci 中的 BAR | 大小 | 项目用途 |
| --- | --- | ---: | --- |
| `fea00000-feafffff` | Region 0，BAR0 | 1 MiB | 控制寄存器、队列状态、MSI-X table/PBA 等。 |
| `f8000000-fbffffff` | Region 2，BAR2 | 64 MiB | 模拟设备 VRAM，供 BO 和 DMA 使用。 |
| `feb90000-feb9ffff` | Region 4，BAR4 | 64 KiB | 32 位 doorbell，通知设备消费 command ring。 |

注意：BAR 编号由 PCI 配置空间的 BAR 槽位决定，因此会是 BAR0、BAR2、BAR4；中间的 BAR1、BAR3 是 64 位 BAR 的高 32 位部分或未使用槽位，并不表示缺少资源。

## 5. PCIe BAR：把设备能力映射到 CPU 地址

BAR 是 Base Address Register，位于 PCI 配置空间。设备在初始化时声明：“我需要一段 MMIO 地址空间，大小为多少、是否 64 位、是否可预取。”

启动流程大致是：

```text
QEMU GPGPU 设备声明 BAR0/BAR2/BAR4 的大小和属性
             |
             v
Q35 固件/内核 PCI 枚举器分配 CPU 物理地址
             |
             v
BAR 寄存器中写入 fea00000、f8000000、feb90000 等基址
             |
             v
Linux 在 /proc/iomem、lspci、sysfs 中登记这些资源
             |
             v
gpgpu.ko 使用 pcim_iomap_region() 得到内核 MMIO 虚拟地址
```

BAR 的“地址”是 CPU 看到的物理地址起点。例如 BAR0 的基址是 `0xfea00000`，设备寄存器偏移 `0x0100` 的访问地址就是：

```text
CPU 物理访问地址 = BAR0 基址 + 寄存器偏移
                  = 0xfea00000 + 0x0100
                  = 0xfea00100
```

驱动中通常不手工做这个物理地址计算，而是先映射 BAR，再用偏移读写：

```c
/* regs 是 pcim_iomap_region() 返回的内核虚拟地址。 */
value = readl(gdev->regs + GPGPU_REG_GLOBAL_CTRL);
```

### 5.1 为什么 VRAM BAR 是“prefetchable”

`lspci` 中 BAR2 会显示 `(prefetchable)`。这表示 PCIe 设备允许 CPU/桥以较积极的方式预取该区域，通常适合显存或大数据缓冲区。

BAR0 寄存器区域通常是 `(non-prefetchable)`，因为寄存器读取可能有副作用，或者读取结果会随设备状态改变；CPU 不能随便提前多读。

“prefetchable”不等于“它就是 RAM”，也不等于 CPU 可以直接把它当普通 `malloc()` 内存使用。

## 6. PCI 配置空间与 ECAM

PCI 配置空间存放的是设备识别和资源描述信息，例如 Vendor ID、Device ID、Command、BAR、Capability 链。

```text
配置空间偏移 0x00：Vendor ID / Device ID
配置空间偏移 0x04：Command / Status
配置空间偏移 0x10：BAR0
配置空间偏移 0x18：BAR2
配置空间偏移 0x20：BAR4
配置空间偏移 0x34：Capabilities Pointer
```

你的输出中：

```text
b0000000-bfffffff : PCI ECAM 0000 [bus 00-ff]
```

表示 Q35 为 bus `00` 到 `ff` 的配置空间预留了 ECAM CPU 物理窗口。ECAM 的寻址形式可以概念性理解为：

```text
ECAM 地址 = ECAM 基址
          + bus      * 1 MiB
          + device   * 32 KiB
          + function * 4 KiB
          + 配置空间偏移
```

但是日常驱动开发不应该用 `devmem` 去算 ECAM 地址。应使用内核 PCI API，例如 `pci_read_config_dword()`；在 guest shell 中使用 `lspci` 或 `setpci`。这些接口会处理平台差异。

## 7. Linux 驱动如何使用这些地址

在本项目 KMD 的 probe 流程中，地址空间的使用分为三类。

### 7.1 枚举和启用 PCIe 设备

```c
pcim_enable_device(pdev);  /* 启用 PCI 设备资源和 Command.Mem。 */
pci_set_master(pdev);      /* 允许设备作为 Bus Master 发起 DMA。 */
```

这不是重新给 BAR 分配地址。BAR 通常在 PCI 枚举阶段已经被分配；驱动加载时主要是启用对它们的使用权限。

### 7.2 映射 BAR0、BAR2、BAR4

```c
pcim_iomap_region(pdev, GPGPU_PCI_BAR_CTRL, "gpgpu-ctrl");
```

内核将 PCI 物理 BAR 映射成内核虚拟地址。之后驱动只能通过 `readl()`、`writel()` 等 MMIO API 访问，不能把地址当普通指针解引用。

原因是普通指针读写可能被编译器优化、CPU 重排或使用不合适的访问宽度；MMIO API 表达了“这是设备寄存器”的语义。

### 7.3 为设备准备可 DMA 的普通内存

command ring 位于 guest RAM 中，设备通过 DMA 读取 descriptor。驱动应保存：

```text
CPU 虚拟地址：驱动填写 descriptor 时使用
DMA 地址：写给 GPGPU queue base 寄存器，设备读取 ring 时使用
```

这正是 `dma_alloc_coherent()` 返回 `void *cpu_addr` 和 `dma_addr_t dma_handle` 两个值的原因。

## 8. DMA 地址与普通内存

### 8.1 为什么不能直接把 `kzalloc()` 指针交给设备

`kzalloc()` 返回的是**内核虚拟地址**，例如 `0xffff...`。PCIe 设备看不懂这个地址；它只能在 DMA 地址空间中发起读写。

即使你通过 `virt_to_phys()` 得到了物理地址，也不应把它作为通用 DMA 方案：

- 系统可能启用 IOMMU，DMA 地址不再等于 CPU 物理地址；
- 内存可能不是适合设备访问的连续 DMA 区域；
- CPU cache 和设备 DMA 的可见性需要同步；
- 高端内存、加密内存和平台 DMA 掩码都可能带来限制。

因此，驱动应使用 DMA API。

### 8.2 本项目的两种 DMA 内存模式

| 场景 | 推荐 API | 原因 |
| --- | --- | --- |
| command ring，CPU 和设备会反复共同访问 | `dma_alloc_coherent()` | 内核保证 CPU 与设备看到一致的数据，适合描述符队列。 |
| 用户缓冲区的大块单次 H2D/D2H | `pin_user_pages_fast()` + `dma_map_sgtable()` | 用户页可能不连续，用 scatter-gather 描述多页，避免额外大拷贝。 |

对于 coherent ring，提交顺序仍然重要：先写完整 descriptor，再执行合适的内存屏障，最后写 BAR4 doorbell。否则设备可能先看到 doorbell、却看到一个尚未写完整的 descriptor。

### 8.3 CPU 访问 VRAM 与设备 DMA 不是同一条路径

本项目的 BAR2 是 QEMU 中以 RAM-backed 形式实现的模拟 VRAM：

```text
CPU 调试路径：用户态 mmap BAR2 或内核 ioremap -> CPU 读写 BAR2
设备搬运路径：descriptor DMA -> QEMU GPGPU 模型读写 guest RAM 与 VRAM
```

在真实独立显卡上，显存通常在显卡板卡上。CPU 通过 PCIe BAR 窗口访问它，GPU 则通过自己的显存控制器访问它；二者性能和一致性规则都与普通 System RAM 不同。

## 9. 常用查看和验证命令

以下命令在 Buildroot guest 中执行。

```sh
# 查看完整 CPU 物理地址资源树。
cat /proc/iomem

# 只筛选 GPGPU 占用的物理地址范围。
cat /proc/iomem | grep '0000:00:04.0'

# 查看 GPGPU 的 BAR、属性、MSI/MSI-X 和驱动绑定状态。
lspci -vv -s 00:04.0

# 查看内核为该设备登记的资源；每行依次对应 BAR0、BAR1、BAR2……
cat /sys/bus/pci/devices/0000:00:04.0/resource

# 查看 PCI 配置空间前 256 字节；可观察 Vendor/Device、Command 和 BAR 寄存器。
lspci -xxxx -s 00:04.0

# 读取配置空间 Command 寄存器；04.w 表示配置空间偏移 0x04、宽度 16 位。
setpci -s 00:04.0 04.w

# 读取 BAR0 起点的 32 位设备 ID 寄存器；不是读取 PCI 配置空间。
devmem 0xfea00000 32

# 读取 BAR0 内 GLOBAL_CTRL（假设该寄存器偏移为 0x0100）。
devmem 0xfea00100 32
```

`devmem` 是直接读写 CPU 物理地址的调试工具，必须谨慎使用：

- 只访问已经确认的 BAR 和寄存器偏移；
- 先读，不要随意写控制寄存器；
- 某些设备寄存器“读取清状态”或有其他副作用；
- 它不能用来直接读取 PCI 配置空间偏移，例如 `devmem 0x04` 是错误理解。

### 9.1 一次完整的人工核对

```sh
# 第一步：确认 PCIe 枚举到目标设备。
lspci -nn -s 00:04.0

# 第二步：确认三个 BAR 的地址和大小。
lspci -vv -s 00:04.0

# 第三步：确认这些 BAR 已出现在 CPU 物理地址资源树中。
cat /proc/iomem | grep '0000:00:04.0'

# 第四步：加载 KMD 后，确认 Linux 已绑定 gpgpu 驱动。
insmod /gpgpu.ko
lspci -k -s 00:04.0

# 第五步：确认驱动启用了 Bus Master 和 MSI-X。
lspci -vv -s 00:04.0

# 第六步：确认中断向量已被内核注册。
cat /proc/interrupts | grep gpgpu
```

## 10. 排错顺序与常见误区

### 10.1 推荐排错顺序

```text
1. lspci -nn -s 00:04.0
   设备是否被枚举到？Vendor ID / Device ID 是否正确？

2. lspci -vv -s 00:04.0
   BAR 是否有地址和预期大小？MSI-X capability 是否存在？

3. cat /proc/iomem | grep 0000:00:04.0
   BAR 是否确实属于 PCI MMIO 窗口中的子资源？

4. insmod /gpgpu.ko；dmesg | tail -n 50
   probe 是否成功？是否映射 BAR、申请 IRQ、完成 ring 自检？

5. lspci -k -s 00:04.0；cat /proc/interrupts | grep gpgpu
   驱动是否绑定？MSI-X 向量是否已经注册？

6. 运行 runtime 的 smoke 测试
   最后才验证 command ring、DMA、BO 和计算结果。
```

### 10.2 常见误区

| 误区 | 正确理解 |
| --- | --- |
| “`/proc/iomem` 中的 PCI Bus 窗口就是空闲内存。” | 它是 PCIe MMIO 地址池，不是可分配的普通 RAM；其中可能已经有大量 BAR。 |
| “BAR2 显示 64 MiB，所以系统 RAM 少了 64 MiB。” | 不一定。BAR 是 CPU 地址空间中的映射窗口；本项目的后端存储由 QEMU 分配，和 guest System RAM 是不同概念。 |
| “`0x04` 是 Command 寄存器，所以 `devmem 0x04` 可以读它。” | 不对。`0x04` 是 PCI 配置空间内部偏移，应使用 `setpci` 或内核 PCI API。 |
| “`lspci` 显示 BAR，就说明驱动已加载。” | 不对。PCI 枚举和驱动绑定是两步；用 `lspci -k` 看 `Kernel driver in use`。 |
| “CPU 物理地址和 DMA 地址总是相同。” | 在简单平台上可能碰巧相同；有 IOMMU 时通常不能假设相同。始终通过 DMA API 获得 `dma_addr_t`。 |
| “`prefetchable` 的 BAR 能像 `malloc()` 内存一样随便访问。” | 不对。它仍是设备 MMIO/显存窗口，应通过正确的映射和访问规则使用。 |
| “地址窗口有 32 GiB，就一定可以再插入 32 GiB 显卡。” | 不一定。还受 BAR 属性、固件分配策略、地址对齐、设备需求和宿主/guest 内存布局影响。 |

## 小结

看到一个地址时，先问三个问题：

```text
1. 它属于哪个地址空间：用户虚拟、内核虚拟、CPU 物理、DMA，还是 PCI BDF？
2. 它的拥有者是谁：System RAM、PCI BAR、ECAM，还是固件/中断控制器？
3. 我应该用什么接口访问：普通指针、readl/writel、DMA API、lspci/setpci，还是 sysfs？
```

对于本项目，最实用的一条对应关系是：

```text
00:04.0 这块 PCIe 设备
  -> lspci 看它声明了什么
  -> /proc/iomem 看 CPU 物理地址分给了它什么
  -> /sys/.../resource 看内核记录的 BAR
  -> gpgpu.ko 用 PCI/DMA/MMIO API 使用这些资源
  -> QEMU 中的 gpgpu.c 实现这些读写和 DMA 的设备侧行为
```
