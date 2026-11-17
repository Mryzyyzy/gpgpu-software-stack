# 所有新产物进入build/，不会在源码目录留下.o或测试二进制。
HEADERS := $(wildcard ../include/compute/*.h)
CC ?= cc
AR ?= ar
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
QEMU := ../../qemu-camp-2026-exper-Mryzyyzy
all: build/contract-test build/emit-package build/math-contract-test build/libgpgpu_ops.a build/runtime-range-test
build:
	mkdir -p $@
build/contract-test: tests/contract-test.c contract.c include/gpgpu_ops.h ../include/compute/gpgpu_kernel_abi.h $(HEADERS) | build
	$(CC) $(CFLAGS) contract.c $< -o $@
build/emit-package: tests/emit-package.c $(HEADERS) | build
	$(CC) $(CFLAGS) $< -o $@
build/math-contract-test: tests/math-contract-test.c ../include/compute/gpgpu_kernel_abi.h $(HEADERS) | build
	$(CC) $(CFLAGS) $< -o $@
build/contract.o: contract.c include/gpgpu_ops.h $(HEADERS) | build
	$(CC) $(CFLAGS) -c $< -o $@
build/libgpgpu_ops.a: build/operators.o build/contract.o build/quantize.o build/stream.o build/chains.o
	$(AR) rcs $@ $^
build/operators.o: operators.c include/gpgpu_operator.h $(HEADERS) | build
	$(CC) $(CFLAGS) -c $< -o $@
build/runtime-range-test: tests/runtime-range-test.c ../gpgpu-runtime/gpgpu_runtime.c ../gpgpu-runtime/include/gpgpu.h | build
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I../include/uapi -I../gpgpu-runtime/include $< -pthread -o $@
check: all build/stream-plan-test
	./build/stream-plan-test
	python3 tests/check_stream.py
	./build/runtime-range-test
	python3 tests/emit_operator_vectors.py
	python3 tests/build_operators.py
	python3 tests/build_stream.py
	python3 tests/build_kernels.py
	./build/math-contract-test
	cmp ../include/compute/gpgpu_stream_abi.h $(QEMU)/hw/gpgpu/gpgpu_stream_abi.h
	cmp ../include/compute/gpgpu_stream_bodies.h $(QEMU)/hw/gpgpu/gpgpu_stream_bodies.h
	cmp ../include/compute/gpgpu_operator_abi.h $(QEMU)/hw/gpgpu/gpgpu_operator_abi.h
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
	python3 tests/device_operators.py
	python3 tests/device_stream.py
	python3 tests/device_full_qwen.py
.PHONY: check-device

build/%.o: %.c include/gpgpu_stream.h $(HEADERS) | build
	$(CC) $(CFLAGS) -c $< -o $@

# 链接真实runtime但不打开设备；纯规划门禁与实际guest内存计数分开。
build/stream-plan-test: tests/stream-plan-test.c build/libgpgpu_ops.a ../gpgpu-runtime/gpgpu_runtime.c | build
	$(CC) $(CFLAGS) -D_GNU_SOURCE -I../include/uapi -I../gpgpu-runtime/include $< ../gpgpu-runtime/gpgpu_runtime.c build/libgpgpu_ops.a -pthread -lm -o $@
