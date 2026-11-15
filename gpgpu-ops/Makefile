# 所有新产物进入build/，不会在源码目录留下.o或测试二进制。
CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
QEMU := ../../qemu-camp-2026-exper-Mryzyyzy
all: build/contract-test build/emit-package build/math-contract-test
build:
	mkdir -p $@
build/contract-test: tests/contract-test.c contract.c include/gpgpu_ops.h ../include/compute/gpgpu_kernel_abi.h ../include/compute/gpgpu_kernel_bodies.h | build
	$(CC) $(CFLAGS) contract.c $< -o $@
build/emit-package: tests/emit-package.c ../include/compute/gpgpu_kernel_abi.h | build
	$(CC) $(CFLAGS) $< -o $@
build/math-contract-test: tests/math-contract-test.c ../include/compute/gpgpu_kernel_abi.h ../include/compute/gpgpu_kernel_bodies.h | build
	$(CC) $(CFLAGS) $< -o $@
check: all
	python3 tests/build_kernels.py
	./build/math-contract-test
	cmp ../include/compute/gpgpu_kernel_abi.h $(QEMU)/hw/gpgpu/gpgpu_kernel_abi.h
	cmp ../include/hw/gpgpu_abi_v7.h $(QEMU)/hw/gpgpu/gpgpu_abi_v7.h
	./build/contract-test
	./build/emit-package > build/demo-add1.bin
	python3 tests/check_formats.py
.PHONY: all check
# 与host纯格式检查分开，需要实际已构建QEMU。
check-device:
	python3 tests/check_device.py
	python3 tests/device_compute.py
.PHONY: check-device
