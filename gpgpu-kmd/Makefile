# 这个文件有两种角色：
# 1. 直接执行 make 时，它是给开发者使用的构建入口；
# 2. Linux Kbuild 再次读取本文件时，它描述 gpgpu.ko 由哪些源文件组成。
# KERNELRELEASE 只会由 Kbuild 设置，用它可以避免两类规则互相干扰。
ifneq ($(KERNELRELEASE),)

# 以下部分由 Linux Kbuild 读取。不依赖 CONFIG_GPGPU，因此无需修改 Linux 源码或 .config。
ccflags-y += -I$(src)
obj-m += gpgpu.o
gpgpu-y := gpgpu_drv.o gpgpu_queue.o gpgpu_irq.o gpgpu_bo.o gpgpu_dma.o \
	gpgpu_debugfs.o gpgpu_trace.o

else

# KDIR 是已经配置并编译过的 Linux 输出目录。内核采用 O=build 后，
# 这里应指向 linux-7.2/build，而不是干净的 Linux 源码目录。
KDIR ?= /home/yzy/work/gpgpu/linux-7.2/build

# KDIR 可能是内核源码目录，也可能是 O=build 输出目录。后者通常有 source ->
# Linux 源码的链接；生成 clangd 数据库时需要从源码树找到官方转换脚本。
KERNEL_SRC ?= $(if $(wildcard $(KDIR)/scripts/clang-tools/gen_compile_commands.py),$(KDIR),$(KDIR)/source)

# MO= 是 Linux Kbuild 提供的“外部模块输出目录”参数。
# 所有 .o、.cmd、.mod.c、Module.symvers、gpgpu.ko 都会放在这里，源码目录保持整洁。
BUILD_DIR ?= $(CURDIR)/build
BUILD_DIR := $(abspath $(BUILD_DIR))

.PHONY: all modules compile_commands clean help

all: modules

modules:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" MO="$(BUILD_DIR)" modules

# Kbuild 的真实编译参数藏在 build/.gpgpu_*.o.cmd 中。这个目标将它们转换为
# clangd 能读取的 compile_commands.json，从而让“转到定义/查找引用”理解内核头文件。
compile_commands: modules
	python3 "$(KERNEL_SRC)/scripts/clang-tools/gen_compile_commands.py" \
		-d "$(BUILD_DIR)" -o "$(BUILD_DIR)/compile_commands.json" "$(BUILD_DIR)"

# 只清理 build/ 中由 Kbuild 生成的文件，绝不删除驱动源文件。
clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" MO="$(BUILD_DIR)" clean

help:
	@printf '%s\n' \
	  '构建模块：make KDIR=/path/to/linux/build' \
	  '生成 clangd 索引：make KDIR=/path/to/linux/build compile_commands' \
	  '自定义输出：make KDIR=/path/to/linux/build BUILD_DIR=/path/to/output' \
	  '清理输出：make KDIR=/path/to/linux/build clean'

endif
