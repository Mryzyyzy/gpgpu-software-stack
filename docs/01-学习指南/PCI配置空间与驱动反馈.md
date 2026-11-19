# PCI 配置空间与 GPGPU 驱动反馈

[返回分类索引](README.md) · [返回文档总目录](../README.md)

本文记录一个容易混淆的问题：Linux GPGPU 驱动调用
`pcim_enable_device(pdev)` 和 `pci_set_master(pdev)` 后，QEMU 模拟的 GPU
到底有没有收到反馈？反馈在哪里体现？

结论先说：**有反馈，但不是 GPGPU 自定义寄存器回调，而是 PCI 通用层的配置
空间状态变化，以及后续 DMA 访问返回的成功或失败结果。**

## 目录

- [1. 两个函数分别做什么](#1-两个函数分别做什么)
- [2. Linux 侧的调用流程](#2-linux-侧的调用流程)
- [3. QEMU 侧如何接收](#3-qemu-侧如何接收)
- [4. GPGPU 何时真正感受到变化](#4-gpgpu-何时真正感受到变化)
- [5. 如何验证](#5-如何验证)
- [6. 与 BAR0 自定义寄存器的区别](#6-与-bar0-自定义寄存器的区别)

## 1. 两个函数分别做什么

当前 KMD 的初始化代码位于：

```text
gpgpu-kmd/gpgpu_drv.c:gpgpu_probe()
```

核心代码如下：

```c
/* 开启 PCI 设备的 MMIO/I/O 资源。失败时返回负错误码。 */
ret = pcim_enable_device(pdev);
if (ret)
    goto err_put;

/* 允许设备发起 DMA。这个函数本身没有返回值。 */
pci_set_master(pdev);
```

### 1.1 `pcim_enable_device()`

它是带 devres 自动资源管理的 `pci_enable_device()`。成功后，Linux PCI 框架会
按照设备的 BAR 资源开启需要的 Memory Space 和 I/O Space。

对当前设备来说，主要效果是：

```text
PCI 配置空间 Command bit 1 = Memory Space Enable
PCI 配置空间 Command bit 0 = I/O Space Enable（如果设备声明了 I/O 资源）
```

返回值是第一层反馈：

```text
0       初始化成功
负数    失败，例如资源无法启用、平台拒绝访问等
```

### 1.2 `pci_set_master()`

它设置 PCI 配置空间 Command 的 Bus Master 位：

```text
PCI 配置空间 Command bit 2 = Bus Master Enable
```

Bus Master 的含义是：允许设备主动发起 PCIe 内存事务，例如 DMA 读写 guest
RAM。如果这个位没有打开，设备只能被 CPU 访问 BAR，不能正常主动搬运数据。

这个函数返回类型是 `void`，因此没有像 `pcim_enable_device()` 那样的直接错误码。
它通过以下状态体现是否生效：

- Linux 内部的 `pdev->is_busmaster` 状态；
- PCI 配置空间 `Command` 的 bit 2；
- 后续 DMA 操作返回的 `MemTxResult`。

## 2. Linux 侧的调用流程

Linux 7.2 中，当前调用关系可以简化为：

```text
gpgpu_probe()
    |
    +-- pcim_enable_device(pdev)
    |       |
    |       +-- pci_enable_device(pdev)
    |       +-- 设置 Memory Space / I/O Space
    |       +-- 返回 0 或负错误码
    |
    +-- pci_set_master(pdev)
            |
            +-- 读取 PCI_COMMAND
            +-- 设置 PCI_COMMAND_MASTER
            +-- 写回 PCI_COMMAND
            +-- 更新 pdev->is_busmaster
```

Linux 源码中的关键位置：

```text
linux-7.2/drivers/pci/devres.c:pcim_enable_device()
linux-7.2/drivers/pci/pci.c:__pci_set_master()
linux-7.2/drivers/pci/pci.c:pci_set_master()
```

`pci_set_master()` 的核心逻辑可以抽象成：

```c
/* 读取 PCI 配置空间的 Command。 */
pci_read_config_word(dev, PCI_COMMAND, &old_cmd);

/* 设置 Bus Master bit。 */
cmd = old_cmd | PCI_COMMAND_MASTER;

/* 写回 PCI 配置空间。 */
pci_write_config_word(dev, PCI_COMMAND, cmd);
```

这里的 `PCI_COMMAND` 就是配置空间偏移 `0x04`，不是 BAR0 中的
`GPGPU_REG_GLOBAL_CTRL`。

## 3. QEMU 侧如何接收

QEMU 的 GPGPU 设备模型不需要自己实现一个：

```c
gpgpu_command_changed();
```

因为 PCI 配置空间由 QEMU 的通用 PCI 框架统一处理。

配置写入大致经过：

```text
guest Linux pci_write_config_word()
    -> QEMU PCI 配置空间写入
    -> pci_default_write_config()
    -> 更新 PCIDevice.config[0x04..0x05]
    -> 根据新 Command 更新 BAR 映射
    -> 根据 Bus Master 位开关 DMA 地址空间
```

QEMU 关键代码：

```text
qemu-camp-2026-exper-Mryzyyzy/hw/pci/pci.c:pci_default_write_config()
qemu-camp-2026-exper-Mryzyyzy/hw/pci/pci.c:pci_update_mappings()
qemu-camp-2026-exper-Mryzyyzy/hw/pci/pci.c:pci_set_master()
```

### 3.1 Memory Space 的处理

当 Command 的 Memory Space 位发生变化时，QEMU 会重新计算 BAR 映射：

```text
Command.Memory = 0
    -> BAR0/BAR2/BAR4 不对 guest 响应 MMIO

Command.Memory = 1
    -> BAR0/BAR2/BAR4 按 PCI 地址重新映射
    -> guest 可以访问 GPGPU 的 MMIO
```

因此，`pcim_enable_device()` 的“反馈”不是传给 `gpgpu_ctrl_write()`，而是由
QEMU PCI 框架控制 BAR 是否处于可访问状态。

### 3.2 Bus Master 的处理

QEMU 为每个 PCI 设备创建一个 Bus Master 地址空间。初始化时默认关闭。当 QEMU
发现 Command 的 Bus Master 位被设置后，会启用该地址空间；清除该位时则重新
关闭它。

```c
memory_region_set_enabled(&d->bus_master_enable_region, enable);
```

因此，QEMU 不需要通知 `GPGPUState` 一个额外事件；后续 GPGPU 发起 DMA 时，
自然会经过这个已经被 PCI 框架控制的地址空间。

## 4. GPGPU 何时真正感受到变化

GPGPU 执行 DMA descriptor 时调用：

```c
pci_dma_read(PCI_DEVICE(s), ...);
pci_dma_write(PCI_DEVICE(s), ...);
```

当前路径位于：

```text
qemu-camp-2026-exper-Mryzyyzy/hw/gpgpu/gpgpu.c
```

DMA 结果通过 `MemTxResult` 返回：

```c
result = pci_dma_read(PCI_DEVICE(s), src + done, buffer, chunk);
if (result != MEMTX_OK) {
    /* DMA 失败：设置队列错误，并进入错误完成路径。 */
    gpgpu_queue_fail(s, GPGPU_QUEUE_ERR_DMA, GPGPU_ERR_DMA_FAULT);
    return false;
}
```

所以完整反馈链是：

```text
pci_set_master(pdev)
    -> Command.Bus Master = 1
    -> QEMU 开启 PCI Bus Master 地址空间
    -> GPGPU 执行 pci_dma_read()/pci_dma_write()
    -> DMA 成功，继续执行 descriptor
       或
       DMA 失败，返回错误并设置 GPGPU 队列错误
```

## 5. 如何验证

### 5.1 查看 Command 的可读状态

```sh
# 查看 PCI Command 的人类可读解释。
lspci -vv -s 00:04.0

# 读取配置空间 0x04-0x05 的 16 位 Command 原始值。
setpci -s 00:04.0 04.w

# 查看完整 PCI 配置空间；偏移 0x04 的两个字节就是 Command。
lspci -xxxx -s 00:04.0
```

常见输出：

```text
Control: I/O+ Mem+ BusMaster+
```

它表示：

| 输出 | 含义 |
|---|---|
| `I/O+` | I/O Space 已开启 |
| `Mem+` | Memory Space 已开启，BAR MMIO 可响应 |
| `BusMaster+` | 设备可以发起 DMA |
| `BusMaster-` | 设备不能正常发起 DMA |

如果 `setpci` 输出为 `0007`，则低三位都是 1：

```text
bit 0 = 1：I/O Space
bit 1 = 1：Memory Space
bit 2 = 1：Bus Master
```

### 5.2 查看驱动是否绑定

```sh
# 查看设备当前绑定的驱动。
lspci -k -s 00:04.0

# 查看 sysfs 中的驱动链接。
readlink /sys/bus/pci/devices/0000:00:04.0/driver

# 查看设备的 BAR 地址和范围。
cat /sys/bus/pci/devices/0000:00:04.0/resource
```

### 5.3 观察 DMA 结果

```sh
# 查看 GPGPU 驱动日志，确认 probe、DMA 和错误路径。
dmesg | grep -i gpgpu

# 查看 MSI-X 中断计数是否增加。
cat /proc/interrupts | grep -i gpgpu

# 查看设备的 MSI-X 是否启用。
lspci -vv -s 00:04.0
```

正常 DMA 流程通常可以观察到：

```text
驱动加载成功
    -> Control 中出现 BusMaster+
    -> 提交 DMA descriptor
    -> 完成 seqno 增加
    -> DMA 中断计数增加
```

`devmem` 只能读取 BAR 映射后的 MMIO 物理地址，不能读取 PCI 配置空间的
Command：

```sh
# 这是 BAR0 寄存器访问，不是 PCI Command 访问。
devmem 0xfea00100 32

# PCI Command 必须使用 setpci 或 lspci 查看。
setpci -s 00:04.0 04.w
```

## 6. 与 BAR0 自定义寄存器的区别

一定要区分下面两套“控制”：

| 地址 | 所属层次 | 谁设置 | 作用 |
|---|---|---|---|
| PCI 配置空间 `0x04-0x05` | PCI 标准协议 | Linux PCI 框架 | 开启 MMIO、I/O、Bus Master |
| BAR0 `+0x0100` | GPGPU 自定义协议 | GPGPU 驱动 | 设置 ENABLE、RESET 等内部状态 |
| BAR4 `+0x0000` | GPGPU 自定义协议 | GPGPU 驱动 | 提交 queue doorbell |

因此：

```text
Command.Memory = 1
    只说明 guest 可以访问 BAR MMIO

Command.BusMaster = 1
    只说明设备可以发起 DMA

GPGPU_REG_GLOBAL_CTRL.ENABLE = 1
    才说明 GPGPU 内部功能已经启用
```

PCI Command 开启并不等于 GPGPU kernel 已经运行；它只是让设备具备工作的
基础 PCI 通道。

## 7. 一句话总结

`pcim_enable_device()` 和 `pci_set_master()` 的反馈不在
`gpgpu_ctrl_write()` 中，而在三个地方：

```text
Linux 返回值和内部状态
    +
PCI 配置空间 Command 的读回值
    +
后续 pci_dma_read()/pci_dma_write() 的 MemTxResult
```

这也是实际 PCIe 设备驱动的常见设计：PCI 通用能力由 PCI 框架统一管理，设备
模型只处理自己的 BAR 寄存器、DMA 请求和设备错误。
