# 所有产物进入build/。本目录不修改QEMU/kernel ABI，只复用正式算子。
CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
CPPFLAGS += -I../gpgpu-runtime/include -I../include/uapi -D_GNU_SOURCE
OPS := ../gpgpu-ops
HEADERS := $(wildcard include/*.h ../gpgpu-ops/include/*.h ../include/compute/*.h) qwen_storage.h
SOURCES := llm.c layout.c asset.c qwen_asset.c hash.c qwen_storage.c
RUNTIME := ../gpgpu-runtime/gpgpu_runtime.c
all: build/libgpgpu_llm.a build/asset-test build/gpgpu-tiny-test build/qwen-asset-test build/gpgpu-qwen-test build/gpgpu-qwen-full
build:
	mkdir -p $@
$(OPS)/build/libgpgpu_ops.a: FORCE
	$(MAKE) -C $(OPS) all
build/%.o: %.c $(HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -c $< -o $@
build/libgpgpu_llm.a: $(SOURCES:%.c=build/%.o)
	$(AR) rcs $@ $^
build/asset-test: tests/asset-test.c layout.c asset.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -lm -o $@
build/gpgpu-tiny-test: tests/gpgpu-tiny-test.c $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -pthread -lm -o $@
build/qwen-asset-test: tests/qwen-asset-test.c qwen_asset.c hash.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -lm -o $@
build/gpgpu-qwen-test: tests/gpgpu-qwen-test.c $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -pthread -lm -o $@
check: all
	python3 tools/tiny_reference.py
	./build/asset-test build/tiny-1.bin
	python3 tests/test_acceptance.py
	python3 tests/test_qwen_full_acceptance.py
	python3 -B tests/test_qwen_full_fixture.py
.PHONY: all check

FORCE:
.PHONY: FORCE

# 真实资产是可重建的大型外部输入，和无需下载模型的普通check分开。
# 先按scripts/准备阶段5B参考环境.sh与导出/reference步骤准备build资产。
check-qwen: all
	build/reference-venv/bin/python tests/test_qwen_assets.py
	python3 tests/test_qwen_acceptance.py
.PHONY: check-qwen

build/gpgpu-qwen-full: tests/gpgpu-qwen-full.c $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $^ -pthread -lm -o $@

# 有大资产/允许sanitizer的host分别显式运行，不能缺依赖便静默跳过。
check-qwen-full: all
	python3 -B tests/test_qwen_full_assets.py
check-lifetime:
	python3 -B tests/test_qwen_lifetime.py
.PHONY: check-qwen-full check-lifetime
