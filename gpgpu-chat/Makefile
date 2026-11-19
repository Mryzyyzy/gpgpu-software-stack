# 所有产物独立放build；产品与fake/tiny测试分别链接，避免CPU回退混进演示。
CC ?= cc
PYTHON ?= ../gpgpu-llm/build/reference-venv/bin/python
CFLAGS ?= -std=c11 -O2 -g -Wall -Wextra -Werror
CPPFLAGS += -D_GNU_SOURCE -I../gpgpu-runtime/include -I../include/uapi
LLM := ../gpgpu-llm
COMMON := ../gpgpu-runtime/gpgpu_runtime.c ../gpgpu-ops/operators.c ../gpgpu-ops/stream.c ../gpgpu-ops/quantize.c $(addprefix $(LLM)/,llm.c layout.c asset.c qwen_asset.c hash.c qwen_storage.c)
# 接口头也是真实构建依赖；UAPI/runtime布局改动时不能复用旧ELF。
HEADERS := $(wildcard include/*.h $(LLM)/include/*.h ../gpgpu-ops/include/*.h ../include/compute/*.h ../gpgpu-runtime/include/*.h ../include/uapi/drm/*.h ../include/hw/*.h) $(LLM)/qwen_storage.h
BUILD_DIR ?= build
all: $(BUILD_DIR)/gpgpu-chat-worker
all: $(BUILD_DIR)/gpgpu-chat-numeric
all: $(BUILD_DIR)/gpgpu-chat-worker-verified $(BUILD_DIR)/gpgpu-chat-worker-snapshot
all: $(BUILD_DIR)/gpgpu-chat-worker-tiny
all: $(BUILD_DIR)/gpgpu-chat-numeric-profile
all: $(BUILD_DIR)/gpgpu-chat-worker-causal $(BUILD_DIR)/gpgpu-chat-worker-verified-causal $(BUILD_DIR)/gpgpu-chat-numeric-causal
all: $(BUILD_DIR)/gpgpu-chat-worker-pooled $(BUILD_DIR)/gpgpu-chat-worker-verified-pooled $(BUILD_DIR)/gpgpu-launch-cache-guest
$(BUILD_DIR)/gpgpu-chat-worker-pooled: worker.c engine.c engine_pooled.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) worker.c engine.c engine_pooled.c $(COMMON) -Wl,--wrap=chat_engine_open -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-worker-verified-pooled: worker.c engine.c tests/engine_verify.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DCHAT_VERIFY_CAUSAL=1 -DCHAT_VERIFY_POOLED=1 worker.c engine.c tests/engine_verify.c $(COMMON) -Wl,--wrap=chat_engine_open,--wrap=chat_engine_step,--wrap=chat_engine_reset,--wrap=chat_engine_close -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-launch-cache-guest: tests/gpgpu-launch-cache-guest.c ../gpgpu-runtime/gpgpu_runtime.c ../gpgpu-ops/operators.c ../gpgpu-ops/quantize.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< ../gpgpu-runtime/gpgpu_runtime.c ../gpgpu-ops/operators.c ../gpgpu-ops/quantize.c -pthread -lm -o "$@"
$(BUILD_DIR):
	mkdir -p "$@"
$(BUILD_DIR)/gpgpu-chat-worker: worker.c engine.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) worker.c engine.c $(COMMON) -pthread -lm -o "$@"
$(BUILD_DIR)/worker-fake: worker.c tests/engine_fake.c $(LLM)/hash.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) worker.c tests/engine_fake.c $(LLM)/hash.c -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-numeric: tests/gpgpu-chat-numeric.c engine.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< engine.c $(COMMON) -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-worker-verified: worker.c engine.c tests/engine_verify.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) worker.c engine.c tests/engine_verify.c $(COMMON) -Wl,--wrap=chat_engine_open,--wrap=chat_engine_step,--wrap=chat_engine_reset,--wrap=chat_engine_close -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-worker-snapshot: worker.c engine.c tests/engine_snapshot.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) worker.c engine.c tests/engine_snapshot.c $(COMMON) -Wl,--wrap=chat_engine_open -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-worker-tiny: worker.c tests/engine_tiny.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) worker.c tests/engine_tiny.c $(COMMON) -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-numeric-profile: tests/gpgpu-chat-numeric.c engine.c tests/engine_profile.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< engine.c tests/engine_profile.c $(COMMON) -Wl,--wrap=chat_engine_open,--wrap=chat_engine_step -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-worker-causal: worker.c engine.c tests/engine_causal.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) worker.c engine.c tests/engine_causal.c $(COMMON) -Wl,--wrap=chat_engine_open -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-worker-verified-causal: worker.c engine.c tests/engine_verify.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -DCHAT_VERIFY_CAUSAL=1 worker.c engine.c tests/engine_verify.c $(COMMON) -Wl,--wrap=chat_engine_open,--wrap=chat_engine_step,--wrap=chat_engine_reset,--wrap=chat_engine_close -pthread -lm -o "$@"
$(BUILD_DIR)/gpgpu-chat-numeric-causal: tests/gpgpu-chat-numeric.c engine.c tests/engine_causal_profile.c tests/engine_profile.c $(COMMON) $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< engine.c tests/engine_causal_profile.c $(COMMON) -Wl,--wrap=chat_engine_open,--wrap=chat_engine_step -pthread -lm -o "$@"
$(BUILD_DIR)/attention-bounds-test: tests/attention-bounds-test.c $(LLM)/llm.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections $< -Wl,--gc-sections -pthread -lm -o "$@"
$(BUILD_DIR)/worker-publication-test: tests/worker-publication-test.c worker.c $(LLM)/hash.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LLM)/hash.c -pthread -lm -o "$@"
$(BUILD_DIR)/verify-metric-test: tests/verify-metric-test.c tests/engine_verify.c $(LLM)/hash.c $(HEADERS) | $(BUILD_DIR)
	$(CC) $(CPPFLAGS) $(CFLAGS) $< $(LLM)/hash.c -pthread -lm -o "$@"
check: all $(BUILD_DIR)/worker-fake $(BUILD_DIR)/attention-bounds-test $(BUILD_DIR)/worker-publication-test $(BUILD_DIR)/verify-metric-test
	$(BUILD_DIR)/attention-bounds-test
	$(BUILD_DIR)/worker-publication-test
	$(BUILD_DIR)/verify-metric-test
	$(PYTHON) -B -m unittest discover -s tests -p 'test_*.py' -v
.PHONY: all check
