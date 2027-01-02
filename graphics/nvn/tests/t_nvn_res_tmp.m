// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 上傳用的短命緩衝自己的駐留集（DM_NVN_RES_TMP，nvn_mtl.m res_add_tmp / res_commit；做法參考 nxnative e238f9e64，MIT）。期望按語義手寫：
//   開（Metal 4）：① 短命緩衝只在小集合、長駐緩衝只在大集合 ② 只進出短命緩衝時大集合一次都不 commit、小集合 commit 兩次
//                 ③ 移出後兩個集合都沒有它，登記表也沒有 ④ 同一批裡兩種都有：各 commit 一次 ⑤ 加了又在提交前移出：不留在任何集合
//   關，或 Metal 3：沒有小集合，短命緩衝照舊在大集合
//   反證：res_add_tmp 不標記 → ①② 紅；res_commit 兩種都寫進 g_res → ① 紅
#include "nvn_mtl_view.h"   // nvn_mtl.m 的聲明視圖（tools/nvn_mtl_view.py），鏈 $(NVN_MTL_VIEW_LIB)

static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int good_ = !!(c); failures += !good_; printf("%s ", good_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static id<MTLBuffer> mk(void) { id<MTLBuffer> b = [g_dev newBufferWithLength:65536 options:MTLResourceStorageModeShared]; REQUIRE(b); return b; }
static void counts(uint64_t *big, uint64_t *tmp) { *big = atomic_exchange(&g_rs_big_commits, 0); *tmp = atomic_exchange(&g_rs_tmp_commits, 0); }

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(60);
        setenv("DM_PSO_MANIFEST", "off", 1); setenv("DM_PSO_ARCHIVE", "0", 1);
        mtl_init(); res_commit();
        const char *e = getenv("DM_NVN_RES_TMP"); int on = e && !strcmp(e, "1") && !g_m3;
        printf("DEVICE %s backend=Metal%d on=%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4, on);
        uint64_t big, tmp; counts(&big, &tmp);
        id<MTLBuffer> keep = mk(), a = mk(), b = mk(), c = mk();
        res_add(keep); res_commit(); counts(&big, &tmp);
        CHECK([g_res containsAllocation:keep] && big == 1 && !tmp, "長駐緩衝在大集合，commit 大 %llu 小 %llu", (unsigned long long)big, (unsigned long long)tmp);
        if (on) {
            REQUIRE(g_tmp_res);
            CHECK(![g_tmp_res containsAllocation:keep], "① 長駐緩衝不在小集合");
            res_add_tmp(a); res_commit();
            CHECK([g_tmp_res containsAllocation:a] && ![g_res containsAllocation:a], "① 短命緩衝只在小集合");
            res_remove(a); res_commit(); counts(&big, &tmp);
            CHECK(!big && tmp == 2, "② 進出一次：大集合 commit %llu（期望 0）、小集合 %llu（期望 2）", (unsigned long long)big, (unsigned long long)tmp);
            CHECK(![g_tmp_res containsAllocation:a] && ![g_res containsAllocation:a] && ![g_res_objects containsObject:a], "③ 移出後哪裡都沒有");
            res_add_tmp(b); res_add(c); res_commit(); counts(&big, &tmp);
            CHECK(big == 1 && tmp == 1 && [g_tmp_res containsAllocation:b] && [g_res containsAllocation:c], "④ 一批兩種：大 %llu 小 %llu", (unsigned long long)big, (unsigned long long)tmp);
            id<MTLBuffer> d = mk(); res_add_tmp(d); res_remove(d); res_commit();
            CHECK(![g_tmp_res containsAllocation:d] && ![g_res containsAllocation:d], "⑤ 提交前就移出的不留下");
        } else {
            CHECK(!g_tmp_res, "沒有小集合");
            res_add_tmp(a); res_commit(); CHECK([g_res containsAllocation:a], "短命緩衝照舊在大集合");
            res_remove(a); res_commit(); CHECK(![g_res containsAllocation:a], "移出後不在");
        }
        printf("%s t_nvn_res_tmp: %u checks %u failures, backend Metal%d\n", failures ? "✗" : "✓", checks, failures, g_m3 ? 3 : 4);
        return failures != 0;
    }
}
