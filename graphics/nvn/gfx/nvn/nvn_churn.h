// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 最近反覆「放掉又新建」的貼圖形狀（純 C，單測 graphics/nvn/tests/t_nvn_churn.c）。放掉一張記一次；同一形狀在視窗內放掉過 NVN_CHURN_HOT 次就算熱，
//   接下來新建同形狀的才值得放進回收堆（獨占一塊堆，比精確分配多佔一點）。直接對映、撞位時舊的那筆讓出：漏記只是少一次重用，不影響正確性。呼叫方加鎖
#pragma once
#include <stdint.h>
enum { NVN_CHURN_N = 256, NVN_CHURN_HOT = 2 };
typedef struct { uint64_t key, t; uint32_t n; } nvn_churn_ent;
typedef struct { nvn_churn_ent e[NVN_CHURN_N]; } nvn_churn;
// 形狀的鍵，不會是 0（0 = 空位）
static inline uint64_t nvn_churn_key(const uint32_t *v, int n) {
    uint64_t h = 14695981039346656037ull;
    for (int i = 0; i < n; i++) h = (h ^ v[i]) * 1099511628211ull;
    h ^= h >> 32;
    return h ? h : 1;
}
static inline void nvn_churn_note(nvn_churn *c, uint64_t key, uint64_t now, uint64_t window) {
    nvn_churn_ent *e = &c->e[key % NVN_CHURN_N];
    if (e->key != key || now - e->t > window) { e->key = key; e->n = 0; }
    e->t = now; if (e->n < UINT32_MAX) e->n++;
}
static inline int nvn_churn_hot(const nvn_churn *c, uint64_t key, uint64_t now, uint64_t window) {
    const nvn_churn_ent *e = &c->e[key % NVN_CHURN_N];
    return e->key == key && now - e->t <= window && e->n >= NVN_CHURN_HOT;
}
