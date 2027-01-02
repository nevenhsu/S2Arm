// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// ArbitrateLock 短自旋的兩道閘（純 C，單測 runtime/tests/t_lock_gate.c；做法參考 nxnative ef1b0ec72，MIT）。
// 為什麼：自旋的執行緒不在等待佇列裡，放鎖的一方看不到它，把鎖字清零而不是交給它；它回用戶態搶輸了又立刻回來自旋。
//   多條執行緒搶同一把短鎖時，幾個核一起空轉，搶不到的那條可以餓上幾十毫秒（來源讀數：5 條搶一把鎖，最長等 100 ms，CPU 474%）。
// ① 這把鎖已經有人在排隊：放鎖會直接交給排隊的，自旋贏不了 → 也去排隊。計數按地址分桶，碰撞只會多睡一次，不會出錯
// ② 同一把鎖連續自旋成功 S2A_LOCK_STREAK 次、中間沒有別的系統呼叫、又緊接著回來：一直搶輸 → 去排隊，恢復按優先級、先到先得
#pragma once
#include <stdatomic.h>
#include <stdint.h>

enum { S2A_LOCK_BUCKETS = 64, S2A_LOCK_STREAK = 3 };
typedef struct { uint64_t addr, seq, ret; uint8_t streak; } s2a_lock_gate;   // 每條執行緒一份：上次自旋成功的鎖、當時的系統呼叫序號、回去的時刻、連續次數
typedef struct { _Atomic uint32_t n[S2A_LOCK_BUCKETS]; } s2a_lock_queue;     // 各桶排隊等鎖的人數：持全域鎖改，不持鎖讀
static inline unsigned s2a_lock_bucket(uint64_t a) { uint64_t x = a >> 2; return (unsigned)((x ^ (x >> 6) ^ (x >> 12)) & (S2A_LOCK_BUCKETS - 1)); }
static inline void s2a_lock_queue_add(s2a_lock_queue *q, uint64_t addr, int d) {
    _Atomic uint32_t *p = &q->n[s2a_lock_bucket(addr)];
    atomic_store_explicit(p, atomic_load_explicit(p, memory_order_relaxed) + (uint32_t)d, memory_order_relaxed);
}
static inline int s2a_lock_queued(const s2a_lock_queue *q, uint64_t addr) { return atomic_load_explicit(&q->n[s2a_lock_bucket(addr)], memory_order_relaxed) != 0; }
// 這次可不可以自旋。seq：本執行緒的系統呼叫序號（含這一次）；gap：兩次之間隔多久還算同一輪
static inline int s2a_lock_gate_ok(s2a_lock_gate *g, const s2a_lock_queue *q, uint64_t addr, uint64_t seq, uint64_t now, uint64_t gap) {
    if (s2a_lock_queued(q, addr)) return 0;
    if (g->addr != addr || g->seq + 1 != seq || now < g->ret || now - g->ret > gap) g->streak = 0;
    return g->streak < S2A_LOCK_STREAK;
}
static inline void s2a_lock_gate_won(s2a_lock_gate *g, uint64_t addr, uint64_t seq, uint64_t now) { g->addr = addr; g->seq = seq; g->ret = now; g->streak++; }   // 自旋等到鎖字變了
static inline void s2a_lock_gate_slept(s2a_lock_gate *g) { g->addr = 0; g->streak = 0; }
