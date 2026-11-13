# 树内与树外共用对象列表，外部构建仅生成一个同名模块。
ifneq ($(KERNELRELEASE),)
ccflags-y += -I$(src)/../include/uapi -I$(src)
ifneq ($(KBUILD_EXTMOD),)
obj-m += gpgpu_accel.o
else
obj-$(CONFIG_DRM_ACCEL_GPGPU) += gpgpu_accel.o
endif
gpgpu_accel-y := gpgpu_drv.o gpgpu_gem.o gpgpu_prime.o gpgpu_sched.o gpgpu_vm.o gpgpu_debugfs.o gpgpu_userptr.o
else
KDIR ?= /home/yzy/work/gpgpu/linux-7.2/build
KERNEL_SRC ?= $(if $(wildcard $(KDIR)/scripts/clang-tools/gen_compile_commands.py),$(KDIR),$(KDIR)/source)
BUILD_DIR ?= $(CURDIR)/build
BUILD_DIR := $(abspath $(BUILD_DIR))
.PHONY: all modules compile_commands clean
all: modules
modules:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" MO="$(BUILD_DIR)" modules
compile_commands: modules
	python3 "$(KERNEL_SRC)/scripts/clang-tools/gen_compile_commands.py" \
		-d "$(BUILD_DIR)" -o "$(BUILD_DIR)/compile_commands.json" "$(BUILD_DIR)"
clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" MO="$(BUILD_DIR)" clean
endif
