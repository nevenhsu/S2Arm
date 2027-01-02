// 存档不能原子提交的判定（接口见 runtime/include/s2a_direct_prompt.h；iOS 壳与 Mac 游戏窗口共用）。只在前端主线程上调。
#include "native.h"
#include "s2a_direct_prompt.h"
#include "s2a_session.h"
#include <dlfcn.h>

int s2a_save_atomic_poll(void) {
    static int looked, warned, unknown; static int (*state)(void);
    if (warned || s2a_host_session_state() != S2A_SESSION_RUNNING) return 0;
    if (!looked) { looked = 1; state = (int (*)(void))dlsym(RTLD_DEFAULT, "S2A_SaveAtomicState"); }
    int bits = state ? state() : 0;
    if (!bits) return 0;
    warned = 1;
    LOG("存档：不能原子提交（原因位 %d：1 没登记原语 / 2 卷不能克隆或原子交换 / 4 工作目录准备失败），提示玩家", bits);
    return bits;
}

// 等手柄接回（接口与口径见 runtime/include/s2a_direct_prompt.h；服务层 PadWait.cs）
typedef int (*s2a_pad_wait_state_fn)(int *, int *);
typedef void (*s2a_pad_wait_cancel_fn)(int);
static void pad_wait_exports(s2a_pad_wait_state_fn *state, s2a_pad_wait_cancel_fn *cancel) {
    static int looked; static s2a_pad_wait_state_fn st; static s2a_pad_wait_cancel_fn ca;
    if (!looked) {
        looked = 1;
        st = (s2a_pad_wait_state_fn)dlsym(RTLD_DEFAULT, "S2A_PadWaitState");
        ca = (s2a_pad_wait_cancel_fn)dlsym(RTLD_DEFAULT, "S2A_PadWaitCancel");
    }
    *state = st; *cancel = ca;
}
int s2a_pad_wait_poll(int *need, int *have) {
    int n = 0, h = 0, generation = 0;
    s2a_pad_wait_state_fn state; s2a_pad_wait_cancel_fn cancel;
    if (s2a_host_session_state() == S2A_SESSION_RUNNING) {
        pad_wait_exports(&state, &cancel);
        if (state) generation = state(&n, &h);
    }
    if (generation <= 0) n = h = generation = 0;
    if (need) *need = n;
    if (have) *have = h;
    return generation;
}
void s2a_pad_wait_cancel(int generation) {
    s2a_pad_wait_state_fn state; s2a_pad_wait_cancel_fn cancel;
    pad_wait_exports(&state, &cancel);
    if (cancel && generation > 0) { LOG("手柄：玩家在「连接手柄」提示里点了取消（等待 %d）", generation); cancel(generation); }
}

// 画面没出来（接口与口径见 runtime/include/s2a_direct_prompt.h）
int s2a_no_picture_decide(double secs, unsigned long long fails, unsigned long long draws, unsigned long long presents) {
    return secs >= S2A_NOPIC_AFTER_S && presents > 0 && fails > 0 && draws == 0;
}
#include "s2a_gfx_mode.h"
#include "s2a_dguard.h"
#include <time.h>
int s2a_no_picture_poll_at(double now) {   // now：单调时钟秒（单测直接给）
    static int done, started; static double t0;
    if (done || s2a_host_session_state() != S2A_SESSION_RUNNING || !s2a_gfx_mode_settled() || s2a_gfx_mode() != S2A_GFX_DIRECT) return 0;
    if (!started) { started = 1; t0 = now; }   // 会话跑起来后第一次问：从这里算
    static void (*dsh)(unsigned long long *); static unsigned long long (*draws)(void), (*presents)(void); static int looked;
    if (!looked) { looked = 1; dsh = (void (*)(unsigned long long *))dlsym(RTLD_DEFAULT, "s2a_dsh_stats");
        draws = (unsigned long long (*)(void))dlsym(RTLD_DEFAULT, "s2a_direct_draws"); presents = (unsigned long long (*)(void))dlsym(RTLD_DEFAULT, "mtl_present_count"); }
    if (!dsh || !draws || !presents) return 0;   // 没链直连层（单测 / 别的前端）：不判
    unsigned long long st[5] = {0}; dsh(st);
    unsigned long long d = draws(), p = presents();
    if (!s2a_no_picture_decide(now - t0, st[1], d, p)) {
        if (d) done = 1;   // 画出过东西：这局不会再「画面没出来」，不再问
        return 0;
    }
    done = 1;
    LOG("【红】画面没出来：起局 %.0f 秒，直连现编成功 %llu、失败 %llu 支，上屏 %llu 次、一次绘制都没编码出去 → 提示玩家重新出包（计进直连安全网）", now - t0, st[0], st[1], p);
    s2a_dguard_evidence("画面没出来（直连现编全失败、起局后一次绘制都没画）", 0);
    return 1;
}
int s2a_no_picture_poll(void) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); return s2a_no_picture_poll_at((double)ts.tv_sec + ts.tv_nsec / 1e9); }
// 包里没带直连库（接口与口径见 s2a_direct_prompt.h）
int s2a_no_direct_lib_poll(void) {
    static int done;
    if (done || s2a_host_session_state() != S2A_SESSION_RUNNING || !s2a_gfx_mode_settled() || s2a_gfx_mode() != S2A_GFX_DIRECT) return 0;
    done = 1;
    const char *e = getenv("S2A_GFX");
    if ((e && !strcmp(e, "direct")) || s2a_direct_packaged()) return 0;
    LOG("【黄】图形模式：包里没带本宿主口径的直连着色器库，提示玩家重新出包（Windows 出包要先装 Metal 工具）");
    return 1;
}
