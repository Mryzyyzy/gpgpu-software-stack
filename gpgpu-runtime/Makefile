# runtime 只依赖 libc、pthread 和 KMD 的公开 UAPI 头文件。
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wextra -Werror
CFLAGS += -Iinclude -I../gpgpu-kmd/include/uapi -I../include/uapi -D_GNU_SOURCE
LDLIBS += -pthread
TRANSPORT ?= accel
ifeq ($(TRANSPORT),legacy)
SOURCE := gpgpu_runtime_legacy.c
CFLAGS += -DGPGPU_RUNTIME_LEGACY
else ifeq ($(TRANSPORT),accel)
SOURCE := gpgpu_runtime.c
else
$(error TRANSPORT 只能为 accel 或 legacy，不自动降级)
endif

all: gpgpu-smoke
ifeq ($(TRANSPORT),accel)
# managed只属于正式accel路径；host构建不自动运行，功能验收必须在replay/HMM guest。
all: gpgpu-managed-test
.PHONY: gpgpu-managed-test
gpgpu-managed-test: gpgpu_runtime_accel.o tests/gpgpu-managed-test.c include/gpgpu.h
	$(CC) $(CFLAGS) $< tests/gpgpu-managed-test.c $(LDLIBS) -o $@
endif

.PHONY: check
check: gpgpu-completion-test gpgpu-managed-api-test gpgpu-values-test gpgpu-legacy-extension-test gpgpu-launch-cache-test
	./gpgpu-completion-test
	./gpgpu-managed-api-test
	./gpgpu-values-test
	./gpgpu-launch-cache-test
	./gpgpu-legacy-extension-test
	./gpgpu-bind-failure-test

gpgpu-legacy-extension-test: tests/gpgpu-legacy-extension-test.c gpgpu_runtime_legacy.c include/gpgpu.h
	$(CC) $(CFLAGS) -DGPGPU_RUNTIME_LEGACY $< gpgpu_runtime_legacy.c $(LDLIBS) -o $@

gpgpu-values-test: tests/gpgpu-values-test.c gpgpu_runtime.c include/gpgpu.h ../include/uapi/drm/gpgpu_accel.h
	$(CC) $(CFLAGS) $< $(LDLIBS) -o $@

gpgpu-launch-cache-test: tests/gpgpu-launch-cache-test.c gpgpu_runtime.c include/gpgpu.h ../include/uapi/drm/gpgpu_accel.h
	$(CC) $(CFLAGS) $< $(LDLIBS) -o $@

gpgpu-completion-test: tests/gpgpu-completion-test.c gpgpu_runtime.c include/gpgpu.h ../include/uapi/drm/gpgpu_accel.h
	$(CC) $(CFLAGS) $< $(LDLIBS) -o $@

.PHONY: FORCE
FORCE:
# 用户会在宿主与 Buildroot CC 之间切换；小运行时强制重编，避免复用错误 libc 的 .o。
gpgpu_runtime_$(TRANSPORT).o: $(SOURCE) include/gpgpu.h ../include/uapi/drm/gpgpu_accel.h FORCE
	$(CC) $(CFLAGS) -c $< -o $@

.PHONY: gpgpu-smoke
gpgpu-smoke: gpgpu_runtime_$(TRANSPORT).o tests/gpgpu-smoke.c include/gpgpu.h
	$(CC) $(CFLAGS) $< tests/gpgpu-smoke.c $(LDLIBS) -o $@

clean:
	rm -f gpgpu-launch-cache-test
	rm -f gpgpu_runtime.o gpgpu_runtime_accel.o gpgpu_runtime_legacy.o gpgpu-smoke gpgpu-completion-test gpgpu-managed-api-test gpgpu-managed-test gpgpu-values-test gpgpu-legacy-extension-test gpgpu-bind-failure-test

# 检查公开managed接口的错误/部分成功契约；真实迁移仍须guest。
gpgpu-managed-api-test: tests/gpgpu-managed-api-test.c gpgpu_runtime.c include/gpgpu.h ../include/uapi/drm/gpgpu_accel.h
	$(CC) $(CFLAGS) $< $(LDLIBS) -o $@

# 已接受VM_BIND的错误fence必须终止runtime；ENOMEM准入拒绝允许调用方重试。
gpgpu-bind-failure-test: tests/gpgpu-bind-failure-test.c gpgpu_runtime.c include/gpgpu.h
	$(CC) $(CPPFLAGS) $(CFLAGS) $< -pthread -o $@
check: gpgpu-bind-failure-test
