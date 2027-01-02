// 移植優化的環境開關登記表（純 C，單測 runtime/tests/t_port_sw.c）。從 nxnative 移植、還沒有實機 A/B 結論的優化都在這張表：
//   名字、缺省值、上限、生效範圍、關掉時的行為、什麼時候可以刪。讀值只走 s2a_port_sw，別處不得再 getenv 這些名字。
//   起局日誌「移植開關：」列出全部取值（* = 不是缺省值）。tools/port_ab.py 讀同一張表產生 A/B 對照。
// 上限 1 = 開關：只有 "0" 是關，其餘（含未設、空字串）是缺省值或開。上限大於 1 = 數值：十進位，超界夾住，讀不出當 0。
// 範圍：host = 宿主，改完重開就生效；xlate = 翻譯器（C# 自己讀），已譯好的著色器要重譯才會變。
// 缺省 0 的開關：移植了但還沒在實機跑過，要設 1 才生效；A/B 的「開」組是 1。只在 Mac 驗過的列在 S2A_PORT_MAC_ONLY，iOS / tvOS 缺省是 0。
// 同局交替：S2A_PORT_ALT=名字[:段長]，一局裡按上屏幀數分段輪流關、開（偶數段關、奇數段開，段長缺省 120 幀），tools/port_ab.py alt 判。
//   只有逐遍決定、不跨提交留狀態的開關可以這樣量（S2A_PORT_ALT_OK）；換段在提交開始時做，同一次提交裡不變。影響功率、調度的改動不能用（docs/性能测量口径.md）。
// 啟用規則：全部開著玩一局，沒變差就改成缺省開（AGENTS.md「验证要省」）；穩定後刪開關、留優化，確定變差 → 開關和優化一起刪。
#pragma once
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

//  識別字          環境變數                 缺省 上限 範圍   只在哪裡有作用   關掉時的行為
#define S2A_PORT_SWITCHES(X) \
    X(POOL_MARK_SKIP, "DM_NVN_POOL_MARK_SKIP", 1, 1,   host,  "Mac",         "貼圖池取樣一律寫讀取標記") \
    X(PRIM_LATE,      "DM_NVN_PRIM_LATE",      1, 1,   host,  "Metal 4",     "ORDER_PRIMITIVES 讓下一遍繪製等前一遍片元全部做完") \
    X(MDI_ICB,        "DM_NVN_MDI_ICB",        1, 1,   host,  "Metal 4",     "間接計數繪製逐筆遮罩，不由 GPU 編碼") \
    X(FDPOS,          "DM_NVN_FDPOS",          1, 1,   host,  "Metal",       "著色器算出位置的滿屏繪製不證明覆蓋，照樣載入舊內容") \
    X(DLSS_QUEUE,    "DM_NVN_DLSS_QUEUE",     0, 1,   host,  "Metal 4",     "MetalFX 時域放大編碼進主命令緩衝，由編碼執行緒提交") \
    X(RES_CB,        "DM_NVN_RES_CB",         1, 1,   host,  "Metal 4",     "駐留集掛在佇列上，不由每個命令緩衝指名") \
    X(RES_TMP,       "DM_NVN_RES_TMP",        1, 1,   host,  "Metal 4",     "上傳用的短命緩衝和長駐資源同一個駐留集") \
    X(RES_TBUF,      "DM_NVN_RES_TBUF",       1, 1,   host,  "Metal",       "建在緩衝上的貼圖視圖各自進出駐留集") \
    X(PKG_RECYCLE,   "DM_NVN_PKG_RECYCLE",    1, 1,   host,  "Metal",       "反覆重建的小張隨包貼圖每次新分配、進出駐留集") \
    X(NOLOAD_DS,     "DM_NVN_NOLOAD_DS",      1, 1,   host,  "Metal",       "遍裡沒用到的深度、模板照樣載入；前瞻遇到深度清除一律停下") \
    X(RT_DEFER,      "DM_NVN_RT_DEFER",       1, 1,   host,  "Metal",       "換繪製目標立刻結束開著的遍，中間沒畫就換回來也要重開") \
    X(CLEAR_TEX_FOLD, "DM_NVN_CLEAR_TEX_FOLD", 1, 1, host, "Metal",      "整張貼圖清除自己開一遍，下一遍再把清除值讀回來") \
    X(YIELD_PRI,      "S2A_YIELD_PRI",         1, 1,   host,  "Apple",       "遊戲讓步走 sched_yield，會被臨時壓到最低優先權") \
    X(LOCK_SPIN,      "S2A_LOCK_SPIN",         20, 200, host, "全平台",      "爭鎖不自旋，直接睡（數值 = 自旋微秒）") \
    X(DSH_HALF2,      "S2A_DSH_HALF2",         1, 1,   xlate, "Metal 著色器", "half2 運算拆成 fp32")

#define S2A_PORT_SW_ID(id, env, def, max, scope, where, off) S2A_SW_##id,
enum { S2A_PORT_SWITCHES(S2A_PORT_SW_ID) S2A_SW_N };
#undef S2A_PORT_SW_ID
typedef struct { const char *env; int def, max; } s2a_port_sw_row;
// 只在 Mac 缺省開：在 Mac 上玩過、沒變差，iPhone 沒有測試，所以 iOS / tvOS 缺省還是 0（設 1 照樣能開）
#define S2A_PORT_MAC_ONLY (1u << S2A_SW_RES_CB | 1u << S2A_SW_RES_TMP | 1u << S2A_SW_RES_TBUF | 1u << S2A_SW_PKG_RECYCLE | 1u << S2A_SW_NOLOAD_DS | 1u << S2A_SW_RT_DEFER | 1u << S2A_SW_CLEAR_TEX_FOLD)
#if defined(__APPLE__) && !TARGET_OS_OSX
#define S2A_PORT_DEF(id, def) (S2A_PORT_MAC_ONLY >> S2A_SW_##id & 1 ? 0 : (def))
#else
#define S2A_PORT_DEF(id, def) (def)
#endif
#define S2A_PORT_SW_ROW(id, env, def, max, scope, where, off) {env, S2A_PORT_DEF(id, def), max},
static const s2a_port_sw_row s2a_port_sw_tab[S2A_SW_N] = {S2A_PORT_SWITCHES(S2A_PORT_SW_ROW)};
#undef S2A_PORT_SW_ROW

static inline int s2a_port_sw_parse(const s2a_port_sw_row *r, const char *e) {
    if (!e || !*e) return r->def;
    if (r->max == 1) return strcmp(e, "0") != 0;
    long long v = strtoll(e, NULL, 10);
    return v < 0 ? 0 : v > r->max ? r->max : (int)v;
}
// 首次用到時讀，之後每次是一次原子讀；各編譯單元各有一份快取，值相同（同局交替只改 nvn_mtl.m 那一份，能交替的開關也只在那裡讀）
static _Atomic int s2a_port_sw_cache[S2A_SW_N];   // 值 + 1；0 = 還沒讀
static inline void s2a_port_sw_set(int id, int v) { atomic_store_explicit(&s2a_port_sw_cache[id], v + 1, memory_order_relaxed); }
static inline int s2a_port_sw(int id) {
    int v = atomic_load_explicit(&s2a_port_sw_cache[id], memory_order_relaxed);
    if (!v) { v = s2a_port_sw_parse(&s2a_port_sw_tab[id], getenv(s2a_port_sw_tab[id].env)) + 1; s2a_port_sw_set(id, v - 1); }
    return v - 1;
}
#define S2A_PORT_ALT_OK(X) X(FDPOS) X(NOLOAD_DS) X(RT_DEFER) X(CLEAR_TEX_FOLD)
// 解析 S2A_PORT_ALT：返回開關的識別字、段長寫進 *seg；名字不能交替、段長不在 60–3600 都返回 -1
static inline int s2a_port_alt_parse(const char *e, int *seg) {
#define S2A_PORT_ALT_ID(id) S2A_SW_##id,
    static const int ok[] = {S2A_PORT_ALT_OK(S2A_PORT_ALT_ID)};
#undef S2A_PORT_ALT_ID
    const char *c = strchr(e, ':'); size_t n = c ? (size_t)(c - e) : strlen(e); char *end = NULL;
    long s = c ? strtol(c + 1, &end, 10) : 120;
    if (s < 60 || s > 3600 || (c && (end == c + 1 || *end))) return -1;
    for (size_t i = 0; i < sizeof ok / sizeof *ok; i++) { const char *v = s2a_port_sw_tab[ok[i]].env; if (strlen(v) == n && !strncmp(v, e, n)) { *seg = (int)s; return ok[i]; } }
    return -1;
}
static inline int s2a_port_alt_value(int id, int seg, unsigned long long frame) { return !(frame / (unsigned)seg & 1) ? 0 : s2a_port_sw_tab[id].def ? s2a_port_sw_tab[id].def : 1; }
// 「名字=值」以空格相連，非缺省值後面加 *。返回 buf
static inline const char *s2a_port_sw_line(char *buf, size_t n) {
    size_t w = 0; if (n) buf[0] = 0;
    for (int i = 0; i < S2A_SW_N && w < n; i++) { int v = s2a_port_sw(i); w += (size_t)snprintf(buf + w, n - w, "%s%s=%d%s", i ? " " : "", s2a_port_sw_tab[i].env, v, v == s2a_port_sw_tab[i].def ? "" : "*"); }
    return buf;
}
