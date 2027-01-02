// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
#pragma once
#include <stdint.h>
#include <string.h>
// 网格着色器写了哪些 user(locn)：客体代码区 SPH 的 OMAP（0x36 起每个属性一个半字节），再并上逐图元 SPH（控制段 +0x64 偏移、+0x68 第 7 位置位时有）；
//   同 graphics/tools/direct/dsh/MeshStage.cs Info / SphOutputs。网格的反射 json 不记这个，管线要在送编译前就知道缺不缺。返回 1 = *mask 有效，0 = 认不出
static int dm_mesh_user_out(const uint8_t *ctl, uint32_t nctl, const uint8_t *code, uint32_t ncode, uint32_t *mask) {
    if (!ctl || !code || nctl < 0x6c || ncode < 0x80) return 0;
    uint32_t at = 0, m = 0; if (ctl[0x68] & 0x80) memcpy(&at, ctl + 0x64, 4);
    if (at > ncode - 0x80) return 0;
    for (int w = 0; w < (at ? 2 : 1); w++) for (int n = 0; n < 32; n++) if (code[(w ? at : 0) + 0x36 + n / 2] >> (4 * (n & 1)) & 0xf) m |= 1u << n;
    *mask = m; return 1;
}
