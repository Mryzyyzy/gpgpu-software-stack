# 所有产物进入build/。本目录不修改QEMU/kernel ABI，只复用正式算子。
CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
CPPFLAGS += -I../gpgpu-runtime/include -I../include/uapi -D_GNU_SOURCE
OPS := ../gpgpu-ops
HEADERS := $(wildcard include/*.h ../gpgpu-ops/include/*.h ../include/compute/*.h)
SOURCES := llm.c layout.c asset.c
RUNTIME := ../gpgpu-runtime/gpgpu_runtime.c
all: build/libgpgpu_llm.a build/asset-test build/gpgpu-tiny-test
build:
	mkdir -p $@
$(OPS)/build/libgpgpu_ops.a: FORCE
	$(MAKE) -C $(OPS) all
build/%.o: %.c $(HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
build/libgpgpu_llm.a: build/llm.o build/layout.o build/asset.o
	$(AR) rcs $@ $^
build/asset-test: tests/asset-test.c layout.c asset.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -lm -o $@
build/gpgpu-tiny-test: tests/gpgpu-tiny-test.c $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -pthread -lm -o $@
check: all
	python3 tools/tiny_reference.py
	./build/asset-test build/tiny-1.bin
	python3 tests/test_acceptance.py
.PHONY: all check

FORCE:
.PHONY: FORCE
