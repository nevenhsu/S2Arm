// 宿主生命周期：优雅退出（游戏 ExitProcess / Break、SIGTERM、iOS App 终止回调）。先停住游戏线程的系统调用，再让 C# 停声音 / 显卡，再写报红汇总，_exit（码见 s2a_host_exit_code，缺省 0）；1.5 秒兜底直接退。
// 弱链接[host,ios,nvntest]：nxgal_gpu_hold（通用渲染器 gal_core.m 提供；链接行按这行放行未定义，runtime/build.mk 自动收）
#include "native.h"
#define S2A_EXIT_FAIL(...) ((void)0)
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <signal.h>
#include <stdatomic.h>
#include <unistd.h>
#include "../include/s2a_direct_host.h"
void s2a_cs_shutdown(const char *why);
__attribute__((weak)) void nxgal_gpu_hold(int on, const char *why);   // gal_core.m
void s2a_svc_red_summary(void);
__attribute__((weak)) void s2a_trap_report(const char *when);   // traps.c；只编 lifecycle.c 的单测里没有它
unsigned s2a_unresolved_count(void);
// 收尾各阶段的累计耗时。1.5 秒兜底只会给出「超时」，不会说明停在哪一步；
// 每次收局都打一次这几行，真机上直接看出是哪一步越过了预算。
#define S2A_SHUTDOWN_STAGE(name, start) LOG("收局阶段 %s：累计 %.1f ms", (name), (double)(now_ns() - (start)) / 1e6)
// 收局退出码：0 = 正常收局；要让启动器知道「这局是被停下的、不是玩完了」的路径在收局前设（GPU 挂死安全停 = 86，同 gal_core.m 命令缓冲出错直接退的码）。
//   兜底的两次 _exit 和正常收尾都用它，否则安全停后进程照样 0 退出、启动器任务显示「操作完成」（#1257）
static _Atomic int g_exit_code;
void s2a_host_exit_code(int code) { atomic_store(&g_exit_code, code); }
void s2a_host_shutdown(const char *why) {
    static _Atomic int once; if (atomic_exchange(&once, 1)) return;
    // 优雅收局先删「本局在跑」标记（D-D3J8，玩家反馈「有时起不来、划掉重启又好」）：标记原先只在进后台 / iOS 终止回调里删，
    //   游戏内「切换游戏」「退出游戏」「打开存档管理」、GPU 卡住选退出、游戏 ExitProcess / Break、SIGTERM 都走这里在前台 _exit，标记留着，
    //   下一局开同款被当成「上一局在前台死于内存」强制开客体内存文件后备（vawin.c s2a_guest_run_died；那款起局慢 6 倍，玩家看实占 0.1 GB 以为卡死又划掉）。
    //   走到这里就不是被系统杀：只有真被杀（SIGKILL）/ 崩（crash.c 改写成 crash）才留标记。按名字取（单测、安卓宿主不链 vawin.c 的没有它）
    { void (*run_mark)(int) = (void (*)(int))dlsym(RTLD_DEFAULT, "s2a_guest_run_mark"); if (run_mark) run_mark(0); }
    // 游玩时间（runtime/src/playtime.c）：收局把最后一次心跳之后攒的秒数写进去（收局走 _exit，不跑 atexit）；按名字取（只链本文件的单测没有它）
    { int (*pt_flush)(void) = (int (*)(void))dlsym(RTLD_DEFAULT, "s2a_playtime_flush"); if (pt_flush) pt_flush(); }
    // 兜底先开（11-14 iPhone 实机 第 17515 帧卡死）：原先排在统计汇总之后，游戏卡死时收尾停在更早一步（日志只到「收到 自动玩家结束：优雅退出」，
    //   一行收局阶段都没有），兜底从没开，进程挂到设备锁收割 SIGKILL。带着音频会话被强杀之后，手机系统声音服务一直坏到重启。
    //   1.5 秒：照旧打汇总、冲日志再退；汇总或冲日志本身也可能等卡住线程持有的锁，2.5 秒再无条件 _exit
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 1500 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ LOG("【红】优雅退出 1.5 秒未完成，直接退出"); s2a_direct_summary(0); s2a_logcon_flush(); _exit(atomic_load(&g_exit_code)); });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2500 * NSEC_PER_MSEC), dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0), ^{ _exit(atomic_load(&g_exit_code)); });
    // Native process exit seals the host even between managed session owners.
    // Generation zero is reserved for this unconditional terminal publication.
    void (*session_exit)(unsigned) = (void (*)(unsigned))dlsym(RTLD_DEFAULT, "s2a_session_process_exit");
    if (session_exit) session_exit(0);
    // #618：管线归档停写、删 .writing（graphics/nvn/gfx/nvn/pso_archive.h）：正常收局时写线程可能正写到一半，_exit 后留下的标记会被下一局当成 #756 的「死在写里」、从此不写
    { void (*par_exit)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "s2a_pso_archive_exit"); if (par_exit) par_exit(); }
    uint64_t t0 = now_ns(); LOG("收到 %s：优雅退出", why);
    // 退出路径不依赖前后台状态（10-20 测试设备2 结束进程后设备文件服务挂住，维护者要求核）：先放开「失去前台」时的游戏线程冻结与 GPU 闸门，
    // 后面停系统调用 / 关 C# 服务时不会有人等被冻结的线程或卡在闸门里的提交者（在后台时放开闸门的提交会被系统拒、走出错退出，本来就在退出）
    { void s2a_guest_freeze(int); s2a_guest_freeze(0); if (nxgal_gpu_hold) nxgal_gpu_hold(0, "退出"); }   // 渲染器库弱引用：不带 C# / 渲染器的宿主构建（runtime/gate.sh）里没有它
    { void s2a_track_stat_log(const char *); s2a_track_stat_log("收局"); }
    { void (*er)(const char *) = (void (*)(const char *))dlsym(RTLD_DEFAULT, "s2a_er_totals_log"); if (er) er("收局"); }   // 宿主代执行全进程累计（crash.c，苹果；只链本文件的单测取不到）
    { void (*gb)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "s2a_guest_backing_log"); if (gb) gb(); }   // 客体内存文件后备匿名块 / 文件块各多少（vawin.c，没开不打）：Mac 测试宿主没有前端心跳，收局这一行是溢出有没有发生的唯一读数
    { uint64_t s2a_track_protected_pages(void); LOG("写跟踪累计保护页 %llu 页（直连模式下应为 0：写保护只归直连写跟踪）", (unsigned long long)s2a_track_protected_pages()); }
    { void s2a_direct_res_report(void); s2a_direct_res_report(); }   // 直连模式：资源行（s2a_res_report_register 登记）
    { void s2a_sched_stat_log(const char *); s2a_sched_stat_log("收局"); }   // 取核计数一行（唤醒让先、宿主侧可借）
    { int s2a_handle_peak(void); LOG("句柄表峰值 %d 格（Switch 上限 1024）", s2a_handle_peak()); }
    { void s2a_yield_stat_log(const char *); s2a_yield_stat_log("收局"); }   // 让步退避计数（S2A_YIELD_BACKOFF 关时不打）
    // 诊断打点收局汇总（diag_brk.c，S2A_DIAG_STAMP 没设时不打）
    // Android 不链接 Apple BRK 诊断对象；真实 fault dispatcher 不以空汇总替代它。
    { void s2a_diag_stamp_report(void); s2a_diag_stamp_report(); }
    { void s2a_lockwake_report(void); s2a_lockwake_report(); }
    if (s2a_trap_report) s2a_trap_report("收局");   // 双补丁岛 brk 兜底点命中（traps.c）
    { void s2a_svc_count_report(const char *); s2a_svc_count_report("收局"); }
    { void s2a_guest_va_report(const char *); s2a_guest_va_report("收局"); }
    { void s2a_vm_low(const char *); s2a_vm_low("收局"); }
    s2a_lowva_peak_report("收局");
    S2A_SHUTDOWN_STAGE("统计与诊断汇总", t0);
    // 先让阻塞在服务等待里的调用立刻返回（C# 导出 S2A_CancelWaits，按名字取：不带 C# 的宿主构建里没有），再停游戏线程的系统调用、等在 C# 里的走完
    { void (*cancel)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "S2A_CancelWaits"); if (cancel) cancel(); }
    S2A_SHUTDOWN_STAGE("取消服务等待", t0);
    { int s2a_svc_park_all(int wait_ms); int left = s2a_svc_park_all(300);   // 先停游戏线程的系统调用、等在 C# 里的走完，再关服务层
      if (left) {
          LOG("【红】收局：还有 %d 个系统调用在 C# 里没回（等了 300 ms），照常关停", left);
      } }
    S2A_SHUTDOWN_STAGE("停住系统调用", t0);
    s2a_cs_shutdown(why);
    S2A_SHUTDOWN_STAGE("托管服务与显卡关停", t0);
    { void s2a_widen_scan(void); s2a_widen_scan(); }   // 宽屏点首次命中：收局前补扫一次
    s2a_svc_red_summary();
    { void s2a_punch_summary(void); s2a_punch_summary(); }   // #258 文件后备懒清零读数
    { void s2a_det_summary(void); s2a_det_summary(); }
    LOG("未解析导入：%u 个", s2a_unresolved_count());
    s2a_direct_summary(1);   // _exit 不跑 atexit；显式打印现编汇总，不改变停机语义
    // 会话标记（sesdiag.c）：正常收尾删掉，下次启动不问「上次没正常退出」。游戏自己中止（Break）的改写成「游戏中止」：下次启动问发诊断
    //   （#351：PRAGMATA 缺 Switch 2 音频服务命令、游戏 Abort，原先这里照删，玩家看到闪退却拿不到诊断包），但不当成被杀，不关设置（diag.m）
    { int brk = why && !strcmp(why, "游戏 Break");
      void (*mk)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, brk ? "s2a_sesmark_abort_home" : "s2a_sesmark_clear_home"); if (mk) mk(); }
    LOG("优雅退出完成（%.3f 秒）", (now_ns() - t0) / 1e9);
    s2a_logcon_flush(); _exit(atomic_load(&g_exit_code));
}
void s2a_term_install(void) {
    signal(SIGTERM, SIG_IGN);   // 交给 GCD 信号源在普通线程上收尾
    static dispatch_source_t src;
    src = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    dispatch_source_set_event_handler(src, ^{ s2a_host_shutdown("SIGTERM"); });
    dispatch_resume(src);
}
