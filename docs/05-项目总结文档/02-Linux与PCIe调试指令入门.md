# Linux 与 PCIe 调试指令入门

最后更新：2026-09-20

这份文档面向“只会 `ls`、`cd` 等基础命令”的阶段，目标是让你能看懂并使用后续 GPGPU 实验里常见的 Linux/PCIe 调试命令。

本文默认环境：

- host：WSL2 Ubuntu
- guest：QEMU 里的 Linux + Buildroot
- 设备：QEMU 自定义 PCI GPGPU，`vendor:device = 1234:1337`
- 设备位置：通常固定为 `00:04.0`

## 0. 先建立几个概念

### host 和 guest

```text
host  = 你的 WSL/Linux 宿主环境，负责运行 QEMU
guest = QEMU 里启动的那个虚拟 Linux 系统
```

你在 host 里运行：

```bash
# 启动虚拟机
./build/qemu-system-x86_64 ...
```

你在 guest 里运行：

```sh
# 查看虚拟机内部识别到的 PCI 设备
lspci -nn
```

### 设备、驱动、文件系统

```text
设备：硬件或虚拟硬件，比如 gpgpu PCI 设备
驱动：Linux 内核里负责控制设备的代码
文件系统：Linux 把很多信息都伪装成“文件”给你看，比如 /proc、/sys、/dev
```

### 读命令时先看三件事

```text
命令名：比如 lspci、dmesg、devmem
参数：比如 -nn、-vv、-d 1234:1337
对象：比如 PCI 设备号、物理地址、进程 PID、文件路径
```

## 1. PCIe 调试指令

PCIe 调试的核心问题一般是：

```text
设备有没有出现？
设备 ID 对不对？
BAR 地址是多少？
中断能力有没有暴露？
有没有驱动绑定？
寄存器读写是否正常？
```

### 1.1 `lspci`：查看 PCI 设备

```sh
# 查看 guest 里所有 PCI 设备
lspci
```

更推荐这个：

```sh
# -nn 表示同时显示名字和数字 ID
# 例如 [1234:1337] 就是 vendor id 和 device id
lspci -nn
```

你的 GPGPU 设备应该类似：

```text
00:04.0 3D controller [0302]: Device [1234:1337] (rev 01)
```

这行怎么看：

```text
00:04.0       PCI 地址，bus=00, device=04, function=0
3D controller 设备类型，class code 是 0x0302
[0302]        PCI class id
[1234:1337]   vendor id = 0x1234, device id = 0x1337
rev 01        revision id
```

只看你的 GPGPU：

```sh
# -d 按 vendor:device 过滤
# 1234:1337 是你的 gpgpu PCI ID
lspci -nn -d 1234:1337
```

常用参数速查：

| 参数 | 作用 | 例子 |
|---|---|---|
| `-n` | 显示数字 ID，不显示名字 | `lspci -n` |
| `-nn` | 同时显示名字和数字 ID，最常用 | `lspci -nn` |
| `-v` | 显示较详细信息 | `lspci -v` |
| `-vv` | 显示更详细信息，能看到 BAR、MSI/MSI-X | `lspci -vv -d 1234:1337` |
| `-k` | 显示内核驱动绑定情况 | `lspci -k -d 1234:1337` |
| `-t` | 显示 PCI 拓扑树 | `lspci -t` |
| `-d` | 按 vendor/device ID 过滤 | `lspci -d 1234:1337` |
| `-s` | 按 PCI 地址过滤 | `lspci -s 00:04.0` |
| `-xxxx` | dump PCI 配置空间，调试用 | `lspci -xxxx -s 00:04.0` |

最容易混淆的是 `-d` 和 `-s`：

```text
-d = device id filter，后面跟 vendor:device，比如 1234:1337
-s = slot/address filter，后面跟 PCI 地址，比如 00:04.0
```

所以这条是错的：

```sh
# 错误：00:04.0 是 PCI 地址，不是 vendor:device ID
lspci -vv -d 00:04.0
```

正确写法：

```sh
# 按 vendor/device ID 查 gpgpu
lspci -vv -d 1234:1337

# 按 PCI 地址查 00:04.0 这个位置上的设备
lspci -vv -s 00:04.0
```

### 1.2 `lspci -vv`：查看 BAR 和中断

```sh
# -vv 表示 very verbose，打印详细配置空间信息
lspci -vv -d 1234:1337

# 也可以按 PCI 地址查看同一个设备
lspci -vv -s 00:04.0
```

重点看这些：

```text
Region 0: Memory at fea00000 (64-bit, non-prefetchable) [size=1M]
Region 2: Memory at f8000000 (64-bit, prefetchable) [size=64M]
Region 4: Memory at feb90000 (32-bit, non-prefetchable) [size=64K]
Capabilities: [4c] MSI: Enable- Count=1/1 Maskable- 64bit+
Capabilities: [40] MSI-X: Enable- Count=4 Masked-
```

含义：

```text
Region 0 = BAR0，控制寄存器空间，大小 1 MiB
Region 2 = BAR2，VRAM 显存窗口，大小 64 MiB
Region 4 = BAR4，doorbell 空间，大小 64 KiB
MSI/MSI-X = 设备支持的消息中断能力
```

`Enable-` 的意思是“能力存在，但当前没启用”。没有驱动绑定时，这很正常。

### 1.3 `lspci -xxxx`：查看 PCI 配置空间原始字节

`lspci -vv` 是人类可读版本，`lspci -xxxx` 是把 PCI 配置空间按原始十六进制字节打印出来。

```sh
# dump 00:04.0 设备的 PCI 配置空间
# -s 00:04.0 表示按 PCI 地址过滤
lspci -xxxx -s 00:04.0
```

注意：

```text
lspci -xxxx 看的是 PCI 配置空间，不是 BAR0/BAR2 里面的设备寄存器。
BAR0 里面的寄存器要用 devmem 或驱动去读。
```

输出示例：

```text
00: 34 12 37 13 03 01 10 00 01 00 02 03 00 00 00 00
10: 04 00 a0 fe 00 00 00 00 0c 00 00 f8 00 00 00 00
20: 00 00 b9 fe 00 00 00 00 00 00 00 00 f4 1a 00 11
30: 00 00 00 00 4c 00 00 00 00 00 00 00 0a 01 00 00
40: 11 00 03 00 00 e0 0f 00 00 f0 0f 00 05 40 80 00
```

左边的 `00:`、`10:`、`20:` 是配置空间偏移。后面每两个十六进制字符是 1 字节。

PCI 配置空间是小端序，所以：

```text
00: 34 12 37 13
```

要读成：

```text
vendor id = 0x1234
device id = 0x1337
```

常见字段：

| 偏移 | 字节示例 | 含义 |
|---|---|---|
| `0x00` | `34 12` | vendor id = `0x1234` |
| `0x02` | `37 13` | device id = `0x1337` |
| `0x04` | `03 01` | command register = `0x0103` |
| `0x08` | `01` | revision id = `0x01` |
| `0x09` | `00` | programming interface |
| `0x0a` | `02` | subclass = `0x02` |
| `0x0b` | `03` | base class = `0x03`，合起来 class code = `0x030200` |
| `0x10` | `04 00 a0 fe ...` | BAR0，去掉属性位后地址是 `0xfea00000` |
| `0x18` | `0c 00 00 f8 ...` | BAR2，去掉属性位后地址是 `0xf8000000` |
| `0x20` | `00 00 b9 fe` | BAR4，地址是 `0xfeb90000` |
| `0x34` | `4c` | capability list 第一个节点偏移是 `0x4c` |

BAR 的低几位不是地址，而是属性位。所以：

```text
BAR0 原始值 = 0xfea00004
去掉低 4 位属性 = 0xfea00000
```

这和 `lspci -vv` 看到的地址对应：

```text
Region 0: Memory at fea00000 [size=1M]
```

capability 链表也能从这里看：

```text
0x34 = 0x4c，表示第一个 capability 在 0x4c
0x4c 的 0x05 表示 MSI capability
0x4d 的 0x40 表示下一个 capability 在 0x40
0x40 的 0x11 表示 MSI-X capability
```

什么时候用 `lspci -xxxx`：

```text
怀疑 vendor/device/class 写错
怀疑 BAR 原始值不对
怀疑 MSI/MSI-X capability 链表不对
想确认 QEMU 设备 PCI config 空间到底长什么样
```

平时优先用：

```sh
# 人类可读，更常用
lspci -vv -s 00:04.0
```

只有需要看原始配置空间时再用：

```sh
# 原始字节，调试 PCI config 用
lspci -xxxx -s 00:04.0
```

### 1.4 `lspci -k`：查看驱动绑定情况

```sh
# 查看这个 PCI 设备有没有被 Linux 驱动绑定
lspci -k -d 1234:1337

# 等价写法：按 PCI 地址查看
lspci -k -s 00:04.0
```

如果还没写 KMD，通常只会看到：

```text
00:04.0 3D controller: Device 1234:1337 (rev 01)
```

以后写了驱动并绑定成功后，可能会多出：

```text
Kernel driver in use: gpgpu
Kernel modules: gpgpu
```

### 1.5 `lspci -t`：看 PCI 拓扑

```sh
# 查看设备挂在哪条 PCI bus 下
lspci -t -d 1234:1337

# 或者直接查看完整拓扑树
lspci -t
```

输出：

```text
-[0000:00]---04.0
```

含义：

```text
0000:00 = PCI domain 0000, bus 00
04.0    = device 04, function 0
```

也就是你的 GPGPU 在：

```text
0000:00:04.0
```

### 1.6 `setpci`：读 PCI 配置空间

`lspci` 是“看整理好的信息”，`setpci` 可以直接读 PCI 配置空间里的字段。

```sh
# 读取 vendor id；-s 指定设备位置
setpci -s 00:04.0 VENDOR_ID

# 读取 device id
setpci -s 00:04.0 DEVICE_ID

# 读取 class code
setpci -s 00:04.0 CLASS_PROG
```

也可以直接读偏移：

```sh
# 读 PCI config offset 0x00 的 32 位
# 低 16 位通常是 vendor id，高 16 位通常是 device id
setpci -s 00:04.0 00.l
```

注意：

- `setpci` 也能写配置空间，但新手阶段先不要写。
- 乱写 PCI 配置空间可能导致设备不可用。

### 1.7 `/sys/bus/pci/devices`：PCI 设备的 sysfs 入口

Linux 会把 PCI 设备暴露到：

```text
/sys/bus/pci/devices/
```

查看所有 PCI 设备：

```sh
# 列出 sysfs 里所有 PCI 设备目录
ls /sys/bus/pci/devices/
```

你的设备一般是：

```text
/sys/bus/pci/devices/0000:00:04.0
```

看 vendor/device/class：

```sh
# 进入 gpgpu 设备的 sysfs 目录
cd /sys/bus/pci/devices/0000:00:04.0

# 读取 vendor id，预期 0x1234
cat vendor

# 读取 device id，预期 0x1337
cat device

# 读取 class code，预期 0x030200
cat class
```

看 BAR 资源：

```sh
# resource 文件记录每个 BAR 的物理地址范围和属性
cat resource
```

也可以看单个 BAR：

```sh
# resource0 对应 BAR0
ls -lh resource0

# resource2 对应 BAR2
ls -lh resource2

# resource4 对应 BAR4
ls -lh resource4
```

### 1.8 `devmem`：直接读写物理地址

`devmem` 是一个直接读写物理地址的小工具。它常用于早期调试 MMIO 寄存器。

读寄存器：

```sh
# 读物理地址 0xfea00000，按 32 位读取
devmem 0xfea00000 32
```

写寄存器：

```sh
# 往物理地址 0xfea00100 写 32 位数值 0x1
devmem 0xfea00100 32 0x1
```

结合你的 GPGPU：

```text
BAR0 base = 0xfea00000
寄存器偏移 = 0x0100
实际物理地址 = 0xfea00000 + 0x0100 = 0xfea00100
```

例如：

```sh
# 读 BAR0 + 0x0000：DEV_ID，预期 0x47505055
devmem 0xfea00000 32

# 读 BAR0 + 0x0004：DEV_VERSION，预期 0x00010000
devmem 0xfea00004 32

# 读 BAR0 + 0x0104：GLOBAL_STATUS，预期 READY bit 被置位
devmem 0xfea00104 32

# 写 BAR0 + 0x0100：GLOBAL_CTRL，写 0x1 表示 ENABLE
devmem 0xfea00100 32 0x1
```

注意：

- `devmem` 绕过驱动，直接敲物理地址。
- 读一般比较安全，写要小心。
- 地址写错可能导致 guest 卡死或异常。

### 1.9 `dmesg`：看内核日志

你可能把它听成“msdug”，常用命令其实是 `dmesg`。

```sh
# 查看内核日志
dmesg
```

筛选 PCI 相关日志：

```sh
# -i 表示忽略大小写
dmesg | grep -i pci
```

筛选 gpgpu 相关日志：

```sh
dmesg | grep -i gpgpu
```

实时看新日志：

```sh
# -w 表示 follow，类似 tail -f
dmesg -w
```

常见用途：

```text
看设备枚举
看驱动 probe 是否执行
看内核模块打印
看 oops/panic
看 DMA/IOMMU/PCI 错误
```

## 2. Linux 资源查看指令

这一节主要解决：

```text
系统现在占了多少内存？
磁盘还有多少？
哪些进程在跑？
CPU 忙不忙？
网络和块设备在哪？
```

### 2.1 查看系统信息

```sh
# 查看内核版本
uname -a

# 只看机器架构，比如 x86_64
uname -m

# 查看系统启动了多久
uptime

# 查看当前登录用户
whoami
```

### 2.2 查看 CPU

```sh
# 查看 CPU 信息
cat /proc/cpuinfo

# 只看 CPU 型号
grep 'model name' /proc/cpuinfo | head

# 查看 CPU 核心数量
nproc
```

实时观察 CPU：

```sh
# top 是最常见的实时进程/CPU 观察工具
top
```

`top` 里常用按键：

```text
q 退出
P 按 CPU 占用排序
M 按内存占用排序
```

### 2.3 查看内存

```sh
# 以人类可读方式查看内存
free -h
```

输出里的重点：

```text
total     总内存
used      已用内存
free      完全空闲内存
buff/cache 文件缓存和 buffer
available 大致还能给程序用的内存
```

更底层：

```sh
# 查看内核导出的详细内存统计
cat /proc/meminfo
```

### 2.4 查看磁盘空间

```sh
# 查看文件系统剩余空间
df -h
```

看某个目录占用：

```sh
# 查看当前目录下各文件/目录大小
du -h --max-depth=1

# 按大小排序
du -h --max-depth=1 | sort -h
```

### 2.5 查看块设备

```sh
# 查看磁盘和分区
lsblk
```

在你的 QEMU guest 里，rootfs 通常是：

```text
/dev/vda
```

查看挂载情况：

```sh
# 查看当前挂载的文件系统
mount

# 更简洁地看挂载点
findmnt
```

### 2.6 查看进程

```sh
# 查看当前终端相关进程
ps

# 查看所有进程
ps aux

# 搜索某个进程
ps aux | grep qemu
```

看进程树：

```sh
# 如果系统里有 pstree，可以看父子关系
pstree -p
```

杀进程：

```sh
# 先用 ps 找 PID
ps aux | grep qemu

# 温和结束
kill PID

# 强制结束，慎用
kill -9 PID
```

### 2.7 查看打开的文件

如果系统有 `lsof`：

```sh
# 查看某个进程打开了哪些文件
lsof -p PID
```

Buildroot 里没有 `lsof` 时可以用 `/proc`：

```sh
# 查看某进程打开的文件描述符
ls -l /proc/PID/fd
```

### 2.8 查看网络

```sh
# 查看网卡地址
ip addr

# 查看路由
ip route

# 查看监听端口和连接
ss -tulnp
```

如果没有 `ss`，可以看：

```sh
# TCP 连接表，比较底层，不如 ss 好读
cat /proc/net/tcp
```

## 3. `/proc`、`/sys`、`/dev` 是什么

这三个目录非常重要，很多 Linux 调试都围绕它们。

### 3.1 `/proc`：内核和进程信息

`/proc` 是一个虚拟文件系统，不是真实磁盘文件。它主要展示：

```text
系统状态
内核参数
进程状态
内存/CPU/中断等统计
```

常用文件：

```sh
# 内存信息
cat /proc/meminfo

# CPU 信息
cat /proc/cpuinfo

# 中断统计
cat /proc/interrupts

# 内核命令行
cat /proc/cmdline

# 当前已加载模块
cat /proc/modules

# PCI 设备粗略信息
cat /proc/bus/pci/devices
```

进程相关：

```sh
# 查看 PID=1 的进程状态
cat /proc/1/status

# 查看某进程命令行
cat /proc/PID/cmdline

# 查看某进程内存映射
cat /proc/PID/maps

# 查看某进程打开的 fd
ls -l /proc/PID/fd
```

### 3.2 `/sys`：设备模型和驱动信息

`/sys` 也是虚拟文件系统。它把 Linux 内核里的“设备模型”暴露成目录。

PCI 设备最常看这里：

```sh
# PCI 设备列表
ls /sys/bus/pci/devices/

# 进入 gpgpu 设备目录
cd /sys/bus/pci/devices/0000:00:04.0

# 看设备 ID
cat vendor
cat device
cat class

# 看 BAR 资源
cat resource
ls -lh resource0 resource2 resource4
```

驱动相关：

```sh
# 查看 PCI 驱动列表
ls /sys/bus/pci/drivers/

# 如果 gpgpu 驱动加载并绑定成功，可能会有这个目录
ls /sys/bus/pci/drivers/gpgpu
```

手动绑定/解绑驱动时也会用 `/sys`，但新手阶段先知道它在哪里即可。

### 3.3 `/dev`：设备文件

`/dev` 里放的是“设备文件”。用户态程序通过这些文件和内核驱动交互。

常见例子：

```text
/dev/null       黑洞，写进去的内容会丢掉
/dev/zero       读出来全是 0
/dev/random     随机数
/dev/vda        virtio 磁盘
/dev/ttyS0      串口
```

查看：

```sh
# 查看设备文件
ls -l /dev

# 查看 vda 磁盘设备
ls -l /dev/vda
```

以后你写 KMD，可能会创建：

```text
/dev/gpgpu
```

用户态 UMD 会通过它执行：

```text
open("/dev/gpgpu")
ioctl(...)
mmap(...)
```

## 4. 文件和二进制调试指令

### 4.1 看文件类型

```sh
# 判断文件是什么类型
file 文件名
```

例子：

```sh
# 查看内核镜像类型
file /home/yzy/work/gpgpu/linux-7.2/build/arch/x86/boot/bzImage

# 查看可执行文件类型
file ./build/qemu-system-x86_64
```

### 4.2 看文本内容

```sh
# 从头看文件
head 文件名

# 从尾看文件
tail 文件名

# 分页查看，按 q 退出
less 文件名

# 带行号查看
nl -ba 文件名 | less
```

### 4.3 搜索文本

```sh
# 在当前目录递归搜索 gpgpu
rg gpgpu

# 搜索寄存器名
rg GPGPU_REG_GLOBAL_CTRL

# 没有 rg 时用 grep
grep -R "GPGPU_REG_GLOBAL_CTRL" .
```

### 4.4 查看二进制里的字符串

```sh
# 从二进制里抽出可读字符串
strings ./build/qemu-system-x86_64 | grep gpgpu
```

### 4.5 查看 ELF 信息

```sh
# 查看 ELF 文件头
readelf -h ./build/qemu-system-x86_64

# 查看符号表
nm ./build/qemu-system-x86_64 | grep gpgpu

# 反汇编，输出会很多
objdump -d ./build/qemu-system-x86_64 | less
```

## 5. 内核模块和驱动调试指令

后面写 KMD 时会用到。

### 5.1 查看已加载模块

```sh
# 查看当前加载的内核模块
lsmod

# 搜索 gpgpu 模块
lsmod | grep gpgpu
```

Buildroot 里如果没有 `lsmod`，可以看：

```sh
cat /proc/modules
```

### 5.2 加载和卸载模块

```sh
# 加载当前目录下的内核模块
insmod gpgpu.ko

# 卸载模块
rmmod gpgpu

# 查看模块信息
modinfo gpgpu.ko
```

### 5.3 看驱动日志

```sh
# 加载模块前先开一个窗口看实时内核日志
dmesg -w
```

另一个窗口里：

```sh
# 加载模块
insmod gpgpu.ko
```

然后看 `dmesg -w` 里有没有：

```text
probe
BAR0
MSI-X
error
oops
```

## 6. 程序运行调试指令

### 6.1 `strace`：看系统调用

`strace` 可以看一个程序调用了哪些系统调用。

```sh
# 跟踪程序运行
strace ./demo

# 保存到文件
strace -o trace.log ./demo

# 跟踪 ioctl/open/mmap 相关调用
strace -e openat,ioctl,mmap,munmap ./demo
```

写 UMD/KMD 时很有用，因为你会看到：

```text
openat(..., "/dev/gpgpu", ...)
ioctl(...)
mmap(...)
```

### 6.2 `gdb`：调试用户态程序

```sh
# 用 gdb 启动程序
gdb ./demo
```

gdb 里常用命令：

```text
run            运行
break main     在 main 下断点
next           下一行，不进入函数
step           下一行，进入函数
continue       继续运行
print var      打印变量
bt             打印调用栈
quit           退出
```

### 6.3 QEMU 自身调试

在 host 上调 QEMU：

```bash
# 用 gdb 启动 QEMU
gdb --args ./build/qemu-system-x86_64 ...
```

常见断点：

```text
break gpgpu_realize
break gpgpu_ctrl_read
break gpgpu_ctrl_write
```

适合调：

```text
lspci 时设备有没有 realize
devmem 读寄存器有没有进 gpgpu_ctrl_read
devmem 写寄存器有没有进 gpgpu_ctrl_write
```

## 7. GPGPU 实验里的常用组合

### 7.1 确认设备枚举

```sh
# 看设备是否出现
lspci -nn -d 1234:1337

# 看 BAR 和 MSI-X
lspci -vv -d 1234:1337
```

### 7.2 确认 BAR0 设备信息寄存器

先从 `lspci -vv` 找 BAR0：

```text
Region 0: Memory at fea00000 [size=1M]
```

然后：

```sh
# BAR0 + 0x0000：DEV_ID
devmem 0xfea00000 32

# BAR0 + 0x0004：DEV_VERSION
devmem 0xfea00004 32

# BAR0 + 0x000c：VRAM_SIZE_LO
devmem 0xfea0000c 32

# BAR0 + 0x0010：VRAM_SIZE_HI
devmem 0xfea00010 32
```

### 7.3 确认 QEMU 里有没有编进 gpgpu

在 host 上：

```bash
# 看 QEMU 支持的设备里有没有 gpgpu
./build/qemu-system-x86_64 -device help | grep gpgpu
```

### 7.4 修改 QEMU 设备后重新验证

在 host 上：

```bash
# 进入 QEMU 源码目录
cd /home/yzy/work/gpgpu/qemu-camp-2026-exper-Mryzyyzy

# 重新编译
make -j16

# 启动 guest
./build/qemu-system-x86_64 ...
```

在 guest 上：

```sh
# 重新读寄存器确认新逻辑
devmem 0xfea00000 32
```

## 8. 建议你先背下来的 20 条命令

```sh
# 1. 看当前目录
pwd

# 2. 列目录
ls -lh

# 3. 进目录
cd 路径

# 4. 搜索文本
rg 关键词

# 5. 查看 PCI 设备
lspci -nn

# 6. 查看指定 PCI 设备详细信息
lspci -vv -d 1234:1337

# 7. 查看内核日志
dmesg

# 8. 实时看内核日志
dmesg -w

# 9. 查看内存
free -h

# 10. 查看磁盘空间
df -h

# 11. 查看块设备
lsblk

# 12. 查看进程
ps aux

# 13. 实时看进程/CPU
top

# 14. 查看挂载
mount

# 15. 查看 CPU
cat /proc/cpuinfo

# 16. 查看内存细节
cat /proc/meminfo

# 17. 查看 PCI sysfs 设备
ls /sys/bus/pci/devices/

# 18. 读取设备 vendor id
cat /sys/bus/pci/devices/0000:00:04.0/vendor

# 19. 读物理地址
devmem 0xfea00000 32

# 20. 查看文件类型
file 文件名
```

## 9. 安全提醒

这些命令相对安全：

```text
lspci
dmesg
cat /proc/...
cat /sys/...
free
df
ps
top
lsblk
```

这些命令要小心：

```text
devmem 写地址
setpci 写配置空间
kill -9
rmmod
insmod
mount/umount
```

原则：

```text
先读，后写。
先确认地址，再 devmem。
先看 dmesg，再猜问题。
不确定时，把命令贴出来问清楚再执行。
```
