// 貼圖池讀取標記視窗（nvn_pool_mark.h）單測：餵逐幀事件，期望全部手算，不呼叫被測實作推導。不需要 GPU。
#include "../gfx/nvn/nvn_pool_mark.h"
#include <stdio.h>

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("✗ "); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void) {
    int first; uint64_t n[NVN_PM_ANSWERS];
    {   // ① 開局 0–60 保留；61 起可關；90 是探測幀；首次可關只報一次
        nvn_pool_mark m = NVN_POOL_MARK_INIT; int firsts = 0;
        for (uint64_t f = 0; f <= 120; f++) {
            nvn_pm_answer want = f <= 60 ? NVN_PM_WARM : f == 90 || f == 120 ? NVN_PM_PROBE : NVN_PM_OFF, got = nvn_pm_ask(&m, f, 0, &first);
            CHECK(got == want, "① 幀 %d：%d，應 %d", (int)f, got, want); firsts += first; CHECK(!first || f == 61, "① 首次可關報在幀 %d", (int)f);
        }
        CHECK(firsts == 1, "① 首次可關報了 %d 次", firsts);
        nvn_pm_reset(&m, n);
        CHECK(n[NVN_PM_WARM] == 61 && n[NVN_PM_PROBE] == 2 && n[NVN_PM_OFF] == 58 && n[NVN_PM_BACKLOG] == 0, "① 計數不對");
        CHECK(nvn_pm_ask(&m, 30, 0, NULL) == NVN_PM_WARM && nvn_pm_ask(&m, 61, 0, &first) == NVN_PM_OFF && first, "① 換局後沒有回到開局狀態");
    }
    {   // ② 2026-12-31 的實機缺陷：每幀 73 次例行登記，標記必須照樣關得掉
        nvn_pool_mark m = NVN_POOL_MARK_INIT; int off = 0;
        for (uint64_t f = 1000; f < 1030; f++) { for (int i = 0; i < 73; i++) nvn_pm_event(&m, f, NVN_PM_REGISTERED); off += nvn_pm_ask(&m, f, 0, NULL) == NVN_PM_OFF; }
        CHECK(off == 29, "② 30 幀裡關了 %d 幀，應 29（只有 1020 是探測幀）", off);
    }
    static const nvn_pm_ev hold[] = {NVN_PM_REMADE, NVN_PM_UNMADE_READ, NVN_PM_RECLAIMED};
    for (int i = 0; i < 3; i++) {   // ③ 其餘事件：事件那幀與之後 2 幀保留，第 3 幀起可關
        nvn_pool_mark m = NVN_POOL_MARK_INIT; nvn_pm_event(&m, 1001, hold[i]);
        for (uint64_t f = 1001; f <= 1005; f++) { nvn_pm_answer got = nvn_pm_ask(&m, f, 0, NULL); CHECK(got == (f <= 1003 ? NVN_PM_WARM : NVN_PM_OFF), "③ 事件 %d 幀 %d：%d", i, (int)f, got); }
        nvn_pm_event(&m, 1010, hold[i]); nvn_pm_event(&m, 1005, hold[i]);   // 晚到的舊幀事件不能縮短保溫
        CHECK(nvn_pm_ask(&m, 1012, 0, NULL) == NVN_PM_WARM && nvn_pm_ask(&m, 1013, 0, NULL) == NVN_PM_OFF, "③ 事件 %d：舊幀事件改短了保溫", i);
    }
    {   // ④ 有待建貼圖：壓過其餘一切，清空後立刻可關
        nvn_pool_mark m = NVN_POOL_MARK_INIT;
        CHECK(nvn_pm_ask(&m, 1001, 1, &first) == NVN_PM_BACKLOG && !first, "④ 有待建貼圖還關");
        CHECK(nvn_pm_ask(&m, 30, 1, NULL) == NVN_PM_BACKLOG, "④ 待建應先於保溫");
        CHECK(nvn_pm_ask(&m, 1001, 0, NULL) == NVN_PM_OFF, "④ 清空後沒恢復");
    }
    {   // ⑤ 探測幀 30 / 60…，讀取 4 幀後才收得回來：之前都不能說「沒人讀」。5115 → 探測 5130 → 5134 起才算；登記在探測幀本身要等下一個
        CHECK(!nvn_pm_marked_since(5115, 5115) && !nvn_pm_marked_since(5115, 5133) && nvn_pm_marked_since(5115, 5134), "⑤ 5115");
        CHECK(!nvn_pm_marked_since(5130, 5163) && nvn_pm_marked_since(5130, 5164), "⑤ 登記在探測幀 5130");
        CHECK(!nvn_pm_marked_since(5129, 5133) && nvn_pm_marked_since(5129, 5134), "⑤ 探測幀前一幀 5129");
    }
    printf("%s t_nvn_pool_mark：%d 項，%d 項不過\n", fails ? "✗" : "✓", checks, fails);
    return fails != 0;
}
