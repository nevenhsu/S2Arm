// 貼圖池讀取標記視窗（純 C，單測 graphics/nvn/tests/t_nvn_pool_mark.c）：這一筆能不能用「關掉取樣標記」的著色器變體。
//   標記 = 片元從池表取樣時對已讀點陣圖做的原子寫入。它讓 Apple GPU 不能剔除被遮住的像素，穩態幀可以關；但首次遇到的貼圖
//   要靠它才會建出來，關錯會缺貼圖。所以：開局、有事件之後的保溫期、每 30 幀一次的探測幀、有待建貼圖時都保留標記。
//   模組只管規則。開關、記憶體壓力、鎖與 Metal 物件在 nvn_mtl.m（pool_mark_*）。移植自 nxnative c0fdbda57。
// 用法：發生事件時 nvn_pm_event；每筆繪製 / 派發問一次 nvn_pm_ask，回 NVN_PM_OFF 才可以關。可多執行緒同時呼叫。
#pragma once
#include <stdatomic.h>
#include <stdint.h>

enum { NVN_PM_START = 60, NVN_PM_HOLD = 2, NVN_PM_PROBE_EVERY = 30 };   // 開局保留幀數、事件後保留幀數、探測間隔
typedef enum { NVN_PM_OFF, NVN_PM_BACKLOG, NVN_PM_WARM, NVN_PM_PROBE, NVN_PM_ANSWERS } nvn_pm_answer;   // 可關；保留：有待建貼圖 / 保溫期 / 探測幀
typedef enum {
    NVN_PM_REGISTERED,   // 貼圖號重新登記、儲存沒換。有的遊戲每幀幾十次，不能保溫，否則標記永遠關不掉（2026-12-31 實機測到每幀約 73 次）
    NVN_PM_REMADE,       // 池儲存重建後再登記
    NVN_PM_UNMADE_READ,  // 著色器讀到還沒建的貼圖
    NVN_PM_RECLAIMED,    // 閒置貼圖被回收
} nvn_pm_ev;
typedef struct { _Atomic uint64_t warm_until, n[NVN_PM_ANSWERS]; } nvn_pool_mark;
#define NVN_POOL_MARK_INIT {.warm_until = NVN_PM_START}

static inline void nvn_pm_event(nvn_pool_mark *m, uint64_t frame, nvn_pm_ev ev) {
    if (ev == NVN_PM_REGISTERED) return;
    uint64_t want = frame + NVN_PM_HOLD, cur = atomic_load_explicit(&m->warm_until, memory_order_relaxed);
    while (want > cur && !atomic_compare_exchange_weak_explicit(&m->warm_until, &cur, want, memory_order_relaxed, memory_order_relaxed)) {}
}
// backlog：還有貼圖等著建（或點陣圖還沒建）。*first：本局第一次回 NVN_PM_OFF（給日誌用），可為 NULL
static inline nvn_pm_answer nvn_pm_ask(nvn_pool_mark *m, uint64_t frame, int backlog, int *first) {
    nvn_pm_answer a = backlog ? NVN_PM_BACKLOG
                    : frame <= atomic_load_explicit(&m->warm_until, memory_order_relaxed) ? NVN_PM_WARM
                    : frame % NVN_PM_PROBE_EVERY == 0 ? NVN_PM_PROBE : NVN_PM_OFF;
    uint64_t was = atomic_fetch_add_explicit(&m->n[a], 1, memory_order_relaxed);
    if (first) *first = a == NVN_PM_OFF && !was;
    return a;
}
// from 幀之後到 now 幀之前，有沒有一個探測幀的讀取已經收得回來（GPU 做完、點陣圖折回要幾幀）。0 = 這段期間就算讀了也可能沒記下，
//   不能拿「沒有標記」當成沒人讀。保溫期不算在內：少算只會多保留一次，最長到下一個探測幀
enum { NVN_PM_FOLD = 4 };
static inline int nvn_pm_marked_since(uint64_t from, uint64_t now) {
    uint64_t probe = (from / NVN_PM_PROBE_EVERY + 1) * NVN_PM_PROBE_EVERY;   // from 之後的第一個探測幀
    return probe + NVN_PM_FOLD <= now;
}
// 換局：取走各答案的次數並回到開局狀態
static inline void nvn_pm_reset(nvn_pool_mark *m, uint64_t n[NVN_PM_ANSWERS]) {
    for (int i = 0; i < NVN_PM_ANSWERS; i++) n[i] = atomic_exchange_explicit(&m->n[i], 0, memory_order_relaxed);
    atomic_store_explicit(&m->warm_until, NVN_PM_START, memory_order_relaxed);
}
