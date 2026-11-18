# 所有产物进入build/。本目录不修改QEMU/kernel ABI，只复用正式算子。
CC ?= cc
CFLAGS ?= -std=c11 -O2 -Wall -Wextra -Werror
CPPFLAGS += -I../gpgpu-runtime/include -I../include/uapi -D_GNU_SOURCE
OPS := ../gpgpu-ops
HEADERS := $(wildcard include/*.h ../gpgpu-ops/include/*.h ../include/compute/*.h) qwen_storage.h
SOURCES := llm.c layout.c asset.c qwen_asset.c hash.c qwen_storage.c
RUNTIME := ../gpgpu-runtime/gpgpu_runtime.c
all: build/libgpgpu_llm.a build/asset-test build/gpgpu-tiny-test build/qwen-asset-test build/gpgpu-qwen-test build/gpgpu-qwen-full build/gpgpu-qwen-managed build/gpgpu-qwen-bench build/gpgpu-prefetch-start-life build/gpgpu-direct-tiny-test build/gpgpu-llm-recovery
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
check: all build/llm-control-test
	python3 tools/tiny_reference.py
	./build/asset-test build/tiny-1.bin
	./build/llm-allocation-test build/tiny-1.bin
	./build/llm-control-test
	python3 tests/test_acceptance.py
	python3 tests/test_qwen_full_acceptance.py
	python3 -B tests/test_qwen_performance.py
	python3 -B tests/test_qwen_recovery_acceptance.py
	python3 -B tests/test_stage5_evidence.py
	python3 -B tests/test_qwen_full_fixture.py
	python3 -B tests/test_review_acceptance.py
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

# 新诊断入口与原数值/布局测试同时编译；实际运行仍须独立guest，不在host假跑GPU。
build/gpgpu-qwen-managed build/gpgpu-qwen-bench build/gpgpu-prefetch-start-life build/gpgpu-direct-tiny-test: build/%: tests/%.c $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a $(HEADERS) ../gpgpu-runtime/include/gpgpu.h | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a -pthread -lm -o $@
# 两个入口复用既有oracle的C源码，变更oracle也须重编；不把它再次独立链接。
build/gpgpu-qwen-bench: tests/gpgpu-qwen-full.c
build/gpgpu-direct-tiny-test: tests/gpgpu-tiny-test.c

# 模型级故障/恢复使用真实runtime；同一源码部署普通与诊断guest。
build/gpgpu-llm-recovery: tests/gpgpu-llm-recovery.c $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a $(HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a -pthread -lm -o $@

# 仅在独立测试ELF链接时替换calloc，不向产品API添加分配故障开关。
build/llm-allocation-test: tests/llm-allocation-test.c $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a $(HEADERS) | build
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(SOURCES) $(RUNTIME) $(OPS)/build/libgpgpu_ops.a -Wl,--wrap=calloc,--wrap=gpgpuGetComputeInfo -pthread -lm -o $@
check: build/llm-allocation-test

# 直接测产品层执行器的成功/失败剖析与长prefill分片，不需要真实资产或GPU。
build/llm-control-test: tests/llm-control-test.c llm.c $(HEADERS) $(OPS)/stream.c | build
	$(CC) $(CPPFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections $< $(OPS)/stream.c -Wl,--gc-sections -pthread -lm -o $@
