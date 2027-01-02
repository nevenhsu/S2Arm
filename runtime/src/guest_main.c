// 各平台共用 SDK / guest 入口。调用方保留参数直到本线程退出。
#include "native.h"
#include "guest_main.h"

uint32_t s2a_thread_main_init(void);
uint32_t s2a_thread_current(void);
void sw_call_on_stack(void (*fn)(void), uint64_t sp);
static _Thread_local const struct s2a_guest_main_args *g_start;

static void *req(const char *n) { void *p = guest_sym(n); if (!p) die("SDK 缺符号 %s", n); return p; }
typedef void (*fn0)(void); typedef void (*fn2)(uint64_t, uint64_t); typedef void (*fnp)(void *);
uint64_t s2a_main_base(void) __attribute__((weak));   // loader.c：main 模块装载基址（只链本文件的单测没有）
// 收局原因：SDK 程序是 nnMain 返回，非 SDK 程序是 main 模块入口返回（真机上自制程序的启动代码收尾调 ExitProcess，走不到这里）
static const char *g_end_why = "nnMain 返回";

// 非 SDK 程序（7 个 SDK 入口一个都没有，自制工具链编的，#2998 / #3631）：照 Horizon 装载 NSO 的约定，
//   从 main 模块入口（text 段开头）起，x0 = 0、x1 = 主线程句柄；程序自带的启动代码自己清 bss、重定位、初始化、调 main、收尾。
//   不跑 SDK 那一串、也不跑各模块 DT_INIT——构造函数由程序自己的启动代码跑，这里再跑一遍就是两遍。
static void nonsdk_entry(uint32_t hmain) {
    uint64_t entry = s2a_main_base ? s2a_main_base() : 0;
    if (!entry) die("非 SDK 程序（%d 个 SDK 入口都没有）：main 模块装载基址未知，进不了程序入口", S2A_SDK_ENTRY_COUNT);
    LOG(">>> 非 SDK 程序（%d 个 SDK 入口都没有）：照 Horizon 从 main 模块入口 %#llx 起，x0 = 0、x1 = 主线程句柄 %#x",
        S2A_SDK_ENTRY_COUNT, (unsigned long long)entry, hmain);
    s2a_boot_mark("非 SDK 程序：进 main 模块入口");
    ((fn2)(uintptr_t)entry)(0, hmain);
    LOG("main 模块入口返回");
    g_end_why = "程序入口返回";
}

static void guest_main_body(void) {
    // 在宿主栈先登记，启动方看到 entered 后才接受重启。
    uint32_t hmain = s2a_thread_current();
    if (!hmain) die("主线程登记丢失");
    // 主线程句柄作为nnosInitialize的x0。
    // 照抄 nn::init::Start：_init_libc0 → nnosInitialize → _init_libc1（初始化 stdio 等递归锁）→ InitializeSdkModule → nninitStartup → _init_libc2 →
    // rtld 回调（各模块 DT_INIT，全局构造）→ SetHostArgc/Argv → nnMain
    s2a_boot_mark("游戏主线程起");
    // 出包期 Oodle 工具模式（oodle_tool.c，DM_OODLE_SERVE / DM_OODLE_JOB）：游戏主线程已登记、已在客体主栈上，SDK 还没起——Oodle 解码在这里做完就退出
    { void s2a_oodle_tool_maybe(int); s2a_oodle_tool_maybe(0); }
    { int absent = 0; for (int i = 0; i < S2A_SDK_ENTRY_COUNT; i++) absent += !guest_sym(s2a_sdk_entry(i));
      if (absent == S2A_SDK_ENTRY_COUNT) { nonsdk_entry(hmain); return; } }
    ((fn0)req("_init_libc0"))();
    LOG(">>> nnosInitialize"); ((fn2)req("nnosInitialize"))(hmain, 0);
    ((fn0)req("_init_libc1"))();
    LOG(">>> nninitInitializeSdkModule"); ((fn0)req("nninitInitializeSdkModule"))();
    LOG(">>> nninitStartup"); ((fn0)req("nninitStartup"))();
    ((fn0)req("_init_libc2"))();
    s2a_boot_mark("SDK 初始化（nnosInitialize / InitializeSdkModule / nninitStartup）");
    run_module_inits();
    s2a_boot_mark("各模块全局构造（DT_INIT）");
    { void s2a_oodle_tool_maybe(int); s2a_oodle_tool_maybe(1); }   // LZ5 款（勇者斗恶龙 XI S）：解码器要游戏的 malloc，nninitStartup 之后才能用
    { void s2a_glslc_tool_maybe(void); s2a_glslc_tool_maybe(); }   // 出包期 GLSLC 工具模式（glslc_tool.c，DM_GLSLC_JOB）：游戏自带的 glslcCompile 要 SDK 与各模块全局构造都起好

    // 只在起局方真给了参数（`--` 之后）时覆盖。没给就保持 SDK 缺省 g_CommandLineParameter = {1, {""}}（真机无宿主参数时游戏看到的值）：
    // 覆盖成 argc = 0 会让按「argc ≥ 1」写的游戏走真机走不到的路径——怪猎 nnMain 把 operator new 后的残留 x8 当 argv[0]，解析参数即段错误（10-20）
    if (g_start->argc) {
        ((fnp)req("_ZN2nn2os11SetHostArgcEi"))((void *)(uint64_t)g_start->argc);
        ((fnp)req("_ZN2nn2os11SetHostArgvEPPc"))(g_start->argv);
    }
    LOG(">>> nnMain"); ((fn0)req("nnMain"))();
    LOG("nnMain 返回");
}
static void main_returned_host(void) {
    void s2a_session_park_guest_end(const char *);
    s2a_session_park_guest_end(g_end_why);
    // 正常收局：Android 的 s2a_host_shutdown 会在本 guest 线程里直接 _exit(0)，pthread_join 永远不返回，
    // runtime.c 里 join 之后的 s2a_direct_finish 在 Android 上到不了。这里在 _exit 之前清 direct
    // attempt 锁（非直连/非 Android 构建没有这个符号，weak 判空）。
    void s2a_host_shutdown(const char *why); s2a_host_shutdown(g_end_why);
}
static void thread_returned_host(void) {
    void s2a_session_park_guest_end(const char *), s2a_thread_terminal_stop_point(void);
    s2a_session_park_guest_end("游戏线程入口返回");
    s2a_thread_terminal_stop_point();
    die("游戏线程入口函数返回（Horizon 要求 ExitThread）");
}
// entry.S reaches this on the child guest stack. Keep the stack transition
// with the guest entry glue; thread.c owns only the actual thread exit.
void sw_thread_returned(void) {
    ((void (*)(void))sw_xstack_wrap("s2a_thread_returned", thread_returned_host))();
    die("游戏线程入口函数返回（Horizon 要求 ExitThread）");
}
// 游戏主线程：宿主 pthread（8 MB 宿主栈），游戏代码跑在 NPDM 给的主线程栈上（栈区最高处），宿主函数经切栈桩回宿主栈
void *s2a_guest_main(void *a) {
    g_start = a;
    if (!s2a_thread_main_init()) die("主线程登记失败");
    sw_xstack_thread_init(((uint64_t)__builtin_frame_address(0) - 0x400) & ~0xfull, g_start->stack_top);
    { void s2a_thread_main_stack(uint64_t); s2a_thread_main_stack(g_start->stack_top); }   // 即时存档记下主线程栈顶（D-2T89）
    { void s2a_det_set_ord(int), s2a_det_acquire(void); s2a_det_set_ord(0); s2a_det_acquire(); }
    atomic_store(&((struct s2a_guest_main_args *)a)->entered, 1);
    sw_call_on_stack(guest_main_body, g_start->stack_top);
    main_returned_host();
    return NULL;
}
