// 移植開關登記表（runtime/include/s2a_port_sw.h）單測：解析規則、快取、起局日誌行。期望手寫。
#include "../include/s2a_port_sw.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("✗ "); printf(__VA_ARGS__); printf("\n"); } } while (0)
#ifdef _WIN32
#define SETENV(k, v) _putenv_s(k, v)
#else
#define SETENV(k, v) setenv(k, v, 1)
#endif
int main(void) {
    static const struct { int id; const char *e; int want; } t[] = {
        {S2A_SW_PRIM_LATE, NULL, 1}, {S2A_SW_PRIM_LATE, "", 1}, {S2A_SW_PRIM_LATE, "0", 0}, {S2A_SW_PRIM_LATE, "1", 1}, {S2A_SW_PRIM_LATE, "00", 1},
        {S2A_SW_DLSS_QUEUE, NULL, 0}, {S2A_SW_DLSS_QUEUE, "", 0}, {S2A_SW_DLSS_QUEUE, "0", 0}, {S2A_SW_DLSS_QUEUE, "1", 1},
        {S2A_SW_RES_CB, NULL, 0}, {S2A_SW_RES_CB, "1", 1},
        {S2A_SW_LOCK_SPIN, NULL, 20}, {S2A_SW_LOCK_SPIN, "", 20}, {S2A_SW_LOCK_SPIN, "0", 0}, {S2A_SW_LOCK_SPIN, "50", 50},
        {S2A_SW_LOCK_SPIN, "999", 200}, {S2A_SW_LOCK_SPIN, "-5", 0}, {S2A_SW_LOCK_SPIN, "abc", 0},
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) { int v = s2a_port_sw_parse(&s2a_port_sw_tab[t[i].id], t[i].e); CHECK(v == t[i].want, "%s=%s：%d，應 %d", s2a_port_sw_tab[t[i].id].env, t[i].e ? t[i].e : "(未設)", v, t[i].want); }
    for (int i = 0; i < S2A_SW_N; i++) { CHECK(s2a_port_sw_tab[i].def >= 0 && s2a_port_sw_tab[i].def <= s2a_port_sw_tab[i].max, "%s 缺省值超界", s2a_port_sw_tab[i].env);
        for (int j = 0; j < i; j++) CHECK(strcmp(s2a_port_sw_tab[i].env, s2a_port_sw_tab[j].env), "%s 登記兩次", s2a_port_sw_tab[i].env); }
    for (int i = 0; i < S2A_SW_N; i++) SETENV(s2a_port_sw_tab[i].env, "");
    SETENV("DM_NVN_MDI_ICB", "0"); SETENV("S2A_LOCK_SPIN", "50");
    char b[1024], s[24];
    const char *want = "DM_NVN_POOL_MARK_SKIP=1 DM_NVN_PRIM_LATE=1 DM_NVN_MDI_ICB=0* DM_NVN_FDPOS=1 DM_NVN_DLSS_QUEUE=0 DM_NVN_RES_CB=0 DM_NVN_RES_TMP=0 DM_NVN_RES_TBUF=0 DM_NVN_PKG_RECYCLE=0 DM_NVN_NOLOAD_DS=0 DM_NVN_RT_DEFER=0 DM_NVN_CLEAR_TEX_FOLD=0 S2A_YIELD_PRI=1 S2A_LOCK_SPIN=50* S2A_DSH_HALF2=1";
    CHECK(!strcmp(s2a_port_sw_line(b, sizeof b), want), "日誌行：%s", b);
    SETENV("DM_NVN_MDI_ICB", "1"); CHECK(s2a_port_sw(S2A_SW_MDI_ICB) == 0, "局中改環境不該生效");
    s2a_port_sw_line(s, sizeof s); CHECK(strlen(s) == sizeof s - 1 && !strncmp(s, want, sizeof s - 1), "緩衝區太小時應截斷：%s", s);
    {   // 同局交替
        static const struct { const char *e; int id, seg; } a[] = {{"DM_NVN_NOLOAD_DS", S2A_SW_NOLOAD_DS, 120}, {"DM_NVN_RT_DEFER:240", S2A_SW_RT_DEFER, 240}, {"DM_NVN_FDPOS:60", S2A_SW_FDPOS, 60},
            {"DM_NVN_RES_CB", -1, 0}, {"S2A_YIELD_PRI", -1, 0}, {"DM_NVN_NOLOAD", -1, 0}, {"DM_NVN_NOLOAD_DS:59", -1, 0}, {"DM_NVN_NOLOAD_DS:", -1, 0}, {"DM_NVN_NOLOAD_DS:120x", -1, 0}, {"DM_NVN_NOLOAD_DS:9999", -1, 0}};
        for (size_t i = 0; i < sizeof a / sizeof *a; i++) { int g = 0, r = s2a_port_alt_parse(a[i].e, &g); CHECK(r == a[i].id && g == a[i].seg, "S2A_PORT_ALT=%s：%d 段長 %d，應 %d 段長 %d", a[i].e, r, g, a[i].id, a[i].seg); }
        static const struct { int id; unsigned long long f; int want; } v[] = {{S2A_SW_NOLOAD_DS, 0, 0}, {S2A_SW_NOLOAD_DS, 119, 0}, {S2A_SW_NOLOAD_DS, 120, 1}, {S2A_SW_NOLOAD_DS, 239, 1}, {S2A_SW_NOLOAD_DS, 240, 0}, {S2A_SW_FDPOS, 120, 1}, {S2A_SW_FDPOS, 0, 0}};
        for (size_t i = 0; i < sizeof v / sizeof *v; i++) CHECK(s2a_port_alt_value(v[i].id, 120, v[i].f) == v[i].want, "%s 幀 %llu 應 %d", s2a_port_sw_tab[v[i].id].env, v[i].f, v[i].want);
        s2a_port_sw_set(S2A_SW_NOLOAD_DS, 1); CHECK(s2a_port_sw(S2A_SW_NOLOAD_DS) == 1, "換段後應讀到新值"); s2a_port_sw_set(S2A_SW_NOLOAD_DS, 0); CHECK(s2a_port_sw(S2A_SW_NOLOAD_DS) == 0, "換回來應是 0");
    }
    printf("%s t_port_sw：%d 項，%d 項不過\n", fails ? "✗" : "✓", checks, fails);
    return fails != 0;
}
