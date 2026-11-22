# 加载 GPGPU 驱动前后的 PCI 状态对比

[返回分类索引](README.md) · [返回文档总目录](../README.md)

本文使用同一台 QEMU guest 中的两次 `lspci -vv -s 00:04.0` 输出，学习下面
两个阶段的区别：

```text
阶段一：QEMU 已挂载 GPGPU，Linux PCI 总线已发现设备，但没有加载 gpgpu.ko
阶段二：insmod /gpgpu.ko，驱动完成 probe 并绑定设备
```

这组对比可以帮助理解：

- PCI 设备枚举和 Linux 功能驱动加载是两个不同阶段；
- `pcim_enable_device()` 如何影响 PCI Command；
- `pci_set_master()` 为什么会让 `BusMaster-` 变成 `BusMaster+`；
- MSI-X capability 存在和 MSI-X 真正启用的区别；
- `lspci` 输出如何对应 KMD 源码。

## 目录

- [1. 两次输出的结论](#1-两次输出的结论)
- [2. 逐项对比](#2-逐项对比)
- [3. 与驱动源码对应](#3-与驱动源码对应)
- [4. 驱动加载日志怎么读](#4-驱动加载日志怎么读)
- [5. 推荐的验证步骤](#5-推荐的验证步骤)
- [6. 最终状态图](#6-最终状态图)

## 1. 两次输出的结论

### 1.1 加载驱动前

```text
Control: I/O+ Mem+ BusMaster- ... DisINTx-
MSI: Enable-
MSI-X: Enable-
没有 Kernel driver in use
```

说明：

```text
设备已经被 PCI 总线发现
BAR 地址已经分配
MMIO 可以被 PCI 地址空间识别
设备还不能正常发起 DMA
MSI-X 还没有被 Linux 驱动启用
没有功能驱动绑定设备
```

### 1.2 加载驱动后

```text
Control: I/O+ Mem+ BusMaster+ ... DisINTx+
MSI: Enable-
MSI-X: Enable+
Kernel driver in use: gpgpu
```

说明：

```text
gpgpu.ko 已经绑定 00:04.0
Bus Master 已开启，设备具备发起 DMA 的条件
MSI-X 已启用
传统 INTx 被禁用，设备使用 MSI-X 中断
驱动已经创建 /dev/gpgpu0
```

## 2. 逐项对比

### 2.1 PCI 设备身份没有变化

两次输出都包含：

```text
00:04.0 3D controller: Device 1234:1337 (rev 01)
Subsystem: Red Hat, Inc. Device 1100
```

这部分由 QEMU 在创建设备时提供，不是 Linux GPGPU 驱动动态修改的。

对应 QEMU 设备类型和身份定义：

```text
qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.h
qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c:gpgpu_class_init()
```

### 2.2 `BusMaster-` 变成 `BusMaster+`

加载前：

```text
Control: I/O+ Mem+ BusMaster-
```

加载后：

```text
Control: I/O+ Mem+ BusMaster+
```

这是最重要的变化之一。

驱动中的代码是：

```c
/* 开启 PCI 的 Memory/I/O 资源。 */
ret = pcim_enable_device(pdev);
if (ret)
    goto err_put;

/* 设置 PCI Command 的 Bus Master 位，允许设备发起 DMA。 */
pci_set_master(pdev);
```

位置：

```text
gpgpu-kmd/gpgpu_drv.c:gpgpu_probe()
```

`BusMaster` 对应 PCI 配置空间 Command 的 bit 2：

```text
Command bit 2 = 0
    -> BusMaster-
    -> 设备不能正常发起 DMA

Command bit 2 = 1
    -> BusMaster+
    -> 设备可以发起 DMA
```

可以使用下面的命令直接读取原始值：

```sh
# 读取 PCI 配置空间 0x04-0x05 的 16 位 Command 寄存器。
setpci -s 00:04.0 04.w
```

如果输出为：

```text
0003
```

说明 bit 0 和 bit 1 已开启，但 bit 2 没有开启；如果输出为：

```text
0007
```

说明 I/O、Memory、Bus Master 三个位都已经开启。

### 2.3 `DisINTx-` 变成 `DisINTx+`

加载前：

```text
DisINTx-
```

加载后：

```text
DisINTx+
```

`INTx` 是 PCI 传统中断。驱动成功申请 MSI-X 后，Linux 通常会关闭传统 INTx，
让设备使用 MSI-X 消息中断，因此 `DisINTx+` 是符合预期的。

这里的逻辑是：

```text
MSI-X 未启用
    -> 允许使用传统 INTx
    -> DisINTx-

MSI-X 已启用
    -> 关闭传统 INTx
    -> DisINTx+
```

### 2.4 MSI-X 从 `Enable-` 变成 `Enable+`

加载前：

```text
Capabilities: [40] MSI-X: Enable- Count=4 Masked-
```

加载后：

```text
Capabilities: [40] MSI-X: Enable+ Count=4 Masked-
```

这里要区分三个概念：

| 字段 | 含义 |
|---|---|
| `MSI-X capability` 存在 | QEMU 已经声明设备支持 MSI-X |
| `Enable-` | capability 存在，但当前没有启用 |
| `Enable+` | Linux 驱动已经申请并启用 MSI-X |

QEMU 在 `gpgpu_realize()` 中注册了 MSI-X capability，并预留 4 个 vector；KMD
实际申请和使用其中 3 个：

```text
vector 0 -> gpgpu-kernel
vector 1 -> gpgpu-dma
vector 2 -> gpgpu-error
vector 3 -> 预留
```

KMD 代码位于：

```text
gpgpu-kmd/gpgpu_irq.c:gpgpu_irq_init()
```

核心逻辑可以概括为：

```c
/* 申请 3 条 MSI-X 中断向量。 */
ret = pci_alloc_irq_vectors(gdev->pdev,
                            GPGPU_MSIX_VECTORS,
                            GPGPU_MSIX_VECTORS,
                            PCI_IRQ_MSIX);

/* 为每条向量注册 threaded IRQ。 */
request_threaded_irq(pci_irq_vector(gdev->pdev, i), ...);
```

### 2.5 `MSI: Enable-` 没有变化是正常的

两次都显示：

```text
Capabilities: [4c] MSI: Enable-
```

这是因为当前驱动选择的是 MSI-X，不是传统 MSI。

```text
MSI    -> 当前没有启用
MSI-X  -> 驱动启用并使用
```

MSI 和 MSI-X 是两种不同的 PCI 消息中断机制，不需要同时启用。

### 2.6 IRQ 从 10 变成 20

加载前：

```text
Interrupt: pin A routed to IRQ 10
```

加载后：

```text
Interrupt: pin A routed to IRQ 20
```

这反映了 guest 中断路由或 PCI 中断状态发生了变化。由于当前设备已经启用
MSI-X，不能只根据这一行判断实际使用的是哪条中断；应结合下面两项判断：

```text
MSI-X: Enable+
/proc/interrupts 中出现 PCI-MSIX-0000:00:04.0
```

推荐查看：

```sh
# 查看实际注册的 GPGPU 中断向量和计数。
cat /proc/interrupts | grep gpgpu
```

预期类似：

```text
31: ... PCI-MSIX-0000:00:04.0 ... gpgpu-kernel
32: ... PCI-MSIX-0000:00:04.0 ... gpgpu-dma
33: ... PCI-MSIX-0000:00:04.0 ... gpgpu-error
```

### 2.7 BAR 地址和大小没有变化

两次输出都相同：

```text
Region 0: Memory at fea00000 ... [size=1M]
Region 2: Memory at f8000000 ... [size=64M]
Region 4: Memory at feb90000 ... [size=64K]
```

这说明 BAR 地址分配发生在驱动加载之前，属于 PCI 枚举阶段。

| BAR | 功能 |
|---|---|
| BAR0 | 控制寄存器、状态寄存器、队列寄存器 |
| BAR2 | 模拟 VRAM |
| BAR4 | queue doorbell |

驱动加载后并不是重新分配 BAR，而是通过：

```c
pcim_iomap_regions(pdev, ...);
```

把已有的 BAR 映射到 Linux 内核虚拟地址。

## 3. 与驱动源码对应

`gpgpu_probe()` 的关键顺序如下：

```text
1. pcim_enable_device()
       -> 开启 PCI 设备资源

2. dma_set_mask_and_coherent()
       -> 协商 DMA 地址宽度

3. pci_set_master()
       -> BusMaster+

4. pcim_iomap_regions()
       -> 映射 BAR0/BAR2/BAR4

5. gpgpu_irq_init()
       -> 申请 MSI-X
       -> 注册 kernel/dma/error 三条中断

6. gpgpu_queue_init()
       -> 配置 queue 和 ring

7. ring 自检
       -> 提交 NOP/FENCE/DMA

8. device_create()
       -> 创建 /dev/gpgpu0
```

因此日志：

```text
已确认 ABI 1.0，VRAM=64 MiB，caps=0x3f
ring 自检通过：NOP/FENCE/DMA，完成 seqno=3
阶段 2 驱动已上线，/dev/gpgpu0 可用
```

说明驱动已经不只是“绑定 PCI”，而是完成了设备初始化和最小功能自检。

## 4. 驱动加载日志怎么读

### 4.1 `loading out-of-tree module taints kernel`

```text
gpgpu: loading out-of-tree module taints kernel.
```

这不是 GPGPU 初始化失败，而是 Linux 的提示：该模块不在内核源码树内，属于
树外模块。内核因此记录 taint 标志，方便后续判断问题是否涉及非主线模块。

当前项目的 KMD 本来就是树外模块，所以这是预期现象。

### 4.2 ACPI IRQ 日志

```text
ACPI: _SB_.GSIE: Enabled at IRQ 20
```

这是 guest 中 ACPI/中断路由相关的日志，不是 GPGPU 驱动报错。它通常和 PCI
中断路由、MSI-X 向量建立同时出现。

### 4.3 ABI、ring 自检和设备节点

```text
已确认 ABI 1.0
ring 自检通过：NOP/FENCE/DMA
/dev/gpgpu0 可用
```

三条日志分别表示：

| 日志 | 含义 |
|---|---|
| ABI 1.0 | 驱动读取设备寄存器并确认 ABI 版本兼容 |
| ring 自检通过 | command ring、doorbell、DMA 和完成序号基本可用 |
| `/dev/gpgpu0` 可用 | 字符设备已经注册，用户态可以打开它 |

### 4.4 `used greatest stack depth`

```text
insmod (124) used greatest stack depth: 12544 bytes left
```

这是内核栈使用深度统计信息，不是 GPGPU 错误。它表示这次 `insmod` 路径还剩
多少内核栈空间，教学环境里可以暂时忽略。

## 5. 推荐的验证步骤

### 5.1 驱动加载前

```sh
# 查看设备是否已经被 QEMU 挂载。
lspci -vv -s 00:04.0

# 查看 PCI 原始 Command，重点观察 Bus Master 是否为 0。
setpci -s 00:04.0 04.w

# 此时一般还没有 gpgpu 驱动绑定。
lspci -k -s 00:04.0
```

预期：

```text
BusMaster-
MSI-X: Enable-
没有 Kernel driver in use
```

### 5.2 加载驱动

```sh
# 加载树外 GPGPU Linux 驱动。
insmod /gpgpu.ko
```

### 5.3 驱动加载后

```sh
# 查看驱动是否绑定。
lspci -k -s 00:04.0

# 查看 Bus Master 和 MSI-X 是否启用。
lspci -vv -s 00:04.0

# 读取 PCI Command 原始值。
setpci -s 00:04.0 04.w

# 查看三条 MSI-X 中断及其计数。
cat /proc/interrupts | grep gpgpu

# 查看字符设备是否创建。
ls -l /dev/gpgpu0
```

预期：

```text
BusMaster+
MSI-X: Enable+
Kernel driver in use: gpgpu
/dev/gpgpu0 存在
```

### 5.4 运行项目的完整 guest 验收

当前脚本：

```text
scripts/guest阶段2完整验收.sh
```

它的主要顺序是：

```text
insmod /gpgpu.ko
    -> gpgpu-info
    -> gpgpu-2b-test
    -> gpgpu-terminal-test
    -> gpgpu-stress-test
    -> gpgpu-smoke
    -> debugfs 快照
    -> 检查提交/完成/失败/doorbell/中断计数
    -> rmmod + insmod 重载
```

这个脚本不仅检查 `lspci` 状态，还检查真正的 UAPI、BO、DMA、COMPUTE、同步、
中断、错误恢复和驱动重载。

## 6. 最终状态图

### 6.1 未加载驱动

```text
QEMU -device gpgpu
        |
        v
guest PCI 总线枚举
        |
        +-- 发现 00:04.0
        +-- 分配 BAR0/BAR2/BAR4
        +-- Mem+
        +-- BusMaster-
        +-- MSI-X Enable-
        +-- 没有功能驱动
```

### 6.2 加载 gpgpu.ko 后

```text
insmod /gpgpu.ko
        |
        v
gpgpu_probe()
        |
        +-- pcim_enable_device()
        +-- pci_set_master()
        +-- pcim_iomap_regions()
        +-- pci_alloc_irq_vectors(... PCI_IRQ_MSIX)
        +-- request_threaded_irq()
        +-- queue/ring 自检
        +-- 创建 /dev/gpgpu0
        |
        v
BusMaster+
MSI-X Enable+
DisINTx+
Kernel driver in use: gpgpu
```

最重要的一句话是：

```text
lspci 能看到设备，不代表驱动已经加载；
Kernel driver in use、BusMaster+、MSI-X Enable+ 才说明驱动已经接管并完成基础初始化。
```
