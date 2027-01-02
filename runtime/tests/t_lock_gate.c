// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 爭鎖短自旋的兩道閘（runtime/include/s2a_lock_gate.h）。期望按語義手寫：
//   ① 有人排隊就不自旋，排隊的走了又可以 ② 同一把鎖緊接著第 4 次要去排隊，睡過一次後重新計 ③ 換鎖、中間有別的系統呼叫、隔太久：重新計
//   ④ 時鐘倒退不當同一輪 ⑤ 分桶計數進出平衡，碰撞的桶要兩個都走才清零
//   反證：把 S2A_LOCK_STREAK 調大 → ② 紅；s2a_lock_gate_ok 不查佇列 → ① 紅
#include "../include/s2a_lock_gate.h"
#include <stdio.h>
static int n, bad;
#define CHECK(c, ...) do { n++; if (!(c)) { bad++; printf("✗ "); printf(__VA_ARGS__); putchar('\n'); } } while (0)
enum { GAP = 20000 };
int main(void) {
    static s2a_lock_queue q; const uint64_t A = 0x10000100, B = 0x10000200; s2a_lock_gate g = {0};
    CHECK(s2a_lock_bucket(A) != s2a_lock_bucket(B), "測試用的兩個地址要在不同的桶");
    s2a_lock_queue_add(&q, A, 1);
    CHECK(!s2a_lock_gate_ok(&g, &q, A, 1, 100, GAP), "① A 有人排隊，不該自旋");
    CHECK(s2a_lock_gate_ok(&g, &q, B, 1, 100, GAP), "① B 沒人排隊，可以自旋");
    s2a_lock_queue_add(&q, A, -1);
    CHECK(s2a_lock_gate_ok(&g, &q, A, 2, 100, GAP), "① 排隊的走了，可以自旋");
    uint64_t seq = 10, t = 1000;
    for (int i = 0; i < 3; i++, seq++, t += 5000) { CHECK(s2a_lock_gate_ok(&g, &q, A, seq, t, GAP), "② 第 %d 次可以自旋", i + 1); s2a_lock_gate_won(&g, A, seq, t); }
    CHECK(!s2a_lock_gate_ok(&g, &q, A, seq, t, GAP), "② 緊接著第 4 次要去排隊");
    s2a_lock_gate_slept(&g); seq++;
    CHECK(s2a_lock_gate_ok(&g, &q, A, seq, t, GAP), "② 睡過一次後重新計");
    for (int k = 0; k < 4; k++) {
        g = (s2a_lock_gate){0}; seq = 100; t = 1000000;
        for (int i = 0; i < 3; i++, seq++, t += 10) { s2a_lock_gate_ok(&g, &q, A, seq, t, GAP); s2a_lock_gate_won(&g, A, seq, t); }
        int ok = k == 0 ? s2a_lock_gate_ok(&g, &q, B, seq, t, GAP) : k == 1 ? s2a_lock_gate_ok(&g, &q, A, seq + 1, t, GAP) : k == 2 ? s2a_lock_gate_ok(&g, &q, A, seq, t + GAP + 11, GAP) : s2a_lock_gate_ok(&g, &q, A, seq, 5, GAP);
        static const char *w[] = {"③ 換了鎖", "③ 中間有別的系統呼叫", "③ 隔太久", "④ 時鐘倒退"};
        CHECK(ok, "%s：應重新計、可以自旋", w[k]);
    }
    uint64_t C = A + 4; while (s2a_lock_bucket(C) != s2a_lock_bucket(A)) C += 4;
    s2a_lock_queue_add(&q, A, 1); s2a_lock_queue_add(&q, C, 1); s2a_lock_queue_add(&q, A, -1);
    CHECK(s2a_lock_queued(&q, A), "⑤ 同桶還有 C 在等"); s2a_lock_queue_add(&q, C, -1);
    int left = 0; for (int i = 0; i < S2A_LOCK_BUCKETS; i++) left += q.n[i] != 0;
    CHECK(!left, "⑤ 都走了應全部歸零，還有 %d 桶", left);
    printf("%s t_lock_gate：%d 項，%d 項不過\n", bad ? "✗" : "✓", n, bad);
    return bad != 0;
}
