/* SPDX-License-Identifier: MIT */
/* 与基线共用同一只读profile观察器，只有这一构建额外开启因果范围裁剪。
 * 计时包含观察开销，长输入仍遵守原14400秒预算。 */
#define CHAT_PROFILE_CAUSAL 1
#include "engine_profile.c"
