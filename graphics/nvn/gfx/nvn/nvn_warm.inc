// Pipeline prewarm: the lists of earlier runs and of the package, what of them this device can build, the workers before and during the game, the first-frame marks.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
static _Atomic uint64_t g_warm_rf_cand;   // keys warm_stale kept for a retranslation (fb_retranslatable)
static int fb_retranslatable(NSString *mk) {   // a 16-digit key this device translated before (its base json is in the fallback directory), whatever translator did it
    const char *fb = getenv("DM_MSL_FALLBACK"); if (!fb || !*fb || mk.length != 16) return 0;
    return !access([NSString stringWithFormat:@"%s/%@_b.json", fb, mk].fileSystemRepresentation, R_OK);
}
static NSMutableSet<NSString *> *g_warm_fb_ok;   // keys found current in the fallback directory (warm_stale reads each key's json once)
// warm_parse 不只在一条线程上跑（6387be450 起云端种子在 UTILITY 队列上另解析一份做按需表，本机清单同时在预热路径上解析；s2a_warm_cloud_arrived 也会再起一份）：
//   这个集合只经下面两个函数、在锁里读写。D-PTC8（0.6.13，iPhone19,7，旧包 + 云端种子 2811 行）：两边同时 addObject 把堆写坏，起局即 abort（warm_stale 兜底那支）。
//   读兜底文件（fb_loadable / fb_retranslatable）在锁外，锁只罩集合本身
static os_unfair_lock g_warm_fb_lk = OS_UNFAIR_LOCK_INIT;
static int warm_fb_ok_has(NSString *key) { hl_unfair_lock(&g_warm_fb_lk); int r = [g_warm_fb_ok containsObject:key]; os_unfair_lock_unlock(&g_warm_fb_lk); return r; }
static void warm_fb_ok_add(NSString *key) { hl_unfair_lock(&g_warm_fb_lk); if (!g_warm_fb_ok) g_warm_fb_ok = [NSMutableSet set]; [g_warm_fb_ok addObject:key]; os_unfair_lock_unlock(&g_warm_fb_lk); }
static _Atomic uint64_t g_warm_fb_calls, g_warm_fb_ns;   // warm_stale 里读兜底文件（fb_loadable / fb_retranslatable）的次数与用时：warm_start 的「预热启动拆账」行报
// 解析清单之前，把兜底目录里的 <键>.json 多核过一遍：fb_loadable 判是当前翻译器译的记进 g_warm_fb_ok；不是当前的、但文件读得到（access R_OK，即 fb_retranslatable
//   看的那一条）记进 g_warm_fb_seen。warm_stale 据此少读文件（warm_fb_state 一把锁里同时看两个集合）：在 g_warm_fb_ok 里 → 不读；在 g_warm_fb_seen 里（先过时判过、读得到、
//   不是当前翻译器的）→ 不再读一遍；fb_retranslatable 要看的 <16 位键>_b.json 在两个集合之一里 → 不再 access。目录里没有的、读不到的键照旧当场读。
//   iPad Pro 11 M4、创の軌跡：清单里 4578 个键不在着色器映射表里（其中旧翻译器译的 2697 个、目录里没有的 816 个），warm_stale 一条线程上逐个读 + 解析 json
//   共 1.63 秒（每个 0.36 毫秒），占了预热启动 1.73 秒的绝大部分；Mac 同样 4578 次只要 0.029 秒。判定仍是 fb_loadable / access 本身，只是提前、并行做。
//   g_warm_fb_seen 只在 warm_start 自己那一次解析期间有（解析完 warm_fb_seen_drop 清掉）：文件之后可能被后台重译成当前翻译器的，留着就成了过期的「不是当前」；
//   之后的解析（云端种子后到）照旧逐个读。先记 g_warm_fb_ok、再公布 g_warm_fb_seen，查的一方一把锁里看两个：查到「见过」时当前的必已都在 g_warm_fb_ok 里。
//   S2A_WARM_FB_PAR=0 关掉（回到逐个读）。files / ok：看了几个 json、其中当前翻译器的几个
static NSSet<NSString *> *g_warm_fb_seen;   // g_warm_fb_lk
static int warm_fb_state(NSString *key) {   // 1 = 在 g_warm_fb_ok 里；2 = 只在 g_warm_fb_seen 里；0 = 都不在
    hl_unfair_lock(&g_warm_fb_lk); int r = [g_warm_fb_ok containsObject:key] ? 1 : [g_warm_fb_seen containsObject:key] ? 2 : 0; os_unfair_lock_unlock(&g_warm_fb_lk); return r; }
static void warm_fb_seen_drop(void) { hl_unfair_lock(&g_warm_fb_lk); g_warm_fb_seen = nil; os_unfair_lock_unlock(&g_warm_fb_lk); }
static void warm_fb_prefill(long *files, long *ok) {
    *files = *ok = 0;
    const char *off = getenv("S2A_WARM_FB_PAR"); if (off && *off == '0') return;
    const char *fb = getenv("DM_MSL_FALLBACK"); if (!fb || !*fb) return;
    NSMutableArray<NSString *> *keys = [NSMutableArray array];
    for (NSString *nm in [NSFileManager.defaultManager contentsOfDirectoryAtPath:@(fb) error:nil] ?: @[]) if ([nm hasSuffix:@".json"]) [keys addObject:[nm substringToIndex:nm.length - 5]];
    size_t n = keys.count; if (!n) return;
    uint8_t *hit = calloc(n, 1); if (!hit) return;   // 1 = 当前翻译器的；2 = 不是当前的、读得到；0 = 读不到（不记，照旧当场读）
    dispatch_apply(n, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) { @autoreleasepool {
        hit[i] = fb_loadable(keys[i]) ? 1 : !access([NSString stringWithFormat:@"%s/%@.json", fb, keys[i]].fileSystemRepresentation, R_OK) ? 2 : 0; } });
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    for (size_t i = 0; i < n; i++) { if (hit[i] == 1) { warm_fb_ok_add(keys[i]); (*ok)++; } else if (hit[i] == 2) [seen addObject:keys[i]]; }
    free(hit); *files = (long)n;
    hl_unfair_lock(&g_warm_fb_lk); g_warm_fb_seen = seen; os_unfair_lock_unlock(&g_warm_fb_lk);
}
static int warm_stale(NSString *key, NSMutableSet<NSString *> *stale) {
    // library names are <map key>_b; a geometry-emulation stage's are <map key>_bgv / _bg<i> (lp_kind_of): their map key is the same 16 digits. 11-05 Switch Sports: only _b was stripped,
    //   so the menu transitions' geometry pipelines (pso_user.tsv R rows with a _bgv vertex key) counted as "another game version" and were built on the submit thread every run
    NSString *mk = [key hasSuffix:@"_b"] ? [key substringToIndex:key.length - 2] : key.length > 16 && lp_kind_of(key.UTF8String, 0) >= 0 ? [key substringToIndex:16] : key;
    if (g_shmap[mk]) return 0;
    // S2Arm 11-06: a library this device translated before (DM_MSL_FALLBACK, same chain and translator: fb_loadable) is this game's, not another version's. pso_user.tsv lists the pipelines
    //   built with it; dropping them left the library and its pipelines to the submit thread at their first draw in every run (DRAGON BALL Sparking! ZERO, 测试设备1: all 25 libraries loaded
    //   from the fallback directory in a run were outside the package's map, and the prewarm counted 429 stale keys)
    int fst = warm_fb_state(key);   // 一把锁里同时看「当前的」和「先过兜底目录时见过、不是当前的」（warm_fb_prefill）
    if (fst == 1) return 0;
    if (![stale containsObject:key]) {
        // 读兜底文件计次计时；先过时见过、不是当前翻译器的（fst == 2）不再读一遍
        uint64_t fb0 = bp_now(); int fbl = 0;
        if (fst != 2) { fbl = fb_loadable(key); atomic_fetch_add(&g_warm_fb_ns, bp_now() - fb0); atomic_fetch_add(&g_warm_fb_calls, 1); }
        if (fbl) { warm_fb_ok_add(key); return 0; }
        // S2Arm D-NJC8 (#2158): translated on this device by an older translator (S2Arm updated since): this game's, not another version's. The prewarm task retranslates it (warm_shader →
        //   dm_shader_refresh) and builds as usual; dropping them made the first run after every update compile each one on the submit thread (616 in a run, 14 stalls of 0.3-2.6 s)
        // <mk>_b 在两个集合之一里（它的 json 读得到）的不再 access
        fb0 = bp_now(); int fbr = (mk.length == 16 && warm_fb_state([mk stringByAppendingString:@"_b"])) || fb_retranslatable(mk); atomic_fetch_add(&g_warm_fb_ns, bp_now() - fb0);
        if (fbr) { warm_fb_ok_add(key); atomic_fetch_add(&g_warm_rf_cand, 1); return 0; }
        [stale addObject:key]; g_warm_skip_stale++;
    }
    return 1;
}
// S2Arm: a library to load: in the package (mtl_shlib_has) or translated on this device before (DM_MSL_FALLBACK). A hot-key package's cold key is neither until its first use compiles it
//   (dsh_miss.inc): the prewarm (this device's pso_user.tsv may list it) and the prefetch skip it quietly instead of a red "failed to load" per key (283 in a Mario run with 86 keys removed)
static _Atomic uint64_t g_cold_skips;
static int fb_loadable(NSString *pc) {   // translated on this device before, by this chain and translator
    const char *fb = getenv("DM_MSL_FALLBACK"); if (!fb || !*fb) return 0;
    NSData *jd = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%@.json", fb, pc]];   // an older translator's leftover (fb_json_current) is cold too
    NSDictionary *j = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
    return [j isKindOfClass:[NSDictionary class]] && fb_json_current(j);
}
static int shader_loadable(NSString *pc) { return mtl_shlib_has(pc.UTF8String) || fb_loadable(pc); }
// 预热任务的持有作用域（本线程）：作用域里 warm_shader 补回成功的着色器都加一次持有，作用域结束一并放；sh_release 跳过有持有的
#define WARM_HOLD_MAX 8
static __thread NvShader *__unsafe_unretained t_held[WARM_HOLD_MAX]; static __thread int t_nheld = -1;   // -1 = 不在作用域里
static void warm_hold_begin(void) { t_nheld = 0; }
static void warm_hold_end(void) {
    if (t_nheld <= 0) { t_nheld = -1; return; }
    hl_mutex_lock(&g_hyd_mu); for (int i = 0; i < t_nheld; i++) t_held[i]->holds--; pthread_mutex_unlock(&g_hyd_mu);
    for (int i = 0; i < t_nheld; i++) CFRelease((__bridge CFTypeRef)t_held[i]);
    t_nheld = -1;
}
static NvShader *warm_shader(NSString *key, int stage) {   // stage：种子键的 vs_stage 原值（最高位 PSO_SKEY_LAYER = 按图层入口载，同 shader_get_layer）
    int layer = (stage & PSO_SKEY_LAYER) != 0; stage &= ~(int)PSO_SKEY_LAYER;
    // an older translator's translation (warm_stale kept it, fb_retranslatable): retranslated here, in the background, from its guest input (dsh_miss.inc dm_shader_refresh)
    if (!shader_loadable(key) && key.length >= 16 && fb_retranslatable([key substringToIndex:16])) dm_shader_refresh([key substringToIndex:16].UTF8String);
    if (!shader_loadable(key)) { atomic_fetch_add_explicit(&g_cold_skips, 1, memory_order_relaxed); return nil; }
    int built = 0;
    NvShader *o = shader_load_depth(key, stage, layer, stage_depth_moded(stage) && atomic_load(&g_depth_zero), &built, NULL, -1, NULL);
    if (!o) return nil;
    // D-92BW：预热亲手建、库来自库容器的，预热结束时可放（sh_release_unused）；已是骨架的（上一轮预热放过，多程序换程序后再预热）先补回
    hl_mutex_lock(&g_hyd_mu);
    if (built && o->pkg_lib && !o->s_rec) o->warm_lib = 1;
    int ok = sh_hydrate_locked(o);
    if (ok && t_nheld >= 0 && t_nheld < WARM_HOLD_MAX) { o->holds++; CFRetain((__bridge CFTypeRef)o); t_held[t_nheld++] = o; }   // 补回与持有在同一把锁里：中间放不进去
    pthread_mutex_unlock(&g_hyd_mu);
    return ok ? o : nil;
}
static void warm_enqueue(WarmItem *item) {
    if (g_pb_only) return;   // 出包预建：建完即放
    hl_unfair_lock(&g_warm_lock);
    if (!g_warm_items) g_warm_items = [NSMutableArray array];   // the shader prefetch can come before (or without) the prewarm list
    [g_warm_items addObject:item];
    atomic_store_explicit(&g_warm_ready, 1, memory_order_release);
    os_unfair_lock_unlock(&g_warm_lock);
}
// S2Arm: shader libraries are prefetched when the game sets a program's shaders (ProgramSetShaders, on a game thread), off the frame path. The submit thread used to read the reflection
// json and map the metallib synchronously at the first draw with the program: in Mario Kart 8 Deluxe's cold run the 13 late frames after MARK were all 30-350 ms of "new pipelines +
// shader libraries" (mk8d_1025033857_1). A serial background queue loads them and hands them over the way the prewarm list does (warm_claim); a draw that comes before its load is done
// shares that in-flight load. Keys in neither the package map nor the device's fallback translation (shmap_stage: builtin kernels, keys not translated yet) stay on the submit thread. Geometry stages take these lanes too (P1-91, 11-03):
//   they were left out at a26d74664 with no reason given, and their library (or a slice writer's stub, shader_build) was read on the submit thread at the first draw with them
// DM_NVN_SHPRE=0 turns it off
static int shpre_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_NVN_SHPRE"); v = !(e && !strcmp(e, "0")); if (!v) MLOG("DM_NVN_SHPRE=0: shader libraries are loaded at their first draw (no prefetch)"); } return v; }
static _Atomic uint64_t g_shpre_n, g_shpre_ns;
// Lanes: a few serial queues side by side, a key always on the same one. The prefetch ran on one serial queue at background QoS (CPU and I/O throttled), and a draw that came before
//   its load waited for it: Ori and the Will of the Wisps (11-02, c1102_recheck_ori, frame 1740) loaded 188 libraries in one frame, 62.5 s, the prefetch averaged 21 ms a library
//   behind a backlog of thousands; Super Mario Party's prefetch 0.5-0.7 s a library. Width: half the cores, at most what the device compiles at once
//   (maximumConcurrentCompilationTaskCount, 18 on an M5 Max), 2..SHQ_MAX
enum { SHQ_MAX = 8 };
typedef struct { dispatch_queue_t q[SHQ_MAX]; int n; } shq_t;
static int shq_width(void) {
    static int w; if (!w) { NSUInteger c = NSProcessInfo.processInfo.activeProcessorCount / 2, m = 2;
        if (@available(macOS 13.3, iOS 26.0, *)) { if (g_dev && [g_dev respondsToSelector:@selector(maximumConcurrentCompilationTaskCount)]) m = g_dev.maximumConcurrentCompilationTaskCount; }   // iOS 26.0 真机上系统版本判断为真、方法却不存在，直接调用抛 NSInvalidArgumentException 闪退（#85）
        NSUInteger x = c < m ? c : m; w = x < 2 ? 2 : x > SHQ_MAX ? SHQ_MAX : (int)x;
        MLOG("shader load lanes: %d (cores %lu, device compiles at once %lu)", w, (unsigned long)NSProcessInfo.processInfo.activeProcessorCount, (unsigned long)m); }
    return w;
}
static void shq_init(shq_t *s, const char *name, qos_class_t qos) {
    if (s->n) return;
    for (int i = 0; i < shq_width(); i++) s->q[i] = dispatch_queue_create(name, dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, qos, 0));
    s->n = shq_width();
}
static void shq_async(shq_t *s, NSString *k, dispatch_block_t b) { dispatch_async(s->q[(NSUInteger)k.hash % (NSUInteger)s->n], b); }
// A marker on every lane into group g: once g is empty, everything queued on the lanes before the marking has run. Callers that must order it after enqueues mark under g_shpre_mu
static void shq_mark(shq_t *s, dispatch_group_t g) { for (int i = 0; i < s->n; i++) dispatch_group_async(g, s->q[i], ^{}); }
static shq_t g_shpre, g_shurg;   // the prefetch at ProgramSetShaders (utility QoS) / the lookahead's loads for this submission (user-initiated, shader_urgent)
static NSMutableSet<NSString *> *g_shpre_seen;
static os_unfair_lock g_shpre_mu = OS_UNFAIR_LOCK_INIT;
static _Atomic int g_shpre_stopping;
static void shpre_sync(void) { dispatch_group_t g = dispatch_group_create(); hl_unfair_lock(&g_shpre_mu); shq_mark(&g_shpre, g); shq_mark(&g_shurg, g); os_unfair_lock_unlock(&g_shpre_mu); hl_group_wait(g, DISPATCH_TIME_FOREVER); }   // unit tests: wait for every queued load
// The lookahead (prog_peek) found a stage of a draw later in this submission not loaded: load it now on the urgent lanes, beside the submit thread, instead of when its draw reaches
//   prog_get. The submit thread then takes it from the cache or shares the load in flight (shader_load_depth, which lends it this thread's urgency). At most 2 per lane queued
static _Atomic int g_shurg_live; static _Atomic uint64_t g_shurg_n, g_shurg_ns;
static void shader_urgent(NSString *k, int st) {
    if (!shpre_on() || st < 0 || atomic_load(&g_shurg_live) >= 2 * shq_width()) return;
    hl_unfair_lock(&g_shpre_mu);
    if (atomic_load(&g_shpre_stopping)) { os_unfair_lock_unlock(&g_shpre_mu); return; }
    shq_init(&g_shurg, "dm.nvn.sh-urg", s2a_qos(S2A_QOS_SHADER_URGENT));
    atomic_fetch_add(&g_shurg_live, 1);
    shq_async(&g_shurg, k, ^{ @autoreleasepool {
        if (!atomic_load(&g_shpre_stopping)) {
            uint64_t t0 = bp_now(); NSString *key = [k stringByAppendingString:@"_b"];
            if (shader_loadable(key) && shader_load(key, st, 0)) {
                uint64_t n = atomic_fetch_add(&g_shurg_n, 1) + 1, ns = atomic_fetch_add(&g_shurg_ns, bp_now() - t0) + (bp_now() - t0);
                if (!(n & (n - 1)) && n >= 16) MLOG("shader lookahead loads: %llu libraries loaded beside the submit thread for later draws of their submission, %.1f ms in all", (unsigned long long)n, ns / 1e6);
            }
        }
        atomic_fetch_sub(&g_shurg_live, 1);
    } });
    os_unfair_lock_unlock(&g_shpre_mu);
}
// 游戏登记程序时（ProgramSetShaders，通常在进场景 / 读区域时，早于第一次画它）在后台先取这对顶点 / 片元的随包拉取基础管线（hybrid_prefetch）：
//   预热清单只覆盖跑过的状态，新场景（例：入水）里清单外的对首遇时没有基础管线，只能跳过（角色闪白）或在提交线程上查（卡）。不读绘制状态：键按单采样、
//   不开 alpha-to-coverage 的中性状态填（基础管线颜色状态留空，基底键只看采样数 / a2c / a21 / 拓扑类，游戏绝大多数绘制落在这一把）。
//   自己四条 utility 道，两个栈、后进先出：第一帧之前登记的（开局一口气两千多个）进「开局栈」，等预热做完才查——放在着色器预取的道上、或开局就查，
//   会压住预取、和预热抢编译服务（11-25 实测第一帧 31 s → 70 s）；第一帧之后登记的（读新区域）进「局中栈」，立即查、最近登记的先查，
//   不排在开局那一批后面（11-25：只按先进先出、等预热，入水时开局那批才查了一半，首遇没有基础管线 547 次、角色闪白）
enum { PAIRPRE_LANES = 4 };
static NSMutableSet<NSString *> *g_pairpre_seen;   // g_shpre_mu
static NSMutableArray<NSArray<NSString *> *> *g_pairpre_live, *g_pairpre_boot;   // g_pairpre_lk
static os_unfair_lock g_pairpre_lk = OS_UNFAIR_LOCK_INIT;
static dispatch_queue_t g_pairpre_q[PAIRPRE_LANES];
static _Atomic uint64_t g_pairpre_n, g_pairpre_hit;
static int pairpre_lookup(NvShader *vs, NvShader *fs, int (*lookup)(const pso_key *, NvShader *, NvShader *)) {
    if (!vs || !fs) return -1;
    // Program registration also runs while the warm workers drop unused libraries.
    // A strong reference to NvShader alone does not keep its Metal functions attached.
    // Borrow both under the same lock as sh_release, without reviving an unused pair.
    hl_mutex_lock(&g_hyd_mu);
    int live = !vs->skel && !fs->skel && vs->fn && fs->fn;
    if (live) { vs->holds++; fs->holds++; }
    pthread_mutex_unlock(&g_hyd_mu);
    if (!live) return -1;
    pso_key k; memset(&k, 0, sizeof k);
    k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs;
    k.cfmt[0] = (uint32_t)MTLPixelFormatRGBA8Unorm; k.samples = 1; k.chmask = 0xffffffffu;
    pso_key_norm(&k, vs, fs, 0);
    int result = lookup(&k, vs, fs);
    hl_mutex_lock(&g_hyd_mu);
    vs->holds--; fs->holds--;
    pthread_mutex_unlock(&g_hyd_mu);
    return result;
}
#if TARGET_OS_OSX
static int pc_ready_pair(NSString *vk, NSString *fk);
#endif
static void pairpre_run(NSArray<NSString *> *ks) {
    shmap_load();
    NSString *vk = nil, *fk = nil;
    for (NSString *k in ks) { NSString *st = shmap_stage(k); int s_ = st ? stage_of(st) : -1; if (s_ == 0 && !vk) vk = k; else if (s_ == 1 && !fk) fk = k; }
    if (!vk || !fk) return;
    NSString *vkb = [vk stringByAppendingString:@"_b"], *fkb = [fk stringByAppendingString:@"_b"];
#if TARGET_OS_OSX
    if (pc_ready_pair(vkb, fkb)) { atomic_fetch_add(&g_pairpre_ready, 1); return; }
#endif
    if (!shader_loadable(vkb) || !shader_loadable(fkb)) return;
    NvShader *vs = shader_load(vkb, 0, 0), *fs = vs ? shader_load(fkb, 1, 0) : nil;
    int r = pairpre_lookup(vs, fs, hybrid_prefetch);
    if (r < 0) return;   // 已有 / 已查过 / 这对不走混合管线
    uint64_t m = atomic_fetch_add(&g_pairpre_n, 1) + 1, h = r ? atomic_fetch_add(&g_pairpre_hit, 1) + 1 : atomic_load(&g_pairpre_hit);
    if (!(m & (m - 1)) && m >= 16) MLOG("program registration: package pulling bases looked up for %llu new shader pairs off the frame path, %llu found", (unsigned long long)m, (unsigned long long)h);
}
// 每登记一对踢一次：取局中栈顶；局中栈空、预热已完就取开局栈顶；只剩开局栈而预热没完就等（等的时候照样先看局中栈）
static void pairpre_tick(void) {
    for (;;) {
        if (atomic_load(&g_shpre_stopping)) return;
        NSArray<NSString *> *ks = nil; int wait = 0;
        hl_unfair_lock(&g_pairpre_lk);
        if (g_pairpre_live.count) { ks = g_pairpre_live.lastObject; [g_pairpre_live removeLastObject]; }
        else if (g_pairpre_boot.count) { if (atomic_load(&g_warm_running)) wait = 1; else { ks = g_pairpre_boot.lastObject; [g_pairpre_boot removeLastObject]; } }
        os_unfair_lock_unlock(&g_pairpre_lk);
        if (ks) { @autoreleasepool { pairpre_run(ks); } return; }
        if (!wait) return;
        hl_usleep(50000);
    }
}
void nvn_be_pair_prefetch(const uint8_t (*keys)[8], int n) {
    if (n < 2 || !shpre_on() || !hybrid_on()) return;
    NSMutableArray<NSString *> *ks = [NSMutableArray array];
    for (int i = 0; i < n; i++) { const uint8_t *m = keys[i]; static const uint8_t z[8]; if (!memcmp(m, z, 8)) continue;
        [ks addObject:[NSString stringWithFormat:@"%02x%02x%02x%02x%02x%02x%02x%02x", m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7]]]; }
    if (ks.count < 2) return;
    NSString *pk = [ks componentsJoinedByString:@"|"];
    hl_unfair_lock(&g_shpre_mu);
    if (atomic_load(&g_shpre_stopping) || !g_shpre.n) { os_unfair_lock_unlock(&g_shpre_mu); return; }
    if (!g_pairpre_seen) { g_pairpre_seen = [NSMutableSet set]; g_pairpre_live = [NSMutableArray array]; g_pairpre_boot = [NSMutableArray array];
        for (int i = 0; i < PAIRPRE_LANES; i++) g_pairpre_q[i] = dispatch_queue_create("dm.nvn.pair-pre", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0)); }
    if ([g_pairpre_seen containsObject:pk]) { os_unfair_lock_unlock(&g_shpre_mu); return; }
    [g_pairpre_seen addObject:pk];
    hl_unfair_lock(&g_pairpre_lk); [atomic_load(&g_cur_frame) ? g_pairpre_live : g_pairpre_boot addObject:ks]; os_unfair_lock_unlock(&g_pairpre_lk);
    static _Atomic unsigned rr; dispatch_async(g_pairpre_q[atomic_fetch_add(&rr, 1) % PAIRPRE_LANES], ^{ pairpre_tick(); });
    os_unfair_lock_unlock(&g_shpre_mu);
}
void nvn_be_shader_prefetch(const uint8_t md[8]) {
    if (!shpre_on()) return;
    NSString *k = [NSString stringWithFormat:@"%02x%02x%02x%02x%02x%02x%02x%02x", md[0], md[1], md[2], md[3], md[4], md[5], md[6], md[7]];
    // Session stop takes this same lock: enqueue must finish before its drain marker can be submitted.
    hl_unfair_lock(&g_shpre_mu);
    if (atomic_load(&g_shpre_stopping)) { os_unfair_lock_unlock(&g_shpre_mu); return; }
    // S2Arm three tiers (commander 10-27): the hot set (the prewarm lists' lines) is built before the first frame (warm_start); the rest of the programs the game creates are loaded here at
    //   utility QoS on the lanes (shq_t), off the main and game threads; one a program draws with before its turn comes is loaded on the submit thread then (shader_get), or ahead of
    //   it by the lookahead (shader_urgent)
    if (!g_shpre.n) { shq_init(&g_shpre, "dm.nvn.sh-pre", s2a_qos(S2A_QOS_SHADER_PREFETCH)); g_shpre_seen = [NSMutableSet set]; }
    if ([g_shpre_seen containsObject:k]) { os_unfair_lock_unlock(&g_shpre_mu); return; }
    [g_shpre_seen addObject:k];
    shq_async(&g_shpre, k, ^{ @autoreleasepool {
        if (atomic_load(&g_shpre_stopping)) return;
        shmap_load();
        NSString *stage = shmap_stage(k); int st = stage ? stage_of(stage) : -1;
        uint64_t t0 = bp_now(); NSString *key = [k stringByAppendingString:@"_b"];
        // 没有阶段（空库键：映射要等翻译完才登记）/ 还不可加载（缺库键在后台翻译中）：不把这个键永久记成见过——翻译完成后 dsh_eager_start 再调一次本函数，那次要能真正入队
        //   编 Metal 库（12-12 冷缓存缺口：原先第一次就记成见过，翻译完没人编库，首遇在提交线程上现编）
        if (st < 0 || !shader_loadable(key)) {
            if (st >= 0) atomic_fetch_add_explicit(&g_cold_skips, 1, memory_order_relaxed);
            hl_unfair_lock(&g_shpre_mu); [g_shpre_seen removeObject:k]; os_unfair_lock_unlock(&g_shpre_mu);
            return; }
        NvShader *sh = shader_load(key, st, 0);
        if (!sh) return;   // the submit thread loads it again and logs the red line
        WarmItem *item = [WarmItem new]; item->kind = 3; item->key = key; item->shader = sh;
        warm_enqueue(item);
        uint64_t d = bp_now() - t0, n = atomic_fetch_add(&g_shpre_n, 1) + 1, ns = atomic_fetch_add(&g_shpre_ns, d) + d;
        if (!(n & (n - 1)) && n >= 64) MLOG("shader prefetch: %llu libraries loaded off the frame path on %d lanes, %.1f ms in all", (unsigned long long)n, g_shpre.n, ns / 1e6);
    } });
    os_unfair_lock_unlock(&g_shpre_mu);
}
// 管线行里顶点 / 片元库名的键部分规范化（key_canon16）
static void skey_canon(pso_skey *sk) {
    char *f[2] = { sk->vs, sk->fs }; size_t n[2] = { sizeof sk->vs, sizeof sk->fs };
    for (int i = 0; i < 2; i++) {
        NSString *a = warm_key(f[i], n[i]), *b = lib_name_canon(a);
        if (b != a && b.length < n[i]) { memset(f[i], 0, n[i]); memcpy(f[i], b.UTF8String, b.length); }
    }
}
// The lists' lines as tasks; *lines: the lines they hold
// marks（可 NULL）：本次读到的 F 行（规整后的种子键）交给调用方（warm_front_apply）。不放全局：清单会被几条线程同时解析
//   （云端种子在另一条队列上、本机清单同时在预热路径上），全局在这里重新赋值会被并发释放（12-11 t_nvn_warm_fb ⑫ 4 线程 × 30 轮崩在 objc_release）
static unsigned long long warm_mark_frames(void) { const char *e = getenv("DM_PSO_MARK_FRAMES"); return e && *e ? strtoull(e, NULL, 10) : 300; }   // 放行只等帧号 ≤ N 的标记；0 = 标记机制关
static int warm_marks_on(void) { return warm_mark_frames() > 0; }
#if TARGET_OS_OSX
static _Atomic int g_pc_ready;   // 整张清单上次就编完了（pc_ready_check）：这一局不再从头跑一遍，见 warm_bump
static long g_pc_sweep = -1;     // 那样的一局开局要先取好的行数（排在最前面）；-1 = 整张清单
#endif
static NSArray<WarmTask *> *warm_parse_marks(NSArray<NSString *> *paths, long *lines, NSSet<NSData *> **marks) {
    NSMutableSet<NSData *> *mk = [NSMutableSet set];
    unsigned long long mark_n = warm_mark_frames();   // 放行只等帧号 ≤ N 的标记（见 warm_front_apply）
    const char *env = getenv("DM_PSO_RECENT_FIRST");
    NSMutableSet<NSData *> *recent = marks && mark_n && !(env && !strcmp(env, "0")) ? [NSMutableSet set] : nil;
    NSMutableArray<WarmTask *> *tasks = [NSMutableArray array];
    NSMutableSet<NSString *> *seen = [NSMutableSet set], *stale = [NSMutableSet set]; long n = 0;
#if TARGET_OS_OSX
    // 本机清单里的行（F 行除外）。包里的清单先读，同一行在本机清单里再出现时按重复跳过：「这台机器用过」要在建那条任务时就按这张表记上，
    //   不然包里也有的那些（01-02 M1 Pro：95 条网格行里 70 条）不算用过，整张编完的开局就不先取，读档进场时由提交线程一条一条等
    NSMutableSet<NSString *> *used = [NSMutableSet set];
    // 计算管线同一个漏洞：包里有的不再录进本机清单，用过没有要看 shader_seen.tsv（hle_nvn.c seen_note，每支用到的着色器一行，键后面是阶段序号、认不出是不是计算，
    //   不是的配不上 C 行）。01-02 M1 Pro：用过 567 支、只认得 9 支；死亡后重进场景那一帧登记完马上派发，提交线程一条一条等归档，1.2 秒
    for (NSString *path in paths) if ([path isEqualToString:pso_user_path() ?: @""]) {
        for (NSString *l in [[NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil] componentsSeparatedByString:@"\n"]) if (l.length && ![l hasPrefix:@"F\t"]) [used addObject:l];
        NSString *sf = [path.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"shader_seen.tsv"];
        for (NSString *l in [[NSString stringWithContentsOfFile:sf encoding:NSUTF8StringEncoding error:nil] componentsSeparatedByString:@"\n"])
            if (l.length > 17 && [l characterAtIndex:16] == '\t') [used addObject:[NSString stringWithFormat:@"C\t%@_b", [l substringToIndex:16]]];
    }
#endif
    for (NSString *path in paths) {
        NSString *txt = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
        if (!txt) { MLOG("【红】 cannot read prewarm list: %s", path.UTF8String); continue; }
        { unsigned long nl = 0; for (NSString *l in [txt componentsSeparatedByString:@"\n"]) nl += l.length && ![l hasPrefix:@"#"] && ![l hasPrefix:@"F\t"];
          MLOG("pipeline prewarm list %s: %lu lines", path.UTF8String, nl); }   // Diagnostics: how many lines each manifest gave (when a device warms up 0, shows which one was missing)
        for (NSString *line in [txt componentsSeparatedByString:@"\n"]) {
            if (!line.length || [line hasPrefix:@"#"] || [seen containsObject:line]) continue;
            [seen addObject:line];
            NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
            WarmTask *t = nil;
            if ([c[0] isEqualToString:@"F"]) {   // 首帧标记（见 warm_front_apply）：同 R 行的规整，不是要建的行、不计行数
                pso_skey sk; if (c.count < 3 || pso_skey_parse(c[1].UTF8String, &sk)) continue;
                const char *fe = c[2].UTF8String; char *fend; unsigned long long fr = strtoull(fe, &fend, 10);
                if (fend == fe || *fend || (fr > mark_n && (!recent || fr > FFREC_FRAMES))) continue;
                skey_canon(&sk); sk.k.fc &= (uint8_t)fc_mask();
                [(fr <= mark_n ? mk : recent) addObject:[NSData dataWithBytes:&sk length:sizeof sk]]; continue;
            }
            // S2Arm #800: a reduction-variant pipeline line (an R line's fc, a C line's third column: recorded where a GPU without the native reduction built one; the package's seed may
            //   carry them) is built as fc & the bits this GPU runs (se_mask): 0 on an Apple10 GPU, where it is the main0 pipeline and goes when another line already names that
            int wmask = fc_mask();
            int fc = 0;
            if ([c[0] isEqualToString:@"C"] && c.count >= 3) {
                fc = (int)strtol(c[2].UTF8String, NULL, 16) & wmask;
                NSString *ml = fc ? [NSString stringWithFormat:@"C\t%@\t%x", c[1], fc] : [@"C\t" stringByAppendingString:c[1]];
                if (![ml isEqualToString:line]) { if ([seen containsObject:ml]) continue; [seen addObject:ml]; }
            }
            if (([c[0] isEqualToString:@"S"] && c.count >= 3) || ([c[0] isEqualToString:@"C"] && c.count >= 2)) {
                NSString *ck = lib_name_canon(c[1]);   // 更新前按第 1 代键记的行（key_alias.tsv）
                if (!ck.length || warm_stale(ck, stale)) continue;
                t = [WarmTask new]; t->kind = [c[0] isEqualToString:@"S"] ? 0 : 2; t->key = ck; t->stage = t->kind ? 5 : c[2].intValue; t->fc = t->kind ? fc : 0; [tasks addObject:t];
            } else if ([c[0] isEqualToString:@"R"] && c.count >= 2) {
                pso_skey sk; if (pso_skey_parse(c[1].UTF8String, &sk)) continue;
                if (warm_fmt_drop(&sk, line)) continue;   // Metal 当场中止的格式组合（外来清单行，pso_key_fmt_bad）
                skey_canon(&sk);
                if (sk.k.fc & ~wmask) {
                    sk.k.fc &= (uint8_t)wmask; char hx[sizeof sk * 2 + 1]; pso_skey_hex(&sk, hx);
                    NSString *ml = [@"R\t" stringByAppendingString:@(hx)]; if ([seen containsObject:ml]) continue; [seen addObject:ml];
                }
                NSString *vkey = warm_key(sk.vs, sizeof sk.vs), *fkey = warm_key(sk.fs, sizeof sk.fs);
                if (!vkey.length || warm_stale(vkey, stale) || (fkey.length && warm_stale(fkey, stale))) continue;
                // One task per R line (11-06, Xenoblade 3 on 测试设备1): lines used to be grouped per (vertex, fragment) pair and a pair's pipelines built one after another on one
                //   worker; its list has a pair with 73 lines, so the prepare step's last lines ran on one core while the rest idled and the first frame waited the whole 15 s cap with
                //   12497 of 12523 lines done. The shaders' loads are shared anyway (shader_load_depth: one load per key, waiters join the one in flight), so the pair bought nothing
                t = [WarmTask new]; t->kind = 1; t->vkey = vkey; t->fkey = fkey; t->rs = [NSMutableArray arrayWithObject:[NSData dataWithBytes:&sk length:sizeof sk]]; [tasks addObject:t];
            } else if ([c[0] isEqualToString:@"M"] && c.count >= 4) {   // a task / mesh pipeline (nvn_geometry.inc mtk_record): the mesh shader in the vertex place, then the task shader key ("-": none) and the padded variant's mask
                pso_skey sk; if (pso_skey_parse(c[1].UTF8String, &sk)) continue;
                if (warm_fmt_drop(&sk, line)) continue;
                skey_canon(&sk);
                NSString *mkey = warm_key(sk.vs, sizeof sk.vs), *fkey = warm_key(sk.fs, sizeof sk.fs), *tkey = [c[2] isEqualToString:@"-"] ? @"" : c[2];
                if (!mkey.length || warm_stale(mkey, stale) || (fkey.length && warm_stale(fkey, stale)) || (tkey.length && warm_stale(tkey, stale))) continue;
                t = [WarmTask new]; t->kind = 4; t->vkey = mkey; t->fkey = fkey; t->tkey = tkey; t->pad = (uint32_t)strtoul(c[3].UTF8String, NULL, 16);
                t->rs = [NSMutableArray arrayWithObject:[NSData dataWithBytes:&sk length:sizeof sk]]; [tasks addObject:t];
            } else continue;
#if TARGET_OS_OSX
            t->mine = t->kind && [used containsObject:line];
#endif
            n++;
        }
    }
    // 同一对网格 / 片元（同一 pso_skey、同一任务着色器）既有补齐行（pad ≠ 0）又有不补齐行（pad 0）：不补齐那行丢掉。不补齐的那条是被拒过的——网格没写片元读的
    //   user(locn)，绘制路径被拒后才要补齐变体（mtk_pso / vp_ask），但请求编译时已把 pad 0 记进 pso_user.tsv、又被收进包的种子；照它预热必拒（D-75KF 等 32 张卡，
    //   0400486024DEC000 植被 6d42a320e50657a3 / 5ee0857829bbb3fd：iOS 报 locn5 不配、部分 Mac 编译服务连接中断 XPC_ERROR_CONNECTION_INTERRUPTED）
    { NSMutableSet<NSString *> *padded = [NSMutableSet set];
      for (WarmTask *t in tasks) if (t->kind == 4 && t->pad) [padded addObject:[NSString stringWithFormat:@"%@|%@", [t->rs[0] base64EncodedStringWithOptions:0], t->tkey]];
      if (padded.count) {
          NSIndexSet *drop = [tasks indexesOfObjectsPassingTest:^BOOL(WarmTask *t, NSUInteger i, BOOL *stop) { (void)i; (void)stop;
              return t->kind == 4 && !t->pad && [padded containsObject:[NSString stringWithFormat:@"%@|%@", [t->rs[0] base64EncodedStringWithOptions:0], t->tkey]]; }];
          if (drop.count) { MLOG("pipeline prewarm: %lu unpadded task / mesh lines dropped (the same pair has a padded line: the unpadded one was refused)", (unsigned long)drop.count);
                            [tasks removeObjectsAtIndexes:drop]; n -= (long)drop.count; }
      } }
    // 顺序照清单（M 行由种子生成时放在头一千条图形 / 计算行之后，graphics/tools/direct/pso_seed.py M_AFTER），这里不再把 M 行提到队头：
    //   提到队头时网格行占满头几十秒、开机即发热（测试设备一局：42 条两路 32 秒、热到 2）
    // 但 1cacd6b1a 之前出的包清单里没有 M 行：网格行全来自本机录的 pso_user.tsv，排在包内几万条行后面，读档时还没编到，网格绘制当场等后台建
    //   （12-02 一款动作冒险游戏 M1 Pro：读档那一帧 14.6 s、32 次等待共 15 s；1cacd6b1a 之前 0.7 s、0 次）。所以照种子同一条规则补一次：
    //   排在第 WARM_M_AFTER 条图形 / 计算行之后的 M 行挪到那一处（保持相对次序）；新包的 M 行本来就在那里，不动；不足这么多行时不动
    enum { WARM_M_AFTER = 1000 };   // 同 pso_seed.py M_AFTER
    { NSUInteger at = NSNotFound, rc = 0;
      for (NSUInteger i = 0; i < tasks.count; i++) if ((tasks[i]->kind == 1 || tasks[i]->kind == 2) && ++rc == WARM_M_AFTER) { at = i + 1; break; }
      if (at != NSNotFound) {
          NSIndexSet *late = [tasks indexesOfObjectsPassingTest:^BOOL(WarmTask *t, NSUInteger i, BOOL *stop) { (void)stop; return i >= at && t->kind == 4; }];
          if (late.count) {
              NSArray<WarmTask *> *ms = [tasks objectsAtIndexes:late]; [tasks removeObjectsAtIndexes:late];
              [tasks insertObjects:ms atIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(at, ms.count)]];
              MLOG("pipeline prewarm: %lu task / mesh lines after the first %d graphics / compute lines moved up to there (the list predates mesh rows in the package seed)", (unsigned long)ms.count, (int)WARM_M_AFTER);
          } } }
    // The first-frame gate still waits only for mk. Prioritize other known early graphics states in
    // the background. Do not synthesize pipelines from F rows, promote expensive meshes or change
    // cloud/prebuild consumers. Duplicate marks always keep their earliest priority.
    if (recent.count) {
        [recent minusSet:mk];
        NSIndexSet *hits = [tasks indexesOfObjectsPassingTest:^BOOL(WarmTask *t, NSUInteger i, BOOL *stop) {
            (void)i; (void)stop;
            return t->kind == 1 && t->rs.count == 1 && [recent containsObject:t->rs[0]];
        }];
        if (hits.count) {
            NSArray *earlier = [tasks objectsAtIndexes:hits]; for (WarmTask *t in earlier) t->mine = 1;
            [tasks removeObjectsAtIndexes:hits];
            [tasks insertObjects:earlier atIndexes:[NSIndexSet indexSetWithIndexesInRange:NSMakeRange(0, hits.count)]];
            MLOG("pipeline prewarm: %lu previously used background pipelines moved up", (unsigned long)hits.count);
        }
    }
    if (marks) *marks = mk;
    *lines = n; return tasks;
}
static NSArray<WarmTask *> *warm_parse(NSArray<NSString *> *paths, long *lines) { return warm_parse_marks(paths, lines, NULL); }   // 不要标记的调用方
// 预热插队（11-06 卡顿线，异度3 测试设备1 冷装读档）：清单按录制局「首次用到的先后」排，读档直接进的场景，它的管线在 12796 行的清单里排第 12679–12744 行；
//   加载页到点放行时只编到第 5341 行，场景第一帧整个 G-buffer 都是新开的目标（不能跳），13 条管线排在后台队列里没编到，提交线程干等，最长一条 2714 ms。
//   游戏读档装载场景时先登记着色器程序（ProgramSetShaders，见上面 prog 登记处）、几秒后才画第一帧：登记那一刻按（顶点键，片元键）在清单里查到这对的 R 行，
//   放进急件队列；工人领下一行时先领急件（warm_pick）。每行一个「已领」标记，急件和顺序两条路谁先领谁编，不重复编；在编的同键首遇照旧由 par_render 在途合并
static os_unfair_lock g_wu_lock = OS_UNFAIR_LOCK_INIT;
static NSDictionary<NSString *, NSArray<NSNumber *> *> *g_wu_pairs;   // "顶点键|片元键" → R 行下标；nil = 当前没有在跑的预热
static NSMutableArray<NSNumber *> *g_wu_q;                             // 急件下标（先进先出）
static _Atomic(uint8_t) *g_wu_claim; static long g_wu_n;                // 每行「已领」标记
static NSDictionary<NSData *, NSNumber *> *g_wu_rows;               // R 行的种子键（pso_skey）→ 下标：首遇等待分类用（fu_list_class），预热结束后保留
static _Atomic uint64_t g_wu_bumped, g_wu_taken;                        // 放进急件的行数 / 由急件路领走编的行数
static void warm_urgent_index(NSArray<WarmTask *> *tasks) {
    NSMutableDictionary<NSString *, NSMutableArray<NSNumber *> *> *m = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSData *, NSNumber *> *rows = [NSMutableDictionary dictionary];
    for (NSUInteger i = 0; i < tasks.count; i++) { WarmTask *t = tasks[i];
#if TARGET_OS_OSX
        if (t->kind == 2 && t->key) { NSString *k = [t->key stringByAppendingString:@"|" WARM_CS]; if (!m[k]) m[k] = [NSMutableArray array]; [m[k] addObject:@(i)]; }
#endif
        if (t->kind != 1 && t->kind != 4) continue;
        NSString *k = [NSString stringWithFormat:@"%@|%@", t->vkey, t->fkey ?: @""];
        NSMutableArray *a = m[k]; if (!a) m[k] = a = [NSMutableArray array]; [a addObject:@(i)];
        for (NSData *r in t->rs) if (!rows[r]) rows[r] = @(i); }
    _Atomic(uint8_t) *c = calloc(tasks.count ? tasks.count : 1, sizeof *c);
    hl_unfair_lock(&g_wu_lock); free((void *)g_wu_claim); g_wu_claim = c; g_wu_n = (long)tasks.count; g_wu_pairs = m; g_wu_rows = rows; g_wu_q = [NSMutableArray array]; os_unfair_lock_unlock(&g_wu_lock);
}
static void warm_urgent_end(void) {
#if TARGET_OS_OSX
    if (atomic_load(&g_pc_ready)) return;   // 整局都按登记取（pc_urgent_kick）
#endif
    hl_unfair_lock(&g_wu_lock); g_wu_pairs = nil; [g_wu_q removeAllObjects]; os_unfair_lock_unlock(&g_wu_lock); }   // 标记数组留给还没退出的工人读（随下一次索引换掉）
// 工人领下一行：先急件，再按清单顺序；已领的跳过。→ 下标，-1 = 没有了
static void warm_fu_yield(void) {
    if (fu_yield_on() && atomic_load(&g_fu_waiting)) {   // 首遇让路：提交线程在等首遇管线时不领新行
        uint64_t t0 = bp_now(); atomic_fetch_add(&g_fu_yield_in, 1);
        while (atomic_load(&g_fu_waiting) && (bp_now() - t0) < FU_YIELD_MAX_MS * 1000000ull && !dm_gfx_session_stopping()) hl_usleep(500);
        atomic_fetch_add(&g_fu_yield_n, 1); atomic_fetch_add(&g_fu_yield_ns, bp_now() - t0); atomic_fetch_sub(&g_fu_yield_in, 1);
    }
}
static void warm_yield(void) {
    warm_fu_yield();
#if TARGET_OS_OSX
    while (atomic_load_explicit(&g_pc_hold, memory_order_relaxed) && !dm_gfx_session_stopping()) {   // 玩家暂停了：只有急件（场景马上要画的）照编
        hl_unfair_lock(&g_wu_lock); NSUInteger urgent = g_wu_q.count; os_unfair_lock_unlock(&g_wu_lock);
        if (urgent) break;
        hl_usleep(20000);
    }
#endif
}
// 只领急件（先建基础那一遍里，游戏刚登记的程序的精确管线照旧先编）：→ 下标，-1 = 没有急件
static long warm_pick_urgent(void) {
    for (;;) {
        long i = -1;
        hl_unfair_lock(&g_wu_lock); if (g_wu_q.count) { i = g_wu_q[0].longValue; [g_wu_q removeObjectAtIndex:0]; } _Atomic(uint8_t) *c = g_wu_claim; long cn = g_wu_n; os_unfair_lock_unlock(&g_wu_lock);
        if (i < 0) return -1;
        if (!c || i >= cn || !atomic_exchange(&c[i], 1)) { atomic_fetch_add(&g_wu_taken, 1); return i; }
    }
}
static long warm_pick(_Atomic long *next, long n) {
    warm_yield();
    for (;;) {
        long i = -1;
        hl_unfair_lock(&g_wu_lock); if (g_wu_q.count) { i = g_wu_q[0].longValue; [g_wu_q removeObjectAtIndex:0]; } _Atomic(uint8_t) *c = g_wu_claim; long cn = g_wu_n; os_unfair_lock_unlock(&g_wu_lock);
        int urgent = i >= 0;
        if (!urgent) { i = atomic_fetch_add(next, 1); if (i >= n) return -1; }
        if (!c || i >= cn || !atomic_exchange(&c[i], 1)) { if (urgent) atomic_fetch_add(&g_wu_taken, 1); return i; }
    }
}
#if TARGET_OS_OSX
// 整张清单已经编完的一局（g_pc_ready）：后台不再从头跑清单（01-01 M1 Pro：几万行跑 480 秒、一直吃两个多核、多占 1.5 GB，而那一局用到的只有两千来行），
//   只取开局那一批（g_pc_sweep），之后游戏登记到哪支程序就取哪支的行。跑清单的工人已经收工，取急件的由这里派，至多 PC_URGENT_MAX 路
enum { PC_URGENT_MAX = 3 };
static NSArray<WarmTask *> *g_pc_tasks; static _Atomic int g_pc_uw;
static void warm_task(WarmTask *t); static long warm_pick_urgent(void);
static void pc_urgent_kick(void) {
    if (!atomic_load(&g_pc_ready)) return;
    int n = atomic_load(&g_pc_uw);
    do { if (n >= PC_URGENT_MAX) return; } while (!atomic_compare_exchange_weak(&g_pc_uw, &n, n + 1));
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ @autoreleasepool { PAR_WHO_SCOPE(PAR_WHO_EXACT);   // 同 WARM_BG_QOS
        long i; while (!dm_gfx_session_stopping() && (i = warm_pick_urgent()) >= 0) warm_task(g_pc_tasks[(NSUInteger)i]);
        atomic_fetch_sub(&g_pc_uw, 1);
        hl_unfair_lock(&g_wu_lock); NSUInteger left = g_wu_q.count; os_unfair_lock_unlock(&g_wu_lock);
        if (left && !dm_gfx_session_stopping()) pc_urgent_kick();   // 退出前一刻又来了
    } });
}
// 清单还没读完就登记了的程序（开局头几支）：记下来，索引好了补取。从头跑清单的一局用不着（早晚轮到）
static NSMutableArray<NSArray *> *g_pc_early; static int g_pc_indexed;   // g_wu_lock
static int pc_early(const char *vk, const char *fk) {   // fk = nil：只有一个阶段的程序
    hl_unfair_lock(&g_wu_lock); int keep = !g_pc_indexed && !(fk && g_wu_pairs);   // 成对的：插队索引在了就直接查
    if (keep) { if (!g_pc_early) g_pc_early = [NSMutableArray array]; if (g_pc_early.count < 20000) [g_pc_early addObject:fk ? @[@(vk), @(fk)] : @[@(vk)]]; }
    os_unfair_lock_unlock(&g_wu_lock); return keep;
}
// 只有顶点或只有片元的程序：按对查不到，两个阶段都登记过的行才取（同云端种子 cloud_od_stage）
static warm_od g_pc_od;   // g_wu_lock；只在 g_pc_ready 时建
static void warm_bump_stage(const char *k) {
    if (!k || pc_early(k, nil) || !atomic_load(&g_pc_ready)) return;
    uint64_t h = warm_od_hash1(k); if (!h) return; long rows[64], n; uint64_t added = 0;
    do {
        hl_unfair_lock(&g_wu_lock); n = g_pc_od.n ? warm_od_stage(&g_pc_od, h, rows, 64) : 0;
        for (long i = 0; i < n; i++) if (rows[i] < g_wu_n && !atomic_load(&g_wu_claim[rows[i]])) { [g_wu_q addObject:@(rows[i])]; added++; }
        os_unfair_lock_unlock(&g_wu_lock);
    } while (n == 64);
    if (added) { atomic_fetch_add(&g_wu_bumped, added); pc_urgent_kick(); }
}
static void warm_bump(const char *vk, const char *fk);
static void pc_ready_index(NSArray<WarmTask *> *tasks) {
    NSUInteger n = tasks.count; uint64_t *keys = calloc(n + 1, sizeof *keys), *vk = calloc(n + 1, sizeof *vk), *fk = calloc(n + 1, sizeof *fk); warm_od o; memset(&o, 0, sizeof o);
    for (NSUInteger i = 0; keys && vk && fk && i < n; i++) { WarmTask *t = tasks[i]; if (t->kind != 1 && t->kind != 4) continue;
        keys[i] = warm_od_hash(t->vkey.UTF8String, t->fkey.length ? t->fkey.UTF8String : NULL); if (!keys[i]) keys[i] = 1;
        vk[i] = warm_od_hash1(t->vkey.UTF8String); fk[i] = t->fkey.length ? warm_od_hash1(t->fkey.UTF8String) : 0; }
    int ok = keys && vk && fk && !warm_od_build(&o, keys, (long)n) && !warm_od_build_stage(&o, keys, vk, fk); free(keys); free(vk); free(fk);
    if (!ok) { warm_od_free(&o); return; }   // 内存不够：只有一个阶段的程序照首遇走
    hl_unfair_lock(&g_wu_lock); warm_od_free(&g_pc_od); g_pc_od = o; os_unfair_lock_unlock(&g_wu_lock);
}
// 这一对的精确管线上次就编完了，登记时直接从归档取（warm_bump）：不再替它取拉取基础管线。那一条在包里没特化，取一次就要把两个阶段重新特化一遍
//   （01-02 M1 Pro：读档进场后四路一直在做，编译服务吃两个多核，提交线程要的着色器库排在它们后面等了 5 秒）
static int pc_ready_pair(NSString *vk, NSString *fk) {
    if (!atomic_load(&g_pc_ready)) return 0;
    NSString *k = [NSString stringWithFormat:@"%@|%@", vk, fk];
    hl_unfair_lock(&g_wu_lock); int in = g_wu_pairs[k] != nil; os_unfair_lock_unlock(&g_wu_lock); return in;
}
static void pc_indexed(NSArray<WarmTask *> *tasks) {   // warm_urgent_index 之后
    if (g_pc_sweep >= 0) { pc_ready_index(tasks); g_pc_tasks = tasks; atomic_store(&g_pc_ready, 1); }
    hl_unfair_lock(&g_wu_lock); g_pc_indexed = 1; NSArray<NSArray *> *e = g_pc_early; g_pc_early = nil; os_unfair_lock_unlock(&g_wu_lock);
    for (NSArray<NSString *> *p in e) if (p.count == 2) warm_bump(p[0].UTF8String, p[1].UTF8String); else warm_bump_stage(p[0].UTF8String);
    pc_urgent_kick();   // 两个索引之间登记的已经在急件里，没人派
}
#endif
static void warm_bump(const char *vk, const char *fk) {
    if (!vk) return;
#if TARGET_OS_OSX
    if (pc_early(vk, fk ? fk : "")) return;
#endif
    NSString *k = [NSString stringWithFormat:@"%s|%s", vk, fk ? fk : ""]; uint64_t added = 0;
    hl_unfair_lock(&g_wu_lock);
    NSArray<NSNumber *> *rows = g_wu_pairs[k];
    for (NSNumber *r in rows) if (r.longValue < g_wu_n && !atomic_load(&g_wu_claim[r.longValue])) { [g_wu_q addObject:r]; added++; }
    os_unfair_lock_unlock(&g_wu_lock);
#if TARGET_OS_OSX
    if (added) pc_urgent_kick();
#endif
    if (added) { uint64_t n = atomic_fetch_add(&g_wu_bumped, added) + added;
        if (!((n - added) & (n - added - 1)) || n == added) MLOG("pipeline prewarm: the game registered a program whose pipelines were still queued: %llu lines moved to the front so far (%llu taken from the front)", (unsigned long long)n, (unsigned long long)atomic_load(&g_wu_taken)); }
}
// 首遇等待分类（#1001：两级建管线之前先量，种子 / 预热接住之后还剩多少首遇）：按这条管线记进 pso_user.tsv 的同一把种子键查本局的预热清单。
//   -1 本局没有预热清单；0 清单里没有（完全没见过）；1 在清单里、预热还没轮到（种子接住了，只是轮次晚）；2 在清单里、已被预热领走（在编，首遇在等同一条）
static int fu_list_class(const pso_key *k, NvShader *vs, NvShader *fs) {
    pso_skey sk; pso_skey_from(k, vs, fs, g_pso_lmap != NULL, g_pso_lmap ? &g_pso_fz : NULL, &sk);
    NSData *d = [[NSData alloc] initWithBytesNoCopy:&sk length:sizeof sk freeWhenDone:NO];   // 不进自动释放池（提交线程上没有会清空的池）
    hl_unfair_lock(&g_wu_lock);
    NSNumber *r = g_wu_rows[d]; int c = !g_wu_rows ? -1 : !r ? 0 : (r.longValue < g_wu_n && g_wu_claim && atomic_load(&g_wu_claim[r.longValue])) ? 2 : 1;
    os_unfair_lock_unlock(&g_wu_lock);
    return c;
}
// 首帧标记（12-10）：首次开局（换包后、前端说本包没完整预热过）首帧前要等清单全部领完才放行——真机出包预建后 3481 行全从归档取，仍要 4.4 秒，
//   开局头一段真用到的只是其中一部分。开局时把头 FFREC_FRAMES 帧（含首帧前，1800 ≈ 30 帧/秒下 60 秒）每次取管线的种子键（同 R 行那把 pso_skey）
//   连同第一次用到的帧号记下，窗口末帧写进 pso_user.tsv 的 F 行（F<TAB>pso_skey<TAB>帧号）。放行只等帧号 ≤ N 的（DM_PSO_MARK_FRAMES，缺省 300 ≈ 10 秒）：
//   记录与放行分开，一局记录就能画出「头 X 帧要几条」的曲线，按拐点定 N，调 N 不用重跑记录局。窗口不能只到首帧：12-10 真机 x9e，宿主的首帧上屏
//   在提交线程取第一条管线之前（首帧常驻 tables 0），首帧前的集合是空的；那一款第一次首用等待在帧 276
//   （键同 R 行格式；只追加、按整行去重，同 pso_user_record；多局同键不同帧号各留一行，读时任一行 ≤ N 即算）。F 行是游戏侧信息（这款游戏开局画哪些管线），
//   跟 R 行走同一条路进种子：真机局 / Mac 局 / 手机出包收 pso_user.tsv → run_knowledge.py → pso_seed.py 写进随包 pso_manifest.tsv，
//   所以玩家出完包的第一次开局就有标记。开局读清单时 warm_parse 收 F 行（同 R 行的规整），带标记的行排到最前，首帧前只等它们全部领走
//   （WARM_WHY_MARK），其余照旧转后台；在编的那几条同 TAIL：游戏真用到时首遇按同键等那一条（不重编）。没有 F 行 / 一条都对不上：同原先
// 提交线程每次命中已建管线也会走这里。按完整的种子键查表，值为首帧号 + 1（0 表示空槽）。
// 等窗口结束才把每个唯一键与清单核对一次。取管线时不再为重复键分配 NSData。
static nvn_hmap g_ffrec = {.klen = sizeof(pso_skey)};
static long g_warm_mk;   // 本局清单最前面带首帧标记的行数（0 = 没有标记）
static void ffrec_note(const pso_skey *sk, uint64_t frame) {
    uintptr_t old = (uintptr_t)nvn_hm_get(&g_ffrec, sk);
    if (!old || frame < old - 1) nvn_hm_put(&g_ffrec, sk, (void *)(uintptr_t)(frame + 1));
}
static void ffrec_clear(void) {
    free(g_ffrec.slots); g_ffrec = (nvn_hmap){.klen = sizeof(pso_skey)};
}
typedef struct { const pso_skey *sk; uint64_t frame; } ffrec_item;
static int ffrec_order(const void *a, const void *b) {
    const ffrec_item *x = a, *y = b;
    return x->frame < y->frame ? -1 : x->frame > y->frame ? 1 : memcmp(x->sk, y->sk, sizeof(pso_skey));
}
static void ffrec_commit(void) { @autoreleasepool {
    if (!g_ffrec.n) return;
    // 只排指针，键在写完后统一释放。
    __attribute__((objc_precise_lifetime)) NSMutableData *scratch = [NSMutableData dataWithLength:g_ffrec.n * sizeof(ffrec_item)];
    ffrec_item *items = scratch.mutableBytes;
    unsigned n = 0;
    for (uint32_t i = 0; i < g_ffrec.cap; i++) if (g_ffrec.ctrl[i]) {
        const pso_skey *sk = (const pso_skey *)nvn_hm_key_at_c(&g_ffrec, i);
        items[n++] = (ffrec_item){sk, (uintptr_t)nvn_hm_val_at(&g_ffrec, i) - 1};
    }
    qsort(items, n, sizeof *items, ffrec_order);
    long listed = 0; hl_unfair_lock(&g_wu_lock); NSDictionary *rows = g_wu_rows; os_unfair_lock_unlock(&g_wu_lock);
    __block long listed_ = 0;
    dispatch_sync(pso_rec_queue(), ^{
    int wrote = 0; FILE *file = pso_user_file();
    if (file) pso_user_seen_load();
    for (unsigned j = 0; j < n; j++) {
        const pso_skey *sk = items[j].sk;
        if (rows.count) {
            NSData *d = [[NSData alloc] initWithBytesNoCopy:(void *)sk length:sizeof *sk freeWhenDone:NO];
            listed_ += rows[d] != nil;
        }
        if (!file) continue;
        enum { prefix = 2 + PSO_MARK_HEX };
        char line[prefix + sizeof("\t18446744073709551615\n")] = "F\t";
        pso_skey_hex(sk, line + 2);
        int len = snprintf(line + prefix, sizeof line - prefix, "\t%llu\n", (unsigned long long)items[j].frame);
        if (len < 2 || (size_t)len >= sizeof line - prefix) MDIE("invalid pipeline first-use frame length: %d", len);
        if (!pso_remember_line(g_pso_user_seen, line, prefix + (size_t)len - 1)) continue;
        fputs(line, file);
        wrote = 1;
    }
    if (wrote) fflush(file);
    });
    listed = listed_;
    static const unsigned long long at[] = {30, 60, 120, 300, 600, 900, 1200, FFREC_FRAMES}; char cv[256]; int o = 0;
    unsigned used = 0;
    for (size_t i = 0; i < sizeof at / sizeof *at; i++) {
        while (used < n && items[used].frame <= at[i]) used++;
        o += snprintf(cv + o, sizeof cv - o, "%s<=%llu: %u", i ? ", " : "", at[i], used);
    }
    ffrec_clear();
    MLOG("pipeline prepare: the first %d frames used %u render pipelines (%ld of them in this run's prewarm lists, %ld lines marked ahead this run); by first-use frame %s; kept as F lines in pso_user.tsv",
         FFREC_FRAMES, n, listed, g_warm_mk, cv);
} }
static void ffrec_step(int st, const pso_key *k, NvShader *vs, NvShader *fs) {
    if (st == 2) { if (atomic_exchange(&g_ffrec_st, 0) == 2) ffrec_commit(); return; }
    pso_skey sk; pso_skey_from(k, vs, fs, g_pso_lmap != NULL, g_pso_lmap ? &g_pso_fz : NULL, &sk);
    ffrec_note(&sk, atomic_load_explicit(&g_cur_frame, memory_order_relaxed));
}
static void ffrec_frame(uint64_t f) {   // 呈现线程，每帧：到窗口末帧交给提交线程下一次取管线时写（写盘、MLOG 不在呈现线程）
    if (atomic_load_explicit(&g_ffrec_st, memory_order_relaxed) != 1 || f < FFREC_FRAMES) return;
    int one = 1; atomic_compare_exchange_strong(&g_ffrec_st, &one, 2);
}
// 清单排序：带标记的行（R / 网格行，任一条种子键在标记里）按原顺序排到最前，其余按原顺序跟在后面。→ 新顺序，*mk = 带标记的行数
static NSArray<WarmTask *> *warm_front_order(NSArray<WarmTask *> *tasks, NSSet<NSData *> *marks, long *mk) {
    *mk = 0; if (!marks.count) return tasks;
    NSMutableArray<WarmTask *> *a = [NSMutableArray arrayWithCapacity:tasks.count], *b = [NSMutableArray arrayWithCapacity:tasks.count];
    for (WarmTask *t in tasks) { int m = 0; if (t->kind == 1 || t->kind == 4) for (NSData *r in t->rs) if ([marks containsObject:r]) { m = 1; break; } [(m ? a : b) addObject:t]; }
    *mk = (long)a.count; if (!*mk) return tasks;
    [a addObjectsFromArray:b]; return a;
}
static NSArray<WarmTask *> *warm_front_apply(NSArray<WarmTask *> *tasks, NSSet<NSData *> *marks) {
    long mk = 0; NSArray<WarmTask *> *o = warm_front_order(tasks, marks, &mk); g_warm_mk = mk;
    if (marks.count) MLOG("pipeline prepare: %ld of %lu lines carry the first-frame mark (%lu F lines in the lists): they go first, and the first frame waits for those only",
                          mk, (unsigned long)tasks.count, (unsigned long)marks.count);
    return o;
}
// 分类累计（提交线程写；每 300 帧 fu_cls_report 在呈现那条线程上只读、不加锁，读到的可能差一两次）：[类 + 1]，下标 0 = 本局没有预热清单。全部首遇等待计次数与耗时，≥ 4 ms 的另计；
//   SetShaders 到首次绘制的间隔只在开了 DM_NVN_FU_SETAT 时有，记个数、最短和合计
static struct { uint64_t n, ns, n4, ns4, set_n; double set_ms, set_min; } g_fu_cls[4];
static void fu_cls_note(int cls, uint64_t ns, double set_ms) {
    typeof(g_fu_cls[0]) *c = &g_fu_cls[cls + 1]; c->n++; c->ns += ns; if (ns >= 4000000ull) { c->n4++; c->ns4 += ns; }
    if (set_ms >= 0) { if (!c->set_n || set_ms < c->set_min) c->set_min = set_ms; c->set_n++; c->set_ms += set_ms; }
}
static void fu_cls_report(uint64_t frame) {
    static uint64_t last; uint64_t all = 0; for (int i = 0; i < 4; i++) all += g_fu_cls[i].n; if (all == last) return; last = all;
    static const char *nm[4] = {"no list", "not listed", "listed, not reached yet", "listed, being built"}; char b[900]; int o = 0;
    for (int i = 1; i < 5 && o < (int)sizeof b - 200; i++) { int j = i & 3; const typeof(g_fu_cls[0]) *c = &g_fu_cls[j]; if (!c->n) continue;
        o += snprintf(b + o, sizeof b - o, "%s%s %llu (%.1f ms; >= 4 ms: %llu, %.1f ms", o ? "; " : "", nm[j], (unsigned long long)c->n, c->ns / 1e6, (unsigned long long)c->n4, c->ns4 / 1e6);
        if (c->set_n) o += snprintf(b + o, sizeof b - o, "; program set before the draw: %llu recorded, shortest %.0f ms, mean %.0f ms", (unsigned long long)c->set_n, c->set_min, c->set_ms / c->set_n);
        o += snprintf(b + o, sizeof b - o, ")"); }
    MLOG("first-use waits up to frame %llu by prewarm list: %s", (unsigned long long)frame, b);
}
static void warm_task_(WarmTask *t);
static _Atomic uint32_t g_mtk_warm_miss[4];   // nvn_geometry.inc mtk_warm
static uint64_t g_warm_mps;   // task / mesh pipelines the prewarm built (M lines)
static id mtk_warm(const pso_skey *sk, NSString *mkey, NSString *fkey, NSString *tkey, uint32_t pad, NSData **key);   // nvn_geometry.inc
static void mtk_warm_claim(NSData *key, id ps);
static void warm_task(WarmTask *t) { atomic_fetch_add(&g_warm_busy, 1); par_write_in_place = 1; warm_hold_begin(); warm_task_(t); warm_hold_end(); par_write_in_place = 0; atomic_fetch_sub(&g_warm_busy, 1); }   // the prewarm writes what it compiles into the archive (pso_archive.h)
// 逐键追踪：DM_PSO_TRACE=<键,键,…>（程序键前 16 位十六进制，逗号 / 空格分隔）时，预热里这些键的着色器行（S 行、C 行）各打一行结局：
//   建好 / 库里没有、跳过 / 载入失败（计算行再报管线建没建成）。不设不打。预热建成功本不打逐键日志、库里没有时只计数，
//   要核「点名的这几条在机上建出来了没有」只能看总数，分不到键（一次着色器修复的真机验证就卡在这里）
static int warm_traced(NSString *key) {
    static NSSet<NSString *> *keys; static dispatch_once_t once;
    dispatch_once(&once, ^{
        NSMutableSet<NSString *> *s = [NSMutableSet set]; const char *e = getenv("DM_PSO_TRACE");
        for (NSString *k in [@(e ? e : "") componentsSeparatedByCharactersInSet:[NSCharacterSet characterSetWithCharactersInString:@", \t"]])
            if (k.length >= 16) [s addObject:[k substringToIndex:16].lowercaseString];
        keys = s;
        if (s.count) MLOG("pipeline prewarm trace: %lu shader keys named in DM_PSO_TRACE, each one's prewarm outcome is logged", (unsigned long)s.count);
    });
    return keys.count && key.length >= 16 && [keys containsObject:[key substringToIndex:16].lowercaseString];
}
static const char *warm_trace_miss(int had) { return had ? "【红】 its library failed to load" : "not in the shader library: skipped"; }
static void warm_task_(WarmTask *t) {
    @autoreleasepool {
        if (t->kind == 0) {
            int tr = warm_traced(t->key), had = tr && shader_loadable(t->key);
            NvShader *sh = warm_shader(t->key, t->stage);
            if (tr) MLOG("pipeline prewarm trace: shader %s stage %d: %s", t->key.UTF8String, t->stage, sh ? "built" : warm_trace_miss(had));
            if (sh) { WarmItem *item = [WarmItem new]; item->kind = 0; item->key = t->key; item->shader = sh; warm_enqueue(item); g_warm_shaders++; }
            g_warm_done++; return;
        }
        // 出包预建（g_pb_only）不判这道线：建完即放、什么都不常驻，按「建了没认领」记数会把覆盖面砍掉（预编覆盖面不缩），还把没活着的条数写进地址额度（g_pb_unclaimed）
        if ((t->kind == 1 || t->kind == 2) && !g_pb_only && pb_warm_full((g_warm_rps + g_warm_cps) - (g_warm_claim_rps + g_warm_claim_cps))) { if (t->kind == 2 && warm_traced(t->key)) MLOG("pipeline prewarm trace: compute shader %s: not built, the prewarm pipeline budget is used up", t->key.UTF8String); { long sk_n = t->kind == 1 ? (long)t->rs.count : 1; g_warm_done += sk_n; atomic_fetch_add(&g_warm_budget_skip, sk_n); } return; }   // 管线额度：到预热线就停，剩下的首遇时建
        if (t->kind == 2) {
            int tr = warm_traced(t->key), had = tr && shader_loadable(t->key);
            NvShader *cs = warm_shader(t->key, 5); NSError *e = nil;
            if (tr && !cs) MLOG("pipeline prewarm trace: compute shader %s: %s", t->key.UTF8String, warm_trace_miss(had));
            if (cs && cs->tensor == 1) { if (tr) MLOG("pipeline prewarm trace: compute shader %s: built, a tensor-core program: no pipeline", t->key.UTF8String); g_warm_skip_fz++; g_warm_done++; return; }   // a tensor-core network program: never dispatched (nvn_tensor.inc), no pipeline
            int se_fc = FC_SE(t->fc);
            id<MTLFunction> fn = cs && se_fc ? se_warm(cs, se_fc) : cs ? cs->fn : nil;   // S2Arm #800: a C line's emulation bits (warm_parse): the variant a run before made, else made at its first use
            fn = fc_pm_fn(cs, fn, t->fc);
            if (cs && !fn) { if (tr) MLOG("pipeline prewarm trace: compute shader %s: built, its sampler-emulation variant is made at first use: no pipeline yet", t->key.UTF8String); g_warm_skip_fz++; g_warm_done++; return; }
            t_par_msl_note = !cs ? NULL : fc_note(cs, t->fc).UTF8String; t_par_msl_src = cs && !t->fc ? cs->mslsrc.fileSystemRepresentation : NULL;
            id ps = fn ? par_compute(fn, par_ckey(cs, t->fc), &e) : nil;
            t_par_msl_note = t_par_msl_src = NULL;
            if (cs && !ps) MLOG("【红】 background compute pipeline creation failed: %s", e.localizedDescription.UTF8String);
            if (tr && cs) MLOG("pipeline prewarm trace: compute shader %s: %s", t->key.UTF8String, ps ? "built, compute pipeline built" : "built, 【红】 compute pipeline creation failed (see above)");
            if (ps) { WarmItem *item = [WarmItem new]; item->kind = 2; item->fc = t->fc; item->key = t->key; item->shader = cs; item->object = ps; warm_enqueue(item); g_warm_cps++; }
            g_warm_done++; return;
        }
        if (t->kind == 4) {   // a task / mesh pipeline: built here and handed to the mesh draws' table (nvn_geometry.inc), so the scene's first mesh draw neither waits nor is skipped
            pso_skey sk; [t->rs[0] getBytes:&sk length:sizeof sk]; NSData *mk = nil;
            id ps = mtk_warm(&sk, t->vkey, t->fkey, t->tkey, t->pad, &mk);
            if (ps) { WarmItem *item = [WarmItem new]; item->kind = 4; item->object = ps; item->mkey = mk; warm_enqueue(item); g_warm_mps++; }
            g_warm_done++; return;
        }
        pso_skey sk; [t->rs[0] getBytes:&sk length:sizeof sk];
        NvShader *vs = warm_shader(t->vkey, sk.vs_stage), *fs = t->fkey.length ? warm_shader(t->fkey, sk.fs_stage) : nil;
        for (NSData *row in t->rs) {
            if (g_pb_only && atomic_load_explicit(&g_pc_stop, memory_order_relaxed)) return;
            if (row != t->rs[0]) warm_fu_yield();   // a pair can hold many rows: between two of them too, not only before the next pair (one first use waited 1.0 s beside 9 such builds)
            [row getBytes:&sk length:sizeof sk];
            if (!vs || (t->fkey.length && !fs) || !pso_pair_ok(vs, fs, 0)) { g_warm_done++; continue; }
            id<MTLFunction> fsfn = nil;
            if (sk.fz) {
                if (sk.fz_desc.kind == 1 && fs) { int fx[32]; for (int i = 0; i < 32; i++) fx[i] = sk.fz_desc.fx[i]; fsfn = bf_fn(fs, fx, sk.fz_desc.fbmask, sk.k.lmap); }
                if (!fsfn) { g_warm_skip_fz++; g_warm_done++; continue; }
            }
            pso_key k = sk.k; k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs; k.fsfn = (__bridge void *)fsfn; pso_key_norm(&k, vs, fs, sk.merged);   // seeds written before the normalisation, and keys from elsewhere, still hit
            if (FC_SE(k.fc) && !se_warm(fs, FC_SE(k.fc))) { g_warm_skip_fz++; g_warm_done++; continue; }   // S2Arm #800: a sampler-emulation pipeline (fc masked to this GPU's bits, warm_parse) whose variant this device has not made (yet): made at its first use
            // 整数颜色目标 / 双源混合要的输出类型变体（pso_fout_variant）本机还没有（包里没带 <键>_ft、兜底目录里也没有）：同上一行跳过，绘制首遇时按游戏的程序现出。
            //   原先照普通入口建，Metal 拒（「output of type float4 is not compatible with a MTLPixelFormatR32Uint color attachment」），诊断里 42 份报成预热失败的红行
            { uint32_t fneed = fs && !fsfn ? pso_fout_need(&k, fs, sk.merged) : 0;
              if (fneed && !fs_typed_fn(fs, fneed)) { g_warm_skip_fz++; g_warm_done++; continue; } }
            NSString *akey = par_rkey(&k, vs, fs, sk.merged, fsfn);
            MTLRenderPipelineDescriptor *wd = pso_desc(&k, vs, fs, fsfn, sk.merged);
            NSError *e = nil; id ps = par_render(wd, akey, &e);
            if (!ps && !vs->layer_out && [e.localizedDescription containsString:@"render_target_array_index"]) {   // a vertex shader that writes the layer (see pso_get_)
                vs->layer_out = 1; e = nil; ps = par_render(pso_desc(&k, vs, fs, fsfn, sk.merged), akey, &e); }
            g_warm_done++;
            if (!ps) { MLOG("【红】 background render pipeline creation failed: %s", e.localizedDescription.UTF8String); continue; }
            WarmItem *item = [WarmItem new]; item->kind = 1; item->vs_key = t->vkey; item->fs_key = t->fkey; item->vs = vs; item->fs = fs; item->fsfn = fsfn; item->pso = k; item->object = ps;
            warm_enqueue(item); g_warm_rps++;
            if (!sk.merged && !atomic_load(&g_warm_front)) hybrid_prefetch(&k, vs, fs);   // 首帧前不查（g_warm_front），放行后由 warm_task_prefetch 补   // 这对的随包拉取基础管线也先取好：不在清单里的新状态首遇时直接用拉取管线画（nvn_hybrid.inc）
        }
    }
}
// 首装放行后的先建基础（见 warm_prepare 转后台处、nvn_hybrid.inc hybrid_prebuild）：一条绘制行里每种状态的拉取基础管线，键规整同 warm_task_ 的绘制行。
//   合并遍、可读瓦片 / 采样模拟 / 输出类型变体不走混合管线（hybrid_prebuild 自己判），这里只按着色器能不能取到、配不配得上筛
static void warm_task_base_(WarmTask *t);
static void warm_task_base(WarmTask *t) { warm_hold_begin(); warm_task_base_(t); warm_hold_end(); }
static _Atomic uint64_t g_warm_base_par;   // 先建基础那一遍跳过的状态：归档里已有这条精确管线（收尾行报）
static _Atomic uint64_t g_warm_base_yn, g_warm_base_yns;   // 先建基础那一遍为首遇 / 前瞻让路：次数、合计时长（收尾行报）
#ifndef WARM_BASE_BUSY
#define WARM_BASE_BUSY() (atomic_load(&g_fu_waiting) || pso_pend_busy())   // 提交线程在等首遇管线，或前瞻 / 首遇踢的精确管线还在编（单测换成可控的）
#endif
// 先建基础那一遍取下一行之前：首遇 / 前瞻有活就等它们清空，不和它们抢编译服务（12-28 真机 out_1228132144：基础遍两路连着建几万条拉取基础，
//   第 2400–3300 帧编译服务卡住、4 条精确管线 5 秒还没编完，首遇等待 38.6 s）。已交给编译服务的那条照常编完，这里只管不取新的。会话结束回 1
static int warm_base_gate(void) {
    if (!WARM_BASE_BUSY()) return dm_gfx_session_stopping();
    uint64_t t0 = bp_now();
    while (WARM_BASE_BUSY() && !dm_gfx_session_stopping()) hl_usleep(2000);
    atomic_fetch_add(&g_warm_base_yn, 1); atomic_fetch_add(&g_warm_base_yns, bp_now() - t0);
    return dm_gfx_session_stopping();
}
#ifndef WARM_BASE_WANT
#define WARM_BASE_WANT(akey) (!par_has_key(akey))   // 这一条状态要不要先建拉取基础：归档里没有精确管线才建（单测换成查表的）
#endif
// 放行后要不要走「先建基础」那一遍（12-28 D-MRKW / 普查：原先只在真首装（首帧前真编 ≥ 32 条、不是之后的启动）才走，0.8.5 / 0.8.6 iOS 诊断里
//   有拉取基础没建好的 462 局中 435 局（94%）这一遍根本没跑——之后的启动、清单没有首帧标记、首帧标记全在归档里，首帧前真编都不到 32 条——
//   混合管线开着却没有基础可顶，首遇只能等精确管线现编）：混合管线开着就走。归档命中的状态不建（WARM_BASE_WANT），之后的启动不白编。
//   *roll：低余量时压住窗外两遍（不跑基础、精确遍也停）只在真首装（首帧前真编 ≥ 32 条、不是之后的启动，原口径）；别的启动低余量时基础遍让开、精确遍照旧
static void warm_bg_mode(int hybrid, long compiled_at, int late, int *base_first, int *roll) {
    *base_first = hybrid; *roll = hybrid && compiled_at >= 32 && late != WARM_WHY_LATER;
}
static void warm_task_base_(WarmTask *t) {
    @autoreleasepool {
        if (t->kind != 1) return;
        pso_skey sk; [t->rs[0] getBytes:&sk length:sizeof sk];
        NvShader *vs = warm_shader(t->vkey, sk.vs_stage), *fs = t->fkey.length ? warm_shader(t->fkey, sk.fs_stage) : nil;
        if (!vs || !fs || !pso_pair_ok(vs, fs, 0)) return;
        for (NSData *row in t->rs) {
            [row getBytes:&sk length:sizeof sk];
            if (sk.fz || sk.merged) continue;
            pso_key k = sk.k; k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs; k.fsfn = NULL; pso_key_norm(&k, vs, fs, sk.merged);
            if (!WARM_BASE_WANT(par_rkey(&k, vs, fs, 0, nil))) { atomic_fetch_add(&g_warm_base_par, 1); continue; }   // 归档里有精确的：下一遍从归档几毫秒取到，不建基础
            hybrid_prebuild(&k, vs, fs);
        }
    }
}
// 放行后补查首帧前跳过的随包拉取基础（g_warm_front）：同 warm_task_ 绘制行的键规整与筛选，只查、不建精确管线。查过的基底键 hybrid_prefetch 自己去重
static void warm_task_prefetch_(WarmTask *t);
static void warm_task_prefetch(WarmTask *t) { warm_hold_begin(); warm_task_prefetch_(t); warm_hold_end(); }
static void warm_task_prefetch_(WarmTask *t) {
    @autoreleasepool {
        if (t->kind != 1 || !hybrid_on()) return;
        pso_skey sk; [t->rs[0] getBytes:&sk length:sizeof sk];
        NvShader *vs = warm_shader(t->vkey, sk.vs_stage), *fs = t->fkey.length ? warm_shader(t->fkey, sk.fs_stage) : nil;
        if (!vs || !fs || !pso_pair_ok(vs, fs, 0)) return;
        for (NSData *row in t->rs) {
            [row getBytes:&sk length:sizeof sk];
            if (sk.fz || sk.merged) continue;
            pso_key k = sk.k; k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs; k.fsfn = NULL; pso_key_norm(&k, vs, fs, sk.merged);
            hybrid_prefetch(&k, vs, fs);
        }
    }
}
// D-92BW：放掉一个只被预热用过的着色器的库与函数（调用方持 g_hyd_mu）。游戏用过的（s_rec）、不是预热亲手建的、库不来自库容器的（兜底目录现编：补回要整份重编）不放。
//   不放的成员：可读瓦片版（bf_lib 与它的函数）—— 它的函数指针是管线缓存键的一部分（pso_key.fsfn），缓存不拉住函数，放掉后同一地址可能被别的新对象占去、撞出错的管线；
//   归约 / 顶点补齐变体（se_main / vp_main）—— 本机现编在堆上、不占库切片，且有后台在编的状态机。返回 1 = 放了
static int sh_release(NvShader *o) {
    // 有预热任务正拿着它拼描述 / 建管线（holds，同在 g_hyd_mu 下加减）就不放：原先放库不知道有人在用，补查工人刚确认拉取入口在、这边就清成 nil，
    //   拿 nil 建管线中止「vertexFunction must not be nil」（12-12 手机出包首开局，010013C00E930000）。放过的骨架照旧在 warm_shader 里补回
    if (o->holds > 0 || o->s_rec || o->skel || !o->warm_lib || !o->pkg_lib || !o->fn) return 0;
    o->fn = o->fn_u = o->tf_fn = o->geo_fn = nil; o->plib = nil; o->at_lib = nil; o->se_lib = nil;
    hl_unfair_lock(&g_atfn_lock); o->at_fns = nil; os_unfair_lock_unlock(&g_atfn_lock);
    hl_unfair_lock(&g_vin_lock); if (o->vfn_state == 1) { o->vfn = nil; o->vfn_state = 0; } os_unfair_lock_unlock(&g_vin_lock);
    hl_unfair_lock(&g_pull_lock); if (o->pfn_state == 1) { o->pfn = nil; o->pull_lib = nil; o->pfn_state = 0; } os_unfair_lock_unlock(&g_pull_lock);
    hl_mutex_lock(&g_fnt_mu);   // 「试过」的记号与失败（NSNull）留着，只放函数
    if (o->fn_t) { NSMutableDictionary *keep = [NSMutableDictionary dictionary]; [o->fn_t enumerateKeysAndObjectsUsingBlock:^(NSNumber *k, id v, BOOL *stop) { (void)stop; if (v == NSNull.null) keep[k] = v; }]; o->fn_t = keep.count ? keep : nil; }
    o->ft_lib = nil; o->ft_tried = 0;
    pthread_mutex_unlock(&g_fnt_mu);
    o->skel = 1;
    return 1;
}
// 预热后放库默认只在 iOS 做（D-92BW 是 iPad 宿主低区耗尽闪退的修法）。Mac 不放：库段是文件映射，内存吃紧时系统可直接丢掉、不进压缩；放掉后游戏首次用到
//   要在提交线程上 shader_build 补回，补回里 newFunctionWithName:constantValues: 是同步特化编译（11-25 一款动作冒险游戏：缓存热时预热 28 s 就做完、
//   2 万多个着色器放掉，进游戏补回 925 次共 8.8 s，入水那一帧补回 75 次 945 ms；不放时程序足迹只差约 0.1–0.2 GB）。DM_NVN_SH_RELEASE=1 / 0 强制放 / 不放
static int g_sh_rel = -1;   // 单测置回 -1 重读
static int sh_release_on(void) {
    if (g_sh_rel < 0) { const char *e = getenv("DM_NVN_SH_RELEASE"); g_sh_rel = e && *e ? atoi(e) > 0 : TARGET_OS_IPHONE; }
    return g_sh_rel;
}
static void sh_release_unused(void) {
    if (!sh_release_on()) { MLOG("shader libraries after the prewarm: kept (released only on iOS by default; DM_NVN_SH_RELEASE=1 releases them here too)"); return; }
    hl_unfair_lock(&g_shader_lock); NSArray<NvShader *> *all = g_shcache.allValues; os_unfair_lock_unlock(&g_shader_lock);
    uint64_t live0 = atomic_load(&g_lp_hi_live), n = 0;
    @autoreleasepool {
        for (NvShader *o in all) { hl_mutex_lock(&g_hyd_mu); n += sh_release(o); pthread_mutex_unlock(&g_hyd_mu); }
    }
    hl_unfair_lock(&g_ulock); [g_ulibs removeAllObjects]; os_unfair_lock_unlock(&g_ulock);   // 批库字典不再拉住它们：还活着的着色器的函数照旧可用，放掉的批随之释放
    atomic_fetch_add(&g_rel_n, n);
    MLOG("shader libraries after the prewarm: %llu of %lu loaded shaders only the prewarm used released (their pipelines stay; a first use reloads), library segments in the host high range %.1f MB live before",
         (unsigned long long)n, (unsigned long)all.count, live0 / 1048576.0);
    // 映射在 dispatch_data 的析构里放（库容器的 IO 队列上，异步）：稍后再记一次在用量，判据「改前改后」取这一行
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 2 * NSEC_PER_SEC), dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        MLOG("shader libraries after the prewarm: library segments in the host high range %.1f MB live (was %.1f MB before the release)", atomic_load(&g_lp_hi_live) / 1048576.0, live0 / 1048576.0); });
}
static void bf_start(void);   // 本机补随包计算管线（见 nvn_pso_prebuild 之后）
static void warm_finish(void) {
    shader_load_stats();
    sh_release_unused();
    if (g_warm_mps) MLOG("pipeline prewarm: %llu task / mesh pipelines built (M lines); left to their first draw: shaders not loadable %u, padded variant not made yet %u, sampler-emulation variant %u, no fragment function %u", (unsigned long long)g_warm_mps, g_mtk_warm_miss[0], g_mtk_warm_miss[1], g_mtk_warm_miss[2], g_mtk_warm_miss[3]);
    if (atomic_load(&g_hy_q_n)) MLOG("pipeline prewarm: package pulling base lookups split: %llu lookups, opening (unpack + temp file + open) %.1f ms wall / %.1f ms CPU, getting the pipeline %.1f ms wall / %.1f ms CPU; true compiles in flight when a lookup started: mean %.1f, max %llu",
                                      (unsigned long long)atomic_load(&g_hy_q_n), atomic_load(&g_hy_q_open_ns) / 1e6, atomic_load(&g_hy_q_open_cpu) / 1e6, atomic_load(&g_hy_q_get_ns) / 1e6, atomic_load(&g_hy_q_get_cpu) / 1e6,
                                      (double)atomic_load(&g_hy_q_infl_sum) / (double)atomic_load(&g_hy_q_n), (unsigned long long)atomic_load(&g_hy_q_infl_max));
    if (atomic_load(&g_hy_pre_n)) MLOG("pipeline prewarm: package pulling bases looked up for %llu shader pairs, %llu found (%.1f ms in all, on the prewarm workers)",
                                       (unsigned long long)atomic_load(&g_hy_pre_n), (unsigned long long)atomic_load(&g_hy_pre_hit), atomic_load(&g_hy_pre_ns) / 1e6);
    MLOG("pipeline prewarm done: shaders %llu / render pipelines %llu (specialized fragment skipped %llu) / compute pipelines %llu, background time %.1f ms; shader keys not in the shader map (another game version) %llu; not in the library yet (compiled at their first use) %llu",
         (unsigned long long)g_warm_shaders, (unsigned long long)g_warm_rps, (unsigned long long)g_warm_skip_fz, (unsigned long long)g_warm_cps, (bp_now() - g_warm_t0) / 1e6, (unsigned long long)g_warm_skip_stale, (unsigned long long)atomic_load(&g_cold_skips));
    if (g_warm_rf_cand) { uint64_t rf[DM_RF_STATS]; dm_shader_refresh_stats(rf);   // D-NJC8：与「别的游戏版本」分开数（原先都算进那一项）
        // 做不了按原因分开（#2158 B：原先一律写「no guest input」，真机那 1 支其实有补料、是只写层的几何着色器被认错）
        MLOG("pipeline prewarm: %llu shader keys this device translated with an older translator (S2Arm updated since): retranslated here, source unchanged %llu (their compiled libraries and archived pipelines still hit), changed %llu (compiled in the background), not retranslated %llu (compiled at their first use: no guest input %llu, guest input unusable %llu, translation failed %llu, stage unknown or no translator %llu)",
             (unsigned long long)g_warm_rf_cand, (unsigned long long)rf[0], (unsigned long long)rf[1], (unsigned long long)(rf[2] + rf[3] + rf[4] + rf[5]),
             (unsigned long long)rf[2], (unsigned long long)rf[3], (unsigned long long)rf[4], (unsigned long long)rf[5]); }
    if (g_par_on) MLOG("pipeline archive after the prewarm: %llu builds from the archive, %llu compiled (written beside it, in the background), %llu stale files dropped",
                       (unsigned long long)g_par_hits, (unsigned long long)g_par_misses, (unsigned long long)g_par_stale);
    atomic_store(&g_warm_running, 0); atomic_store(&g_wp_phase, WARM_DONE);   // the host's progress (nvn_warm.h)
    warm_urgent_end();
    if (atomic_load(&g_fu_yield_n)) MLOG("pipeline prewarm: workers held back %llu times while the submit thread waited for a first-use pipeline, %.1f ms in all", (unsigned long long)atomic_load(&g_fu_yield_n), atomic_load(&g_fu_yield_ns) / 1e6);
#if TARGET_OS_OSX
    MLOG("specialized functions: %llu from the archive, %llu specialized here (%.1f ms in all); libraries compiled from source: %llu loaded from the archive folder, %llu kept there", (unsigned long long)atomic_load(&g_parf_hit),
         (unsigned long long)atomic_load(&g_parf_made), atomic_load(&g_parf_made_ns) / 1e6, (unsigned long long)atomic_load(&g_parl_hit), (unsigned long long)atomic_load(&g_parl_made));
#endif
    if (atomic_load(&g_wu_bumped)) MLOG("pipeline prewarm: %llu lines moved to the front when the game registered their programs, %llu of them built from the front", (unsigned long long)atomic_load(&g_wu_bumped), (unsigned long long)atomic_load(&g_wu_taken));
    warm_tick_full(atomic_load(&g_wp_total));   // the whole list is built (the front end's "fully prewarmed" mark)
    par_flush_bg();
    bf_start();   // 本机补随包计算管线（随包没有本机系统大版本那一份时）
}
// Wait for the background warm-up to finish (at most timeout_ms): returns how many milliseconds were actually waited, 0 if it is not running. On first install the system shader cache is fully cold; if warm-up is slower than the player entering a run,
// pipelines not yet warmed are compiled on the spot on the submit thread = in-run stutter; the loading screen on entering a run blocks the player anyway, so let it load a little longer (called where hle_nvn.c presents).
int mtl_warm_wait(int timeout_ms) {
    if (!atomic_load(&g_warm_running)) return 0;
    uint64_t t0 = bp_now();
    DM_BLOCK_BEGIN(); while (atomic_load(&g_warm_running) && (bp_now() - t0) / 1000000ull < (uint64_t)timeout_ms) hl_usleep(2000); DM_BLOCK_END();
    return (int)((bp_now() - t0) / 1000000ull) + 1;
}
// ---- The prepare step: the prewarm before the game's first frame (after the upstream reference implementation's warm_prepare, MIT) ----
// With DM_PSO_PREPARE=1 (no longer the iOS default, see prepare_on) the first submission waits until every line of the prewarm lists (the package's pso_manifest.tsv, then this device's pso_user.tsv) is built:
// the shaders loaded and the pipelines made, on as many workers as the device has cores, at user-initiated QoS, since the game draws nothing meanwhile. One serial background worker
// used to run them while the game played: a fresh install's first run met them first on the submit thread (mhrise 10-26: 111 pipelines without a linked stand-in, built there).
// Each start runs it (a stamp would skip it exactly when the system dropped the Metal cache); past 0.5 s with 0.3 s or more still to go the front end may show progress
// (front_progress, a weak hook). without DM_PSO_PREPARE=1 the prewarm runs in the background (warm_start, the default everywhere since 11-02); DM_PSO_PREPARE_THREADS=<n> sets the workers
// The loading page (S2Arm 10-30, device / native line: the page, its estimate, its guards and the start flow are the front end's): s2a_front_warm_tick(done, total) once when the
//   prepare step starts (0, total), every 50 ms while it waits, and once when the whole list is built (total, total: the front end marks this package as fully prewarmed, so that
//   call is always made, from warm_finish too when the rest finished in the background). It returns 1 = enter the game now (the rest goes on in the background, as late below),
//   0 = keep waiting. The weak definition here returns -1: no front end linked (the Mac, tests), and this file's own guards apply (DM_PSO_PREPARE_STALL_MS / _MAX_MS)
int s2a_front_warm_tick(long done, long total);
__attribute__((weak)) int s2a_front_warm_tick(long done, long total) { (void)done; (void)total; return -1; }
// The prepare step stopped waiting on its own (the cap, or every line taken: see warm_prepare), not because the front end said so: the front end closes its page then (11-06: the page
//   used to close only on its own guards, so a release here left it on "optimizing" until those fired). Weak no-op without a front end
void s2a_front_warm_released(void);
__attribute__((weak)) void s2a_front_warm_released(void) {}
// How many pipelines this prepare step has really compiled so far (not taken from the package's or the device's archive; every one when the archive is off: g_par_compiled),
//   sent before each tick: the front end estimates the time left from the rate of real compiles only (11-27: a cold start's first 8000 lines were archive hits at thousands a
//   second, the page said "about 11 s" and the 39,000 real compiles behind them took minutes). Weak no-op without a front end
void s2a_front_warm_compiled(long n);
__attribute__((weak)) void s2a_front_warm_compiled(long n) { (void)n; }
static _Atomic int g_wp_full_sent;   // the (total, total) tick went out
static void warm_tick_full(long total) { if (!atomic_exchange(&g_wp_full_sent, 1)) (void)s2a_front_warm_tick(total, total); }
// 11-02 (Monster Hunter Rise on an iPhone 17 Pro, a cold start): the first frame waited 64 s for 12,741 of 17,630 lines on every core and the phone was in the serious thermal state
//   from then on (60 fps fell back to 30, the CPU ran at 1.36 GHz). The first frames need only the few pipelines they draw with, and those compile at their first use (pso_pend, at
//   user-initiated QoS, ahead of the prewarm). So no platform waits by default any more: the prewarm runs in the background (warm_bg) and the game starts at once. DM_PSO_PREPARE=1 waits
// 开局准备（首帧前阻塞预热）缺省开、DM_PSO_PREPARE=0 关。来历：10-30 维护者 批加载页等整张清单；11-02 cd3dfd8a1 改成各平台缺省不等、全在后台 2 路 utility
//   （怪猎首帧等整段预热 64 s，6 核 user-initiated 起局即严重发热、60 帧掉 30）。11-05 改回有上限：斯普拉遁3（c1104_r2）进局后第 54 / 232 帧单条首用等待 26.5 / 36.7 s，
//   31 条等的管线 31 条都在清单里，只是后台还没排到。判据（维护者 10-29）：首装一次性 loading ≤ 15 s、之后不卡 → 首帧前满核编清单最前面（首遇先后）的，
//   15 s（DM_PSO_PREPARE_MAX_MS）到点必放行、前端也不能延长，剩下的交给后台 DM_PSO_BG_THREADS 路 utility（同 11-02 的后台）
//   11-22 #502：有加载页前端时不再到点放行（玩家选择等、编译还在往前走，到点硬进 = 替玩家做决定、半编进局首遇卡顿）；只在玩家点「先开始玩」或前端判无进展时放行。上限只管没有前端的宿主（Mac、单测）
// 先建基础那一遍（warm_prepare 的 base_first）领到清单第 j 行：图形行只建拉取基础管线，精确的留给下一遍；计算 / 网格行没有基础可建，当场按清单顺序编精确的
//   （先前整遍跳过它们，押到几万条图形行的基础都建完之后，首装局内网格 / 计算一条都轮不到；标成已领，下一遍不重编）。着色器库行（只装载库）照旧押后
#ifndef WARM_BASE_EXACT
#define WARM_BASE_EXACT warm_task     // 单测换成计数的
#define WARM_BASE_R warm_task_base
#endif
static void warm_task_base(WarmTask *t);
static _Atomic long g_warm_bg_after_cap;   // 到点放行后由后台 utility 工人编的行数（单测 t_nvn_warm_cap 看）
static int warm_claim_row(long i) {   // 1 = 这一行由我领走（没有标记数组或超出时也算领到，同 warm_pick）
    hl_unfair_lock(&g_wu_lock); _Atomic(uint8_t) *c = g_wu_claim; long cn = g_wu_n; os_unfair_lock_unlock(&g_wu_lock);
    return !c || i >= cn || !atomic_exchange(&c[i], 1);
}
static void warm_base_step(NSArray<WarmTask *> *tasks, long j) {
    WarmTask *t = tasks[(NSUInteger)j];
    if (t->kind == 2 || t->kind == 4) { if (warm_claim_row(j)) { atomic_fetch_add(&g_warm_bg_after_cap, 1); WARM_BASE_EXACT(t); } }
    else WARM_BASE_R(t);
}
static int prepare_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DM_PSO_PREPARE"); v = !(e && !strcmp(e, "0")); }
    return v;
}
static int prepare_workers(void) {
    const char *e = getenv("DM_PSO_PREPARE_THREADS"); int n = e ? atoi(e) : 0;
    if (n <= 0) { size_t sz = sizeof n; if (sysctlbyname("hw.activecpu", &n, &sz, NULL, 0) || n < 2) n = 2; }
    return n;
}
// The first submission waits for the start of the list only (11-27 维护者: wait for the opening stretch, build the rest in the background, draw what is not built yet with the base
//   version; a cold start's 90,000-line cloud seed used to hold the first frame 12–13 minutes): the list is in first-use order, so what is built by the cut is what the opening uses.
//   It hands back to the host, the rest going on in the background, when the player taps "play now" (s2a_warm_play_now), when no line has finished for DM_PSO_PREPARE_STALL_MS
//   (default 20000), or at the cut: with a front end its own (a later start at once, a first one after S2A_LOAD_FIRST_S, runtime/src/loadprog.c), without one DM_PSO_PREPARE_MAX_MS
//   (default 12000, the same cut; 0 = none). Both are set from device measurements of whole lists (Monster Hunter Rise 10-26: 17625 seed lines, 77 s in all).
//   Returns 1 when everything was built before it returned, 0 when the rest goes on in the background (warm_finish runs when they end)
static int prepare_max_ms(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_PSO_PREPARE_MAX_MS"); v = e ? atoi(e) : 12000; } return v; }   // 11-27：12 s，同加载页首装截断 S2A_LOAD_FIRST_S（只等开局那一段，其余转后台）；原 30 s（11-06）
static int prepare_stall_ms(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_PSO_PREPARE_STALL_MS"); v = e ? atoi(e) : 20000; } return v; }
// The progress the host reads (nvn_warm.h): phase / why / total are written by the prewarm, done is g_warm_done, the rate comes from a small ring sampled by whoever reads (under g_wp_mu)
static pthread_mutex_t g_wp_mu = PTHREAD_MUTEX_INITIALIZER; static warm_ring g_wp_ring;
static double wp_sample(uint64_t now, long done) { hl_mutex_lock(&g_wp_mu); warm_ring_add(&g_wp_ring, now, done); double r = warm_ring_rate(&g_wp_ring, now, done, WARM_RATE_WIN_NS); pthread_mutex_unlock(&g_wp_mu); return r; }
__attribute__((visibility("default"))) int s2a_warm_progress(s2a_warm_state *o) {
    if (!o) return 0;
    uint64_t now = bp_now(), t0 = atomic_load(&g_wp_t0); long done = atomic_load(&g_warm_done);
    *o = (s2a_warm_state){atomic_load(&g_wp_phase), atomic_load(&g_wp_why), atomic_load(&g_wp_total), done, 0, t0 ? (now - t0) / 1e9 : 0};
    if (o->phase == WARM_FRONT || o->phase == WARM_BG) o->rate = wp_sample(now, done);
    o->pending_first = atomic_load_explicit(&g_first_pend, memory_order_relaxed);
    return 1;
}
__attribute__((visibility("default"))) void s2a_warm_play_now(void) { atomic_store(&g_wp_play, 1); }
#ifndef WARM_PREPARE_TASK
#define WARM_PREPARE_TASK warm_task   // the prepare workers' per-line call (t_nvn_warmtick.m swaps in one that holds the last line to test the tail release)
#endif
// 后台预热工人的 QoS（游戏在玩、后台编剩余管线：首帧到上限转后台那段 + 配置全后台那支）。default，不用 utility：
//   11-06 卡顿线 iPhone 旷野之息冷装同包三臂（b1fd0aa24）：2 路 utility 编完 4819 条 179.7 s、头 2 分钟 3 路 utility 4512 条 159.4 s、
//   2 路 default 5143 条 45.6 s（系统缓存命中三臂相近 1721 / 1635 / 1589）——utility 被排到能效核是慢的主因，加线程几乎不帮；
//   同停菜单同时长（约 554 s）的整局整机 3 路 utility 2.35 W / 2 路 default 2.37 W，能耗差 1% 内。首遇现建（user-initiated）仍排在它前面
#define WARM_BG_QOS QOS_CLASS_DEFAULT
#ifndef WARM_HOLD_US
#define WARM_HOLD_US 500000   // 窗外低余量时等多久再看
#endif
// 窗外的后台活：余量 < WARM_ROLL_MIN 时不跑（每领一行看一次，余量回来再接着），急件照编
static int warm_roll_low(void) {
    uint64_t av = 0; int has = mem_avail(&av), low = !warm_roll_ok(has, av);
    if (low) { static _Atomic int said; if (!atomic_exchange(&said, 1)) MLOG("pipeline prewarm: outside the window held back, memory headroom %llu MB under %llu MB", (unsigned long long)(av >> 20), (unsigned long long)(WARM_ROLL_MIN >> 20)); }
    return low;
}
#ifndef WARM_BG_TASK
#define WARM_BG_TASK warm_task   // 单测换成记顺序的
#endif
#ifndef WARM_PRE_R   // 与 WARM_BG_TASK 各自独立：单测只换其一时另一个照样有缺省（原先嵌在 WARM_BG_TASK 里，换了 BG_TASK 的单测编不过）
#define WARM_PRE_R warm_task_prefetch   // 放行后补查拉取基础（单测可换）
#endif
// 放行之后的后台工人：窗口（真首装）→ 窗外先建基础 → 按序精确。急件始终在最前
typedef struct { NSArray<WarmTask *> *__unsafe_unretained tasks; long n, pw; _Atomic long next, bnext, wnext, pnext; long *worder, wm; int base_first, roll; _Atomic int left, bown; uint64_t t0; } warm_bg;   // roll：精确遍也受低余量压（真首装）
static int warm_bg_urgent(warm_bg *b) { long u = warm_pick_urgent(); if (u < 0) return 0; atomic_fetch_add(&g_warm_bg_after_cap, 1); WARM_BG_TASK(b->tasks[(NSUInteger)u]); return 1; }
static void warm_bg_worker(warm_bg *b) {
    PAR_WHO_SCOPE(PAR_WHO_PRE);   // 慢编译行「替谁编的」（pso_archive.h）：各遍开头改，派发线程还回去时清零
    for (;;) { warm_yield(); if (dm_gfx_session_stopping()) break;   // 先补首帧前跳过的拉取基础查询（g_warm_front）：它们盖住清单外的新状态，比窗外的精确管线先要
        if (warm_bg_urgent(b)) continue;
        long q = atomic_fetch_add(&b->pnext, 1); if (q >= b->pw) break; WARM_PRE_R(b->tasks[(NSUInteger)q]); }
    if (b->base_first) { par_who_set(PAR_WHO_EXACT);
        for (;;) { warm_yield(); if (dm_gfx_session_stopping()) break;
            if (warm_bg_urgent(b)) continue;
            long q = atomic_fetch_add(&b->wnext, 1); if (q >= b->wm) break;
            long i = b->worder[q]; if (warm_claim_row(i)) { atomic_fetch_add(&g_warm_bg_after_cap, 1); WARM_BG_TASK(b->tasks[(NSUInteger)i]); } }
        // 基础遍只一路（b->bown 先到的工人领）、utility 优先级（编译服务也按它排在首遇现建之后）；别的工人直接去精确遍
        int own = 0;
        if (atomic_compare_exchange_strong(&b->bown, &own, 1)) {
            pthread_set_qos_class_self_np(QOS_CLASS_UTILITY, 0); par_who_set(PAR_WHO_BASE);
            for (;;) { warm_yield(); if (warm_base_gate()) break;
                if (warm_bg_urgent(b)) continue;
                if (warm_roll_low()) { if (!b->roll) break; hl_usleep(WARM_HOLD_US); continue; }   // 不是真首装：余量低就不再建基础，精确遍照旧（基础遍加开之前它们不受余量压）
                long j = atomic_fetch_add(&b->bnext, 1); if (j >= b->n) break; warm_base_step(b->tasks, j); }
            pthread_set_qos_class_self_np(WARM_BG_QOS, 0);
        }
    }
    par_who_set(PAR_WHO_EXACT);
    for (;;) { if (dm_gfx_session_stopping()) break;
        if (b->roll && warm_roll_low()) { if (!warm_bg_urgent(b)) hl_usleep(WARM_HOLD_US); continue; }
        long i = warm_pick(&b->next, b->n); if (i < 0) break; atomic_fetch_add(&g_warm_bg_after_cap, 1); WARM_BG_TASK(b->tasks[(NSUInteger)i]); }
    if (atomic_fetch_sub(&b->left, 1) == 1) MLOG("pipeline prewarm: background workers done in %.1f s (window %ld lines); pulling bases %llu from the package, %llu built (%.1f ms building), %llu failed, %llu skipped (the archive had the exact pipeline), held back %llu times for first uses / the lookahead (%.1f ms)%s", (bp_now() - b->t0) / 1e9, b->wm,
        (unsigned long long)atomic_load(&g_hy_pb_pkg), (unsigned long long)atomic_load(&g_hy_pb_built), atomic_load(&g_hy_pb_ns) / 1e6, (unsigned long long)atomic_load(&g_hy_pb_fail), (unsigned long long)atomic_load(&g_warm_base_par), (unsigned long long)atomic_load(&g_warm_base_yn), atomic_load(&g_warm_base_yns) / 1e6, b->base_first ? "" : "; no base pass (hybrid pipelines off)");
}
static int warm_prepare(NSArray<WarmTask *> *tasks, long lines) {
    int workers = prepare_workers(); long n = (long)tasks.count;
#if TARGET_OS_OSX
    if (g_pc_sweep >= 0 && g_pc_sweep < n) n = g_pc_sweep;
#endif
    uint64_t t0 = bp_now(), lim = (uint64_t)prepare_max_ms() * 1000000ull, stall = (uint64_t)prepare_stall_ms() * 1000000ull;
    atomic_store(&g_wp_total, lines); atomic_store(&g_wp_phase, WARM_FRONT); atomic_store(&g_warm_front, 1);
    __block _Atomic long next = 0; __block _Atomic int stop = 0;   // stop：到点放行后满核的准备工人不再领新行（剩下的交后台低优先，见下）
    dispatch_group_t g = dispatch_group_create();
    for (int w = 0; w < workers; w++) dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ PAR_WHO_SCOPE(PAR_WHO_PREP);
        for (;;) { if (atomic_load(&stop)) break; long i = warm_pick(&next, n); if (i < 0 || dm_gfx_session_stopping()) break; WARM_PREPARE_TASK(tasks[(NSUInteger)i]); }
    });
    int shown = 0, late = 0; long seen = -1; uint64_t moved = t0;
    uint64_t compiled0 = atomic_load(&g_par_compiled);   // real compiles from here on (s2a_front_warm_compiled)
    int f0 = s2a_front_warm_tick(0, lines), front = f0 >= 0;   // a front end decides when to stop waiting (it was told the total); else this file's guards
    // 11-27 之后的启动（前端：本包已完整预热过）开等这一拍就放行：首帧前不等，整张清单转后台（加载页 GO_LATER，runtime/src/loadprog.c）。不先等 50 ms 那一拍
    if (f0 == 1) late = WARM_WHY_LATER;
    // 12-12（010015100B514000 真机：云端种子 43 行开局用、清单 2 万行，没有 F 行时首帧按清单顺序取到 12 秒上限才放行）：清单一条首帧标记都没有，首帧前预取哪几行都是瞎猜，
    //   等多久都不能让开局要的那几条更早到——不等，整张清单从头转后台（游戏真用到时首遇照常现取 / 现编，基础版本顶上）。首局记下 F 行后下一局只等标记行（MARK）。
    //   标记机制关着（DM_PSO_MARK_FRAMES=0）与「等全部」（没有前端、上限 0：出包收集 nvn_pso_harvest）照旧等
    if (!late && g_warm_mk == 0 && warm_marks_on() && (front || lim)) late = WARM_WHY_NOMARK;
    while (!late && hl_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, 50 * (int64_t)NSEC_PER_MSEC))) {
        uint64_t now = bp_now(), el = now - t0; long done = g_warm_done; double rest = done ? (double)el * (double)(lines - done) / (double)done : 1e18;
        if (done != seen) { seen = done; moved = now; }
        wp_sample(now, done);   // the rate window keeps moving while nobody reads
        int why; long compiled = (long)(atomic_load(&g_par_compiled) - compiled0);
        if (front) s2a_front_warm_compiled(compiled);
        if (front) { int ft = s2a_front_warm_tick(done, lines); why = atomic_load(&g_wp_play) ? WARM_WHY_PLAYER : ft == 1 ? WARM_WHY_FRONT : WARM_WHY_NONE; }   // 每拍都先报给前端（它的进度 / 截断靠这一拍）   // the front end owns the page, its estimate and its guards
        else why = warm_hold_why(el, now - moved, atomic_load(&g_wp_play), lim, stall);
        if (!why && !front && lim && el >= lim) why = WARM_WHY_LIMIT;   // 上限只管没有前端的宿主；有加载页时由前端按首装截断 S2A_LOAD_FIRST_S 放行（同 12 s）
        // 11-06（异度3 测试设备1 再启动局：归档 2048 / 2048 全命中，首帧仍等满 15 s，12523 行剩 26 行）：清单每一行都已有工人领走、只剩在编的几条时不再挡首帧——
        //   再等也不会让任何一条更早开编；游戏真用到其中一条时，首遇路径按同键等那一条在编的（不重编），用不到的不该拖住进局。在编的照常在满核工人上编完
        if (!why && atomic_load(&next) >= n) why = WARM_WHY_TAIL;
        if (!why && g_warm_mk > 0 && atomic_load(&next) >= g_warm_mk) why = WARM_WHY_MARK;   // 首帧标记：上一局首帧用到的行都领走了（在编的同 TAIL），其余转后台
        if (why) { late = why; break; }
        if (!shown && el >= 500000000ull && rest >= 3e8) { shown = 1;   // the estimate from real compiles only (archive hits run at thousands a second: lines / s would say seconds, s2a_front_warm_compiled)
            if (compiled >= 32) MLOG("pipeline prepare: %ld of %ld lines done after %.1f s, %ld really compiled (estimate %.1f s more at that compile rate)", done, lines, el / 1e9, compiled, (double)el * (double)(lines - done) / (double)compiled / 1e9);
            else MLOG("pipeline prepare: %ld of %ld lines done after %.1f s, %ld really compiled (no estimate until real compiles run)", done, lines, el / 1e9, compiled); }
    }
    warm_bg *bgctx = NULL;
    if (late) {
        atomic_store(&stop, 1); atomic_store(&g_warm_front, 0);   // 满核的准备工人做完手上这行就退；剩下的从同一位置交给后台 DM_PSO_BG_THREADS 路 WARM_BG_QOS（11-02 怪猎发热：别让满核 user-initiated 一直编下去）
        { const char *e = getenv("DM_PSO_BG_THREADS"); int bw = e && atoi(e) > 0 ? atoi(e) : 2; workers = bw;
          // 真首装（放行时还在真现编、混合管线开着，不是之后的启动）：截断之后的窗口里先编精确的（nvn_warm.h warm_win_order：头几条网格、图形 / 计算、其余网格），
          //   一窗编完再走「先建基础」（11-27 维护者：「没编好的先用基础版本顶上」，窗外剩下的每一对先建拉取基础管线，计算 / 网格行当场编精确的）、再按顺序编精确的；
          //   窗外这两遍低余量不跑（warm_roll_low）。急件（游戏刚登记的程序）始终在最前。之后的启动不走这里：精确管线从本机归档几千行一秒地取
          long compiled_at = (long)(atomic_load(&g_par_compiled) - compiled0);
          int base_first, roll; warm_bg_mode(hybrid_on(), compiled_at, late, &base_first, &roll);
          long w0 = atomic_load(&next), wend = w0 + WARM_WIN_ROWS < n ? w0 + WARM_WIN_ROWS : n; long *worder = NULL, wm = 0;
          if (base_first) {
              uint8_t *kinds = malloc((size_t)n ? (size_t)n : 1); worder = malloc(sizeof *worder * WARM_WIN_ROWS);
              if (kinds && worder) { for (long i = 0; i < n; i++) kinds[i] = (uint8_t)tasks[(NSUInteger)i]->kind; wm = warm_win_order(kinds, n, w0, worder); }
              free(kinds);
              MLOG("pipeline prewarm: %ld really compiled before the first frame: the background builds the exact pipelines of the %ld lines after the cut first (%ld meshes ahead), then the pulling bases of the rest, then their exact pipelines",
                   compiled_at, wm, (long)WARM_WIN_MESH);
          }
          bgctx = calloc(1, sizeof *bgctx); if (!bgctx) abort();
          warm_bg *b = bgctx; CFRetain((__bridge CFTypeRef)tasks); b->tasks = tasks;   // 工人在本函数返回后还在跑：收尾（下面 notify）放
          b->n = n; b->pw = w0 < n ? w0 : n; atomic_store(&b->pnext, 0);   // w0 可以 > n：领空的工人 fetch_add 后才判 ≥ n，6 工人时 next 推到 n+5（12-10 真机补查越界崩溃）
          atomic_store(&b->next, w0); atomic_store(&b->bnext, wend); b->worder = worder; b->wm = wm; b->base_first = base_first; b->roll = roll; atomic_store(&b->left, bw); b->t0 = bp_now();
          for (int w = 0; w < bw; w++) dispatch_group_async(g, dispatch_get_global_queue(WARM_BG_QOS, 0), ^{ warm_bg_worker(b); }); }
        atomic_store(&g_wp_why, late); atomic_store(&g_wp_phase, WARM_BG);
        MLOG("pipeline prepare: the first frame waited %.0f ms (%s); %ld of %ld lines done, the rest goes on in the background on %d workers", (bp_now() - t0) / 1e6,
             late == WARM_WHY_PLAYER ? "the player chose to play now" : late == WARM_WHY_FRONT ? "the load page let go (its own line gives why)" : late == WARM_WHY_LATER ? "a later start: this package was fully prewarmed before" : late == WARM_WHY_STALL ? "no line finished for DM_PSO_PREPARE_STALL_MS" :
             late == WARM_WHY_TAIL ? "every line taken, only the ones being built left; they finish on the prepare workers" : late == WARM_WHY_MARK ? "every line the start used before is taken (F lines); the ones being built finish on the prepare workers" : late == WARM_WHY_NOMARK ? "no first-frame mark in the lists: nothing known to wait for, the whole list goes to the background" : "the cap, DM_PSO_PREPARE_MAX_MS",
             (long)g_warm_done, lines, workers);
        // 首帧前这段工人时间花在哪（12-10 真机：出包预建后首帧前 0 条真编译，等待仍到 11.9 秒；整局随包拉取基础管线查询 1327 次共 57 秒）：
        //   截到此刻的拉取基础查询次数与耗时，余下（工人数 × 等待 − 查询）是从归档取精确管线等
        if (atomic_load(&g_hy_pre_n)) MLOG("pipeline prepare: before the first frame the prewarm workers looked up %llu package pulling bases (%llu found), %.1f ms in all; %d prepare workers waited %.0f ms each",
                                           (unsigned long long)atomic_load(&g_hy_pre_n), (unsigned long long)atomic_load(&g_hy_pre_hit), atomic_load(&g_hy_pre_ns) / 1e6, prepare_workers(), (bp_now() - t0) / 1e6);
        if (front) s2a_front_warm_released();
        { long left = lines - (long)g_warm_done; hl_mutex_lock(&g_fe_mu); fe_bg_begin(&g_fe, left > 0 ? (uint64_t)left : 0, bp_now()); pthread_mutex_unlock(&g_fe_mu); }   // fe_stat.h ②
        dispatch_group_notify(g, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ hl_mutex_lock(&g_fe_mu); fe_bg_end(&g_fe, bp_now()); pthread_mutex_unlock(&g_fe_mu); warm_finish();
            if (bgctx) { CFRelease((__bridge CFTypeRef)bgctx->tasks); free(bgctx->worder); free(bgctx); } });
        return 0;
    }
    atomic_store(&g_warm_front, 0);
    {   // 首帧前全部做完：跳过的拉取基础查询整张清单转后台补（同放行后 warm_bg_worker 的第一遍；混合管线关着时 warm_task_prefetch 直接返回）
        //   补查工人收工后才收尾（warm_finish → sh_release_unused 放库）：原先派完就返回 1、调用方当场 warm_finish，工人刚确认拉取入口在（pull_fn），
        //   另一条线程就把 pfn / pull_lib 清成 nil，工人拿 nil 拼 Metal 4 描述，系统转换时中止「vertexFunction must not be nil」（12-12 手机出包首开局 177/177 命中、首帧前做完必中，010013C00E930000）
        const char *e = getenv("DM_PSO_BG_THREADS"); int bw = e && atoi(e) > 0 ? atoi(e) : 2; __block _Atomic long pn = 0;
        dispatch_group_t pg = dispatch_group_create();
        for (int w = 0; w < bw; w++) dispatch_group_async(pg, dispatch_get_global_queue(WARM_BG_QOS, 0), ^{ PAR_WHO_SCOPE(PAR_WHO_PRE);
            for (;;) { warm_yield(); if (dm_gfx_session_stopping()) break; long q = atomic_fetch_add(&pn, 1); if (q >= n) break; WARM_PRE_R(tasks[(NSUInteger)q]); } });
        dispatch_group_notify(pg, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ warm_finish(); });
    }
    MLOG("pipeline prepare: %ld lines (%llu shaders, %llu render pipelines, %llu compute pipelines) in %.2f s on %d workers before the first frame (the first frame waited %.0f ms)%s",
         lines, (unsigned long long)g_warm_shaders, (unsigned long long)g_warm_rps, (unsigned long long)g_warm_cps, (bp_now() - t0) / 1e9, workers, (bp_now() - t0) / 1e6, shown ? ", a long wait" : "");
    return 0;   // 收尾交给上面补查工人组的 notify（不能当场 warm_finish：工人还在读着色器的拉取入口）
}
// The prewarm lists: DM_PSO_MANIFEST (off = none), else the package's seed beside the shader map and this device's user list, each when it exists. nil = none. say: log why
//   The cloud seed (pso_cloud.tsv) is not a prewarm list: it is the on-demand table (cloud_od_load, nvn_warm.h warm_od)
static NSString *cloud_seed_path(void) { NSString *user = pso_user_path(); return user ? [user.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"pso_cloud.tsv"] : nil; }
static void cloud_od_load(NSString *path);
static NSArray<NSString *> *warm_paths(int say) {
    const char *e = getenv("DM_PSO_MANIFEST");
    if (e && !strcmp(e, "off")) return nil;
    if (e && *e) return @[@(e)];
    // 两份清单各自独立：包里的种子表（出包时给的）与本机记下的 user 表（以前玩过建过的管线）。缺哪份就只用另一份。
    //   原先种子表一缺就整个返回 nil，本机 user 表跟着被丢：不预热 → 归档没有未命中可写（只有预热的未命中编进归档）→ 每次进游戏都冷编
    //   （D-EPJ8 真人快打 5 局全是「256 compiled, 0 from the archive, 0 written」；保留诊断 821 份里 90 份带这句，含奥德赛、旷野之息，v0.1.0 起如此）
    NSString *seed = [shmap_path().stringByDeletingLastPathComponent stringByAppendingPathComponent:@"pso_manifest.tsv"];
    NSMutableArray<NSString *> *all = [NSMutableArray array];
    if ([NSFileManager.defaultManager fileExistsAtPath:seed]) [all addObject:seed];
    else if (say) MLOG("pipeline prewarm: this package has no seed list (%s): prewarm uses this device's user list only", seed.UTF8String);
    NSString *user = pso_user_path();
    // 云端管线种子（11-25：手机直导 .s2arm 不经电脑出包，包里的种子表是导出那一刻的、常为空表）：App 导入 / 首次开这一款时按程序号取云端统一包
    //   g/<号> 的管线种子（ios/cloud_seed.m），原样存在本机清单旁的 pso_cloud.tsv。11-29 #1842 起不进这里的整张预热（全体玩家的并集：iPad 上一款大型开放世界游戏（01007EF00011E000）8.7 万行，
    //   后台编 231 秒、常驻 3 万条管线、实占 +1.4 GB、长帧）：warm_start 把它读成按需表（cloud_od_load），游戏登记哪一对着色器才建那一对的行
    if (user && [NSFileManager.defaultManager fileExistsAtPath:user]) [all addObject:user];
    else if (say) MLOG("pipeline prewarm: this device's user list %s%s", user ? "does not exist yet: " : "has no path (neither DM_PSO_USER nor DM_SAVE is set)", user ? user.UTF8String : "");
    return all.count ? all : nil;
}
// Tell the front end at once that the first frame will wait for the prewarm (10-30 device line, Monster Hunter Rise cold start mhrise_1030172905_1: the game's first present, 0.96 s, came
//   before its first submission, where the shader map loads lazily and the prewarm runs, so the loading page was taken down at that present and the 15 s prewarm showed black).
//   mtl_init runs at the game's first memory pool, before any present: (0, n) here, n = the lists' non-comment lines (an upper bound: warm_prepare drops repeats and stale keys and then
//   gives the exact total with its own (0, total)). The prewarm itself cannot move here: its pipelines need the depth mode the game sets later (nvn_be_set_depth_zero)
static void warm_announce(void) {
    if (!prepare_on()) return;
    NSArray<NSString *> *paths = warm_paths(0); long n = 0;
    for (NSString *path in paths) { NSString *txt = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
        for (NSString *l in [txt componentsSeparatedByString:@"\n"]) n += l.length && ![l hasPrefix:@"#"] && ![l hasPrefix:@"F\t"]; }   // F 行是首帧标记，不是要建的行
    if (n <= 0) return;
    int r = s2a_front_warm_tick(0, n);
    MLOG("pipeline prepare: announced before the first frame (%ld list lines; front end %s)", n, r < 0 ? "absent" : "told");
}
static void mtk_emu_prebuild(void);   // nvn_geometry.inc：宿主自跑任务 / 网格阶段的库按上一局清单开局后台先编
#if TARGET_OS_OSX
static NSArray<WarmTask *> *pc_ready_apply(NSArray<WarmTask *> *tasks, long *lines);
#endif
#if TARGET_OS_OSX
static long g_pc_base;
#endif
static void warm_start(void) {
    if (g_warm_started++) return;
    uint64_t ws0 = bp_now();   // 预热启动各步计时，下面 prepare_on() 那一支报「预热启动拆账」
    mtk_emu_prebuild();
    // 混合管线的随包首查预热（nvn_hybrid.inc hybrid_pkg_warm）：进程里第一次从 Metal 4 归档查中有一次性初始化，开局在后台付掉，不落在提交线程的第一次首遇上
    if (@available(macOS 26.0, iOS 26.0, *)) if (hybrid_on()) dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool { if (@available(macOS 26.0, iOS 26.0, *)) hybrid_pkg_warm(); } });
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ pso_user_seen_load(); });   // the record's dedupe set, off the submit thread (pso_user_seen_load)
    { NSString *cloud = cloud_seed_path(); if (cloud && [NSFileManager.defaultManager fileExistsAtPath:cloud]) dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool { cloud_od_load(cloud); } }); }
    uint64_t ws1 = bp_now();
    NSArray<NSString *> *paths = warm_paths(1);
    if (!paths) { bf_start(); return; }   // 没有预热清单：本机补随包计算管线照样做（首帧之后）
    if (!g_warm_items) g_warm_items = [NSMutableArray array];
    g_warm_t0 = bp_now(); atomic_store(&g_wp_t0, g_warm_t0);
    atomic_store(&g_warm_running, 1);
    pc_watch_start();
    if (prepare_on()) {
        long pf_files = 0, pf_ok = 0; uint64_t wsp = bp_now(); warm_fb_prefill(&pf_files, &pf_ok);
        uint64_t ws2 = bp_now(), fbc0 = atomic_load(&g_warm_fb_calls), fbn0 = atomic_load(&g_warm_fb_ns);
        long lines = 0; NSSet<NSData *> *marks = nil; NSArray<WarmTask *> *pt = warm_parse_marks(paths, &lines, &marks); NSArray<WarmTask *> *tasks = warm_front_apply(pt, marks); warm_fb_seen_drop(); uint64_t ws3 = bp_now();
#if TARGET_OS_OSX
        tasks = pc_ready_apply(tasks, &lines);
#endif
        warm_urgent_index(tasks);
#if TARGET_OS_OSX
        pc_indexed(tasks);
#endif
        uint64_t ws4 = bp_now();
        int fin = 0;
        if (!lines) { MLOG("pipeline prepare: the prewarm lists hold nothing to build"); fin = 1; }
        else fin = warm_prepare(tasks, lines);
        // 「读兜底文件」算在「解析清单」里；云端种子同时在另一条线程上解析时它的那几次也会计进来
        MLOG("预热启动拆账：任务 / 网格库预编 %.3f、其余开头 + 找清单 %.3f、多核先过兜底目录 %.3f（%ld 个 json、当前翻译器的 %ld 个）、解析清单 %.3f（%ld 行、%lu 个任务；其中读兜底文件 %llu 次 %.3f）、插队索引 %.3f、准备 %.3f（秒）",
             (ws1 - ws0) / 1e9, (wsp - ws1) / 1e9, (ws2 - wsp) / 1e9, pf_files, pf_ok, (ws3 - ws2) / 1e9, lines, (unsigned long)tasks.count, (unsigned long long)(atomic_load(&g_warm_fb_calls) - fbc0), (atomic_load(&g_warm_fb_ns) - fbn0) / 1e9, (ws4 - ws3) / 1e9, (bp_now() - ws4) / 1e9);
        if (fin) warm_finish();
        return;
    }
    // warm_bg: DM_PSO_BG_THREADS workers (default 2) at WARM_BG_QOS while the game plays: first uses (pso_pend, user-initiated) go ahead of them at the compiler service, and two
    //   workers keep the compile load off the cores the game and the system need (six at user-initiated were the heat above)
    dispatch_async(dispatch_get_global_queue(WARM_BG_QOS, 0), ^{ @autoreleasepool { long lines = 0; NSSet<NSData *> *marks = nil; NSArray<WarmTask *> *pt = warm_parse_marks(paths, &lines, &marks); NSArray<WarmTask *> *ts = warm_front_apply(pt, marks); warm_urgent_index(ts);
#if TARGET_OS_OSX
        g_pc_base = 0; pc_indexed(ts);
#endif
        atomic_store(&g_wp_total, lines); atomic_store(&g_wp_why, WARM_WHY_CONFIG); atomic_store(&g_wp_phase, WARM_BG);
        const char *e = getenv("DM_PSO_BG_THREADS"); int workers = e && atoi(e) > 0 ? atoi(e) : 2; long n = (long)ts.count;
        MLOG("pipeline prewarm: %ld lines in the background on %d workers at default QoS, the game does not wait for it", lines, workers);
        __block _Atomic long next = 0; dispatch_group_t g = dispatch_group_create();
        for (int w = 0; w < workers; w++) dispatch_group_async(g, dispatch_get_global_queue(WARM_BG_QOS, 0), ^{
            for (;;) { long i = warm_pick(&next, n); if (i < 0 || dm_gfx_session_stopping()) break; warm_task(ts[(NSUInteger)i]); }
        });
        dispatch_group_notify(g, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ warm_finish(); }); } });
}
// 云端种子按需表（11-29 #1842，nvn_warm.h warm_od）：本局读一次（开局 warm_start 见到文件就读；起局后才下到的，cloud_seed.m 写好时 s2a_warm_cloud_arrived 读）。
//   游戏登记一对着色器（prog_get → cloud_od_bump，在首次用它绘制之前）时，表里这一对的管线行交给一条后台串行队列建（WARM_BG_QOS，编好的照常写进设备归档）；
//   每行只建一次，没登记过的一行都不建。表读成之前已登记的程序不补（首遇照常走首遇路径）。
//   11-28 0400486024DEC000 首装（种子起局后才下到、进新场景约 550 条首遇在提交线程上现编 30 秒）那件仍由这里接住：进场景时游戏先登记程序，这一对的行随即在后台建
static os_unfair_lock g_cd_lock = OS_UNFAIR_LOCK_INIT;
static warm_od g_cd;                      // 下标（g_cd_lock）
static NSArray<WarmTask *> *g_cd_tasks;   // 表的行（读成后不变）
static _Atomic int g_cd_loaded;           // 本局读过了（读一次）
static _Atomic uint64_t g_cd_built;       // 按需交出去的行数
static dispatch_queue_t cloud_od_queue(void) { static dispatch_queue_t q; static dispatch_once_t once; dispatch_once(&once, ^{ q = dispatch_queue_create("dm.nvn.cloud-od", dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, WARM_BG_QOS, 0)); }); return q; }
static void cloud_od_load(NSString *path) {
    if (!path || atomic_exchange(&g_cd_loaded, 1)) return;
    long lines = 0; NSArray<WarmTask *> *ts = warm_parse(@[path], &lines);
    uint64_t *keys = calloc(ts.count ? ts.count : 1, sizeof *keys), *vk = calloc(ts.count ? ts.count : 1, sizeof *vk), *fk = calloc(ts.count ? ts.count : 1, sizeof *fk); long pairs = 0;
    for (NSUInteger i = 0; keys && vk && fk && i < ts.count; i++) { WarmTask *t = ts[i]; if (t->kind != 1 && t->kind != 4) continue;
        keys[i] = warm_od_hash(t->vkey.UTF8String, t->fkey ? t->fkey.UTF8String : NULL); if (!keys[i]) keys[i] = 1; pairs++;
        vk[i] = warm_od_hash1(t->vkey.UTF8String); fk[i] = t->fkey ? warm_od_hash1(t->fkey.UTF8String) : 0; }
    warm_od o; memset(&o, 0, sizeof o); int ok = keys && vk && fk && warm_od_build(&o, keys, (long)ts.count) == 0 && warm_od_build_stage(&o, keys, vk, fk) == 0; free(keys); free(vk); free(fk);
    if (!ok) { warm_od_free(&o); MLOG("【红】 pipeline prewarm: the cloud seed's on-demand table could not be built (out of memory): %s unused this run", path.UTF8String); return; }
    hl_unfair_lock(&g_cd_lock); warm_od_free(&g_cd); g_cd = o; g_cd_tasks = ts; os_unfair_lock_unlock(&g_cd_lock);
    MLOG("pipeline prewarm: the cloud seed %s: %ld lines kept as an on-demand table (%ld pipeline lines, built when the game registers their shader pair, or both stages one at a time), none prewarmed in bulk", path.UTF8String, lines, pairs);
}
static void cloud_od_bump(const char *vk, const char *fk) {
    if (!vk || !atomic_load(&g_cd_loaded)) return;
    long rows[64]; uint64_t h = warm_od_hash(vk, fk); if (!h) h = 1;
    hl_unfair_lock(&g_cd_lock); long n = warm_od_bump(&g_cd, h, rows, 64); NSArray<WarmTask *> *ts = g_cd_tasks; os_unfair_lock_unlock(&g_cd_lock);
    if (n <= 0) return;
    uint64_t total = atomic_fetch_add(&g_cd_built, (uint64_t)n) + (uint64_t)n, before = total - (uint64_t)n;
    if (!before || (before ^ total) > before) MLOG("pipeline prewarm: cloud seed on demand: %llu lines handed to the background so far (the game registered their shader pairs)", (unsigned long long)total);
    for (long k = 0; k < n; k++) { WarmTask *t = ts[(NSUInteger)rows[k]]; FIRST_PEND_IN(); dispatch_async(cloud_od_queue(), ^{ @autoreleasepool { FIRST_PEND_SCOPE; if (!dm_gfx_session_stopping()) warm_task(t); } }); }
}
static _Atomic uint64_t g_cd_stage_built;   // 其中按单阶段登记交出去的行数
static void cloud_od_stage(const char *k) {
    if (!k || !atomic_load(&g_cd_loaded)) return;
    uint64_t h = warm_od_hash1(k); if (!h) return;
    for (;;) {
        long rows[64]; hl_unfair_lock(&g_cd_lock); long n = warm_od_stage(&g_cd, h, rows, 64); NSArray<WarmTask *> *ts = g_cd_tasks; os_unfair_lock_unlock(&g_cd_lock);
        if (n <= 0) return;
        uint64_t total = atomic_fetch_add(&g_cd_stage_built, (uint64_t)n) + (uint64_t)n, before = total - (uint64_t)n;
        atomic_fetch_add(&g_cd_built, (uint64_t)n);
        if (!before || (before ^ total) > before) MLOG("pipeline prewarm: cloud seed on demand: %llu lines handed to the background after both their stages were registered one at a time (vertex-only / fragment-only programs)", (unsigned long long)total);
        for (long j = 0; j < n; j++) { WarmTask *t = ts[(NSUInteger)rows[j]]; FIRST_PEND_IN(); dispatch_async(cloud_od_queue(), ^{ @autoreleasepool { FIRST_PEND_SCOPE; if (!dm_gfx_session_stopping()) warm_task(t); } }); }
        if (n < 64) return;   // 满 64 行：同一阶段可能还有齐了没交的，接着取（warm_od_stage 记账幂等）
    }
}
// ios/cloud_seed.m：云端种子写好时调（多款容器别的款不算）。开局前到的 warm_start 自己读；起局后才到的在这里读成按需表
__attribute__((visibility("default"))) void s2a_warm_cloud_arrived(const char *path) {
    if (!path || !*path) return;
    NSString *got = @(path);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool {
        NSString *mine = cloud_seed_path();
        if (!mine || ![mine.stringByStandardizingPath isEqualToString:got.stringByStandardizingPath] || !g_warm_started) return;
        cloud_od_load(got);
    } });
}
// S2Arm pso harvest (S2A_PSO_HARVEST=<folder>, Mac only, shader line 10-26): the pack builds the package's pipeline archives without running the game ("no trial run at pack
//   time"): initialize Metal, load the shader map and the package's seed list (DM_NVN_SHMAP / DM_MSL_DIR as for a run), set the game's depth mode, run the prepare step on every
//   core and write each pipeline it builds into <folder> at once (pso_archive.h, the same keys the device looks up), then return. The depth mode decides every vertex entry
//   (nvn_be_set_depth_zero), and only the game sets it: DM_PSO_HARVEST_DEPTH=zero (near = 0) or gl must be given, a guess would make archives that never hit.
//   The shader line turns the archives into the target GPU's (metal-tt) and ships them in shaders/direct/pipelines/ (par_bundle_for). Returns 0, or 1 with the reason logged
int nvn_pso_harvest(const char *dir) {
    const char *dm = getenv("DM_PSO_HARVEST_DEPTH");
    if (!dm || (strcmp(dm, "zero") && strcmp(dm, "gl"))) { MLOG("【红】 pipeline harvest: DM_PSO_HARVEST_DEPTH must be zero or gl (the game's nvnDeviceSetDepthMode decides every vertex entry)"); return 1; }
    // The package's shader map and libraries: a run sets them at the game's first nvnBootstrapLoader (host_adapt.m direct_paths); no game runs here, so the same paths from S2A_GAME_DATA
    { const char *gd = getenv("S2A_GAME_DATA"); char p[1300];
      if (gd && *gd) { snprintf(p, sizeof p, "%s/shaders/direct", gd); setenv("DM_MSL_DIR", p, 0); snprintf(p, sizeof p, "%s/shaders/direct/shader_map.tsv", gd); setenv("DM_NVN_SHMAP", p, 0); }
      if (!getenv("DM_NVN_SHMAP") || !getenv("DM_MSL_DIR")) { MLOG("【红】 pipeline harvest: give S2A_GAME_DATA (the package folder), or DM_NVN_SHMAP and DM_MSL_DIR"); return 1; } }
    [NSFileManager.defaultManager createDirectoryAtPath:@(dir) withIntermediateDirectories:YES attributes:nil error:nil];
    g_par_harvest = dir; setenv("DM_PSO_PREPARE", "1", 1); setenv("DM_PSO_PREPARE_MAX_MS", "0", 1); unsetenv("DM_PSO_USER"); unsetenv("DM_SAVE");   // the package's seed list only
    mtl_init();
    nvn_be_set_depth_zero(!strcmp(dm, "zero"));
    uint64_t t0 = bp_now();
    shmap_load();   // ends with warm_start: the prepare step, waiting for every line
    while (atomic_load(&g_warm_running)) hl_usleep(10000);
    MLOG("pipeline harvest into %s: depth mode %s, %llu written, %llu failed to write, %.1f s", dir, dm, (unsigned long long)atomic_load(&g_par_written), (unsigned long long)atomic_load(&g_par_write_failed), (bp_now() - t0) / 1e9);
    return atomic_load(&g_par_written) ? 0 : 1;
}
// 出包末尾预建开局管线（iOS 手机出包，12-10）：这一款开局的前半段提前到出包末尾跑——同一进程接着点开始就是这一款（今天本来一进程一款），
//   不另起一套：调用方先按开局同一套路径写好环境（S2A_GAME_DATA / DM_MSL_DIR / DM_NVN_SHMAP / DM_PSO_USER，host_adapt.m s2a_direct_paths_ahead），
//   这里照开局建设备、读映射表、开本机归档（pipelines/ 在 DM_PSO_USER 旁、身份 identity.json 同开局：系统升级 / 换翻译链就整档作废重建，不另加门），
//   按预热清单（随包种子 + 本机清单）在满核上建完，编出的管线照开局写进本机归档。深度模式出包时不知道（游戏开局 nvnDeviceSetDepthMode 才定），
//   两种各建一遍：先 near=0、再 GL（NVN 缺省）。开局那一次预热不再跑（g_warm_started）：清单全建过了，游戏用到的这一种在内存里、另一种在归档里，
//   加载页收不到预热进度 = 没有要等的（不给假进度）。本进程图形层已起过（已开局 / 已预建）回 2，不动任何状态。
//   回 0 = 建完（*lines 清单行数，*compiled 真现编条数，*written 写进归档条数）；1 = 失败（原因已进日志）
// 预建范围（12-12，010015100B514000 真机段 12 整张清单 1.3 万行 × 两种深度模式 1150 秒、0100000000010000 2735 秒，开局 180 秒只用到几十条）：只建开局那一段——
//   清单带首帧标记时就是标记行（开局首帧前等的正是它们，warm_prepare MARK）；没有标记时取清单前 PB_PREFIX_ROWS 行（种子按首用先后排，前缀就是开局最先用到的）。
//   其余照开局后台预热 / 首遇现取。→ 预建要建的行（ordered 已按标记排到最前，mk = 带标记的行数）
#define PB_PREFIX_ROWS 512
static NSArray<WarmTask *> *pb_scope(NSArray<WarmTask *> *ordered, long mk) {
    NSUInteger n = mk > 0 ? (NSUInteger)mk : MIN(ordered.count, (NSUInteger)PB_PREFIX_ROWS);
    return n >= ordered.count ? ordered : [ordered subarrayWithRange:NSMakeRange(0, n)];
}
int nvn_pso_prebuild(long *lines, uint64_t *compiled, uint64_t *written) {
    *lines = 0; *compiled = *written = 0;
    if (g_dev || g_warm_started) { MLOG("pipeline prebuild: the graphics layer already started in this process (a run or an earlier prebuild): nothing done"); return 2; }
    if (!getenv("DM_NVN_SHMAP") || !getenv("DM_MSL_DIR") || !pso_user_path()) { MLOG("【红】 pipeline prebuild: DM_NVN_SHMAP, DM_MSL_DIR and DM_PSO_USER (or DM_SAVE) must be set as a run sets them"); return 1; }
    g_warm_started = 1;   // 映射表读完不起开局预热（shmap_load_once 末尾 warm_start）：下面按两种深度模式自己建
    // 只写归档、不留对象（D-8JM3：长局常驻管线 4655 个、其中预热了没认领的 1274 个，Metal 到 6852 MB 爆内存）：建出的管线 / 着色器不进交接队列 g_warm_items、
    //   不先取随包拉取基础进 g_pbase，建完即放；两种深度模式里开局只用得上一种，留着另一半永远没人认领。开局按归档命中现取，常驻同不预建时一样
    g_pb_only = 1;
    uint64_t t0 = bp_now();
    mtl_init(); shmap_load(); par_open_dir();
    if (!g_par_on) { MLOG("【红】 pipeline prebuild: the device pipeline archive did not open (DM_PSO_ARCHIVE=0, or no folder): nothing to keep the pipelines in"); return 1; }
    NSArray<NSString *> *paths = warm_paths(1);
    NSSet<NSData *> *marks = nil; long mk = 0;
    NSArray<WarmTask *> *all = paths ? warm_front_order(warm_parse_marks(paths, lines, &marks), marks, &mk) : @[];
    NSArray<WarmTask *> *tasks = pb_scope(all, mk);
    MLOG("pipeline prebuild: %lu of %lu list lines (%s)", (unsigned long)tasks.count, (unsigned long)all.count,
         mk > 0 ? "the lines carrying the first-frame mark" : "no first-frame mark: the list's first lines, in first-use order");
    uint64_t c0 = atomic_load(&g_par_compiled), w0 = atomic_load(&g_par_written);
    for (int pass = 0; pass < 2 && tasks.count; pass++) {
        nvn_be_set_depth_zero(pass == 0);
        uint64_t tp = bp_now(), cp = atomic_load(&g_par_compiled);
        dispatch_apply(tasks.count, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t i) { warm_task(tasks[i]); });
        MLOG("pipeline prebuild: depth mode %s, %lu tasks in %.1f s, %llu really compiled", pass == 0 ? "near=0" : "near=-w (GL)", (unsigned long)tasks.count,
             (bp_now() - tp) / 1e9, (unsigned long long)(atomic_load(&g_par_compiled) - cp));
        g_warm_rps = g_warm_cps = g_warm_shaders = 0; g_warm_mps = 0;   // 建完即放：预建的计数不留给开局（常驻读数、单测 ⑥）
        par_seal_all(0);   // 这一遍写完再起下一遍：两种模式分批写（键不带深度模式时后一批被当重复丢掉，单测 ① 判的就是这一种）
    }
    par_seal_all(0);   // 还在内存批里的都落盘才算预建完：出包之后 App 被杀，下次开局照样命中
    g_pb_only = 0;
    sh_release_unused();   // 着色器库同预热结束时一样放（iOS 缺省放）：开局首用重读
    atomic_store(&g_wp_phase, WARM_DONE);
    *compiled = atomic_load(&g_par_compiled) - c0; *written = atomic_load(&g_par_written) - w0;
    MLOG("pipeline prebuild into %s: %lu of %ld list lines × 2 depth modes, %llu really compiled, %llu written into the archive, %llu failed to write, %.1f s",
         g_par_dir.UTF8String, (unsigned long)tasks.count, *lines, (unsigned long long)*compiled, (unsigned long long)*written, (unsigned long long)atomic_load(&g_par_write_failed), (bp_now() - t0) / 1e9);
    return 0;
}
// ---- 预先编译（2027-01-01）：玩家在启动器里点「预先编译」，不开游戏就把整张清单（随包种子 + 本机清单）编进本机归档 ----
// 与 nvn_pso_prebuild 的差别：整张清单而不是开局那一段；只编这款用的那一种深度模式；随时能停（SIGTERM，编完手上的就落盘退出），下次接着编——
//   编好的在归档里，再跑一遍是命中、很快就过。一局里的后台预热写的是同一份归档，进度也记在同一份 precompile.json（启动器一张任务卡、
//   游戏里的「编译 45%」都读它），所以开局是接着编，不是从头来。只有 Mac 有这条：iPhone / Apple TV 一字不变。
#if TARGET_OS_OSX
static long g_pc_base; static _Atomic long g_pc_total, g_pc_done; static int g_pc_modes = 1; static _Atomic int g_pc_depth = -1;   // base：上次已编到第几行（同一份清单、同一系统才接）；depth：-1 还不知道
static NSString *g_pc_seed, *g_pc_seed_id; static unsigned long long g_pc_user_size, g_pc_user_prev; static int g_pc_full; static long g_pc_lines;   // full：上次记的是整张编完；user_prev：那时本机清单多大，后面的是新录的
// 预先编译停下时编到清单的第几条（之前的都落盘了）：下次直接从这里接着编，不从头核对一遍（几万条要一两分钟，进度看着像卡住）。
//   只有它自己停下时写；一局的后台预热也写这份进度，写的时候没有这一项（那一局可能改了本机清单和首帧标记，顺序会变），下次就从头核对
static long g_pc_next;
#define PC_FN 1   // precompile.json 的 fn：编完的归档里连特化函数也有（pso_archive.h par_fn）；启动器 PrecompileState.swift 同一个数
static void pc_tiny(void);
static NSString *pc_state_path(void) { NSString *u = pso_user_path(); return u ? [u.stringByDeletingLastPathComponent stringByAppendingPathComponent:@"precompile.json"] : nil; }
static NSString *pc_os(void) { char b[64] = ""; size_t n = sizeof b; sysctlbyname("kern.osversion", b, &n, NULL, 0); return @(b); }   // 系统的 build 号：换了系统编好的全要重来；不用 operatingSystemVersionString，它跟着界面语言变，启动器比不了
static NSString *pc_hold_path(void) { return [pc_state_path().stringByDeletingLastPathComponent stringByAppendingPathComponent:@"precompile.hold"]; }   // 启动器放着 = 这一局先别编
static NSString *pc_file_id(NSString *path) {   // 大小:修改时刻（秒）；启动器按同一写法比（PrecompileState.swift）
    struct stat st; return path && !stat(path.fileSystemRepresentation, &st) ? [NSString stringWithFormat:@"%lld:%ld", (long long)st.st_size, (long)st.st_mtimespec.tv_sec] : @"";
}
// 归档里的批文件数，编完时记进 precompile.json（batches）：之后少了 = 被人删过，不算编完。索引没了一条都取不到，算 0。启动器按同一写法比
static long pc_batch_count(NSString *dir) {
    if (access([dir stringByAppendingPathComponent:@"batches.tsv"].fileSystemRepresentation, F_OK)) return 0;
    long n = 0; for (NSString *f in [NSFileManager.defaultManager contentsOfDirectoryAtPath:dir error:nil]) n += [f hasPrefix:@"batch-"] && [f hasSuffix:@".metalarchive"];
    return n;
}
static NSString *pc_archive_dir(void) { return [pso_user_path().stringByDeletingLastPathComponent stringByAppendingPathComponent:@"pipelines"]; }
static NSDictionary *pc_state_read(void) {
    NSData *d = pc_state_path() ? [NSData dataWithContentsOfFile:pc_state_path()] : nil; id o = d ? [NSJSONSerialization JSONObjectWithData:d options:0 error:nil] : nil;
    return [o isKindOfClass:NSDictionary.class] ? o : nil;
}
// 读清单之前调：记下清单是哪一份，上次编到哪（归档还在、系统没换、随包清单没变才接着算）
static void pc_state_begin(void) {
    NSString *seed = [shmap_path().stringByDeletingLastPathComponent stringByAppendingPathComponent:@"pso_manifest.tsv"], *user = pso_user_path(); struct stat st;
    g_pc_seed = seed; g_pc_seed_id = pc_file_id(seed); g_pc_user_size = user && !stat(user.fileSystemRepresentation, &st) ? (unsigned long long)st.st_size : 0;
    NSDictionary *o = pc_state_read(); g_pc_base = 0;
    NSString *ident = [pc_archive_dir() stringByAppendingPathComponent:@"identity.json"];
    // 深度模式是游戏自己的设置：清单、系统、翻译链换了照样算数（原先一起丢掉，游戏每更新一次就两种都编，多编一整套用不到的）。游戏真换了模式，开一局会改记（pc_watch_tick）
    NSString *dm = o[@"depth"]; if ([dm isEqual:@"zero"]) g_pc_depth = 1; else if ([dm isEqual:@"gl"]) g_pc_depth = 0;
    if (!o || ![NSFileManager.defaultManager fileExistsAtPath:ident] || ![o[@"seed"] isEqual:g_pc_seed_id] || ![o[@"os"] isEqual:pc_os()] || ![o[@"chain"] isEqual:@DMSH_CHAIN]) return;
    if ([o[@"phase"] isEqual:@"done"] && pc_batch_count(pc_archive_dir()) < [o[@"batches"] longValue]) { MLOG("precompile: some of the compiled files are gone: the list is gone through again"); return; }
    if ([o[@"fn"] intValue] != PC_FN) o = @{};   // 特化函数还没存过的旧归档：再过一遍清单（管线都在，只补函数）
    g_pc_modes = [o[@"modes"] intValue] == 2 ? 2 : 1; g_pc_base = MAX(0L, [o[@"done"] longValue]);
    if (g_pc_modes == 1 && [o[@"phase"] isEqual:@"paused"] && [o[@"user"] unsignedLongLongValue] == g_pc_user_size) g_pc_next = MAX(0L, [o[@"next"] longValue]);
    g_pc_user_prev = [o[@"user"] unsignedLongLongValue];
    g_pc_full = g_pc_modes == 1 && g_pc_depth >= 0 && [o[@"phase"] isEqual:@"done"] && g_pc_base > 0 && g_pc_base >= [o[@"total"] longValue] && g_pc_user_prev <= g_pc_user_size;
}
// 本机清单里上次编完之后才录的行（从 user_prev 起），规整后的种子键 / 计算键
static NSSet *pc_new_rows(void) {
    NSMutableSet *s = [NSMutableSet set]; NSData *d = g_pc_user_size > g_pc_user_prev ? [NSData dataWithContentsOfFile:pso_user_path()] : nil;
    NSString *t = d.length > g_pc_user_prev ? [[NSString alloc] initWithData:[d subdataWithRange:NSMakeRange((NSUInteger)g_pc_user_prev, d.length - (NSUInteger)g_pc_user_prev)] encoding:NSUTF8StringEncoding] : nil;
    for (NSString *l in [t componentsSeparatedByString:@"\n"]) { NSArray<NSString *> *c = [l componentsSeparatedByString:@"\t"]; pso_skey sk;
        if (c.count >= 2 && [c[0] isEqualToString:@"C"]) [s addObject:lib_name_canon(c[1])];
        else if (c.count >= 2 && ([c[0] isEqualToString:@"R"] || [c[0] isEqualToString:@"M"]) && !pso_skey_parse(c[1].UTF8String, &sk)) { skey_canon(&sk); sk.k.fc &= (uint8_t)fc_mask(); [s addObject:[NSData dataWithBytes:&sk length:sizeof sk]]; } }
    return s;
}
// 上次整张编完：把要先取的行（带首帧标记的、这台机器以前用过的、编完之后新录的）排到最前，别的留给 warm_bump。*lines 改成先取的行数
//   网格行全部先取，紧跟首帧标记、排在用过的普通行之前：没赶上的一条要提交线程等 100–300 毫秒，普通的约 1 毫秒（开机 25 秒就读档的一局：4 条网格共等 1 秒）；都是从归档取，不现编。
//   不看用过没有：游戏要画了才登记网格程序，warm_bump 来不及，提交线程只能一条一条等；包里已有的行不再录进本机清单，也认不出用过没有
//   （01-02 M1 Pro：330 条里读档进场等了 21 条、1.7 秒）
static NSArray<WarmTask *> *pc_ready_apply(NSArray<WarmTask *> *tasks, long *lines) {
    g_pc_lines = *lines;
    if (!g_pc_full) return tasks;   // 深度模式此刻可能还没定（游戏第一次提交之前才设），对不对在 pc_watch_tick 里判
    NSSet *fresh = pc_new_rows(); NSMutableArray<WarmTask *> *first = [NSMutableArray array], *a = [NSMutableArray array], *mesh = [NSMutableArray array], *b = [NSMutableArray arrayWithCapacity:tasks.count]; long i = 0, nf = 0;
    for (WarmTask *t in tasks) { int f = fresh.count && t->kind && [fresh containsObject:t->kind == 2 ? (id)t->key : (id)t->rs[0]]; nf += f; [(i++ < g_warm_mk ? first : t->kind == 4 ? mesh : t->mine || f ? a : b) addObject:t]; }
    [first addObjectsFromArray:mesh]; [first addObjectsFromArray:a]; a = first; g_pc_sweep = (long)a.count; [a addObjectsFromArray:b]; *lines = g_pc_sweep;
    MLOG("pipeline prewarm: the whole list (%ld lines) was compiled before: %ld lines are loaded first (used on this Mac, %ld new since, and the %ld task / mesh lines, ahead of the others), the others when the game registers their programs", g_pc_lines, g_pc_sweep, nf, (long)mesh.count);
    return a;
}
static void pc_state_write(const char *phase) {
    NSString *path = pc_state_path(); long total = atomic_load(&g_pc_total); if (!path || (total <= 0 && strcmp(phase, "done"))) return;
    int d = atomic_load(&g_pc_depth);
    NSMutableDictionary *o = [@{@"v": @1, @"fn": @PC_FN, @"phase": @(phase), @"done": @(atomic_load(&g_pc_done)), @"total": @(total), @"modes": @(g_pc_modes), @"depth": d < 0 ? @"" : d ? @"zero" : @"gl",
                        @"seed": g_pc_seed_id ?: @"", @"seedPath": g_pc_seed ?: @"", @"user": @(g_pc_user_size), @"os": pc_os(), @"chain": @DMSH_CHAIN, @"pid": @(getpid())} mutableCopy];
    if (!strcmp(phase, "done")) o[@"batches"] = @(pc_batch_count(pc_archive_dir()));
    if (g_pc_next > 0 && g_pb_only && g_pc_modes == 1 && !strcmp(phase, "paused")) o[@"next"] = @(g_pc_next);
    [[NSJSONSerialization dataWithJSONObject:o options:NSJSONWritingSortedKeys error:nil] writeToFile:path atomically:YES];
}
// 只往前走：接着编时前面那些是从归档取，数到上次那一行之前一直显示上次的数
static void pc_advance(long done, long total) { long v = MAX(done, MIN(g_pc_base, total)); if (v > total) v = total; if (v > atomic_load(&g_pc_done)) atomic_store(&g_pc_done, v); }
// 宿主读（任何线程）：这一局还要不要显示编译进度。1 = 在编，2 = 暂停着，0 = 不用显示
__attribute__((visibility("default"))) int s2a_precompile_progress(long *done, long *total) {
    long t = atomic_load(&g_pc_total), d = atomic_load(&g_pc_done); if (t <= 0 || d >= t || !atomic_load(&g_warm_running)) return 0;
    *done = d; *total = t; return atomic_load(&g_pc_hold) ? 2 : 1;
}
static void pc_watch_tick(dispatch_source_t src) {
    long lines = atomic_load(&g_wp_total); int fin = !atomic_load(&g_warm_running);
    if (atomic_load(&g_pc_ready)) {   // 整张早就编完：没有进度要报。新录的那几行取完才把清单大小往后记，没取完就退出的下一局再来
        int over = atomic_load(&g_par_ending), d = atomic_load(&g_depth_zero) ? 1 : 0;
        if (!over && (!fin || atomic_load(&g_cur_frame) <= 0)) return;
        if (!over && d != atomic_load(&g_pc_depth)) {   // 游戏换了深度模式（更新过）：编好的是另一套，这一局按登记边玩边编，记成没编，下次预先编译按新的来
            MLOG("pipeline prewarm: the list was compiled for the other depth mode: to be compiled again"); atomic_store(&g_pc_depth, d); atomic_store(&g_pc_total, g_pc_lines); atomic_store(&g_pc_done, 0); pc_state_write("paused");
        } else if (!over) { atomic_store(&g_pc_total, g_pc_lines); atomic_store(&g_pc_done, g_pc_lines); pc_state_write("done"); }
        dispatch_source_cancel(src); return;
    }
    atomic_store(&g_pc_hold, !fin && !access(pc_hold_path().fileSystemRepresentation, F_OK));
    if (lines <= 0) { if (fin) dispatch_source_cancel(src); return; }
    if (!atomic_load(&g_pc_total)) { if (g_pc_modes == 2) { g_pc_base = 0; g_pc_modes = 1; } atomic_store(&g_pc_total, lines); }   // 上次两种都编、只编了一部分：不知道这局用的那一种编了多少，从头数
    // 深度模式游戏自己设（第一次提交之前）：有过一帧就定了，记下来，下次预先编译只编这一种
    if (atomic_load(&g_cur_frame) > 0) atomic_store(&g_pc_depth, atomic_load(&g_depth_zero) ? 1 : 0);
    long skip = atomic_load(&g_warm_budget_skip), done = atomic_load(&g_warm_done) - skip;
    if (!fin && done >= lines) done = lines - 1;   // 最后几条还在编
    if (fin && !skip && !atomic_load(&g_par_ending)) done = lines;
    pc_advance(done, lines);
    pc_state_write(atomic_load(&g_pc_done) >= lines ? "done" : fin || atomic_load(&g_pc_hold) ? "paused" : "running");
    if (fin && (atomic_load(&g_pc_depth) >= 0 || atomic_load(&g_par_ending))) dispatch_source_cancel(src);
}
static void pc_watch_start(void) {
    if (!pc_state_path()) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool { pc_tiny(); } });   // 一局里新特化的函数也要存
    pc_state_begin(); unlink(pc_hold_path().fileSystemRepresentation);   // 上一局留下的暂停不算这一局的
    dispatch_source_t src = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0));
    dispatch_source_set_timer(src, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), NSEC_PER_SEC, NSEC_PER_SEC / 4);
    dispatch_source_set_event_handler(src, ^{ @autoreleasepool { pc_watch_tick(src); } });   // 处理块持着 src，cancel 之后放掉
    dispatch_resume(src);
}
// 作业层按行读 S2A_PROGRESS（「时刻 阶段 已完成 总数」，同 tools/progress.py）
static void pc_report(void) {
    const char *pf = getenv("S2A_PROGRESS"); pc_state_write("running"); if (!pf || !*pf) return;
    FILE *f = fopen(pf, "a"); if (!f) return;
    fprintf(f, "%.3f\t画面预先编译\t%ld\t%ld\n", NSDate.date.timeIntervalSince1970, atomic_load(&g_pc_done), atomic_load(&g_pc_total)); fclose(f);
}
static int pc_workers(void) { const char *e = getenv("DM_PSO_PRECOMPILE_THREADS"); int n = e ? atoi(e) : 0; return n > 0 ? n : prepare_workers(); }
// 编一段 [from, to)：返回这一段编完没有（0 = 中途收到停）
static int pc_build(NSArray<WarmTask *> *tasks, long from, long to, void (^tick)(void)) {
    __block _Atomic long next = from; dispatch_group_t g = dispatch_group_create();
    for (int w = pc_workers(); w > 0; w--) dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        for (;;) { long i = atomic_fetch_add(&next, 1); if (i >= to || atomic_load(&g_pc_stop)) break; warm_task(tasks[(NSUInteger)i]); } });
    while (dispatch_group_wait(g, dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC))) if (tick) tick();   // hl:raw 预先编译是单独一个进程，不装游戏，没有游戏线程、不持核
    if (tick) { tick(); g_pc_next = MAX(from, atomic_load(&next) - 2L * pc_workers()); }   // 停的时候手上那几条可能只编了一半：往回退
    return !atomic_load(&g_pc_stop);
}
S2A_HELPER_SRC(h_par_tiny, "par_tiny", "#include <metal_stdlib>\nkernel void s2a_par_tiny() {}\n");   // registered helper (nvn_helper.h): see g_par_tiny
// 这个进程只编管线、没有画面要等：系统的编译服务缺省只给很少几路（01-01 M1 Pro 取样：8 条线程在等，它只用 1.4 核），放开；每批先垫一支空管线（g_par_tiny）
static void pc_speed_up(void) {
#if TARGET_OS_OSX
    if (@available(macOS 13.3, *)) if ([g_dev respondsToSelector:@selector(setShouldMaximizeConcurrentCompilation:)]) g_dev.shouldMaximizeConcurrentCompilation = YES;
#endif
    pc_tiny();
}
static void pc_tiny(void) {
    NSError *e = nil; id<MTLFunction> f = [s2a_helper_lib(&h_par_tiny, g_dev, &e) newFunctionWithName:@"s2a_par_tiny"];
    if (!f) { MLOG("precompile: the empty pipeline failed to build: %s", e.localizedDescription.UTF8String); return; }
    MTLComputePipelineDescriptor *d = [MTLComputePipelineDescriptor new]; d.computeFunction = f; g_par_tiny = d;
}
// 整张编完之后删掉没用的批文件：里面每个键都已在更新的批里重写过（游戏更新、着色器变了），只占盘（01-02 实测一款 2.75 GB）。还有一个键在用的整份留着。
//   索引从盘上重读，不用内存那份（par_drop 去掉、没重编成的键，盘上仍算在用）；索引读不到 / 是空的、拿不到跨进程锁（别的宿主可能正在写批）就一份都不删
static void pc_clean_batches(void) {
    NSFileManager *fm = NSFileManager.defaultManager; NSUInteger n = 0; unsigned long long bytes = 0; uint64_t t0 = bp_now();
    hl_mutex_lock(&g_par_wmu); int lk = par_ga_lock();
    NSSet *live = lk < 0 ? nil : [NSSet setWithArray:par_index_load(g_par_dir).allValues];
    if (live.count) for (NSString *f in [fm contentsOfDirectoryAtPath:g_par_dir error:nil]) {
        if (![f hasPrefix:@"batch-"] || ![f hasSuffix:@".metalarchive"] || [live containsObject:f]) continue;
        NSString *p = [g_par_dir stringByAppendingPathComponent:f]; unsigned long long sz = [fm attributesOfItemAtPath:p error:nil].fileSize;
        if ([fm removeItemAtPath:p error:nil]) { n++; bytes += sz; }
    }
    par_ga_unlock(lk); pthread_mutex_unlock(&g_par_wmu);
    if (n) MLOG("precompile: %lu replaced batch files removed (%.1f MB, %.2f s), %lu still in use", (unsigned long)n, bytes / 1048576.0, (bp_now() - t0) / 1e9, (unsigned long)live.count);
}
// 回 0 = 编完；2 = 收到停，编好的都落盘了；1 = 做不了（原因已进日志）
#define PC_PROBE_ROWS 48
int nvn_pso_precompile(void) {
    if (g_dev || g_warm_started) { MLOG("【红】 precompile: the graphics layer already started in this process"); return 1; }
    if (!getenv("DM_NVN_SHMAP") || !getenv("DM_MSL_DIR") || !pso_user_path()) { MLOG("【红】 precompile: DM_NVN_SHMAP, DM_MSL_DIR and DM_PSO_USER must be set as a run sets them"); return 1; }
    signal(SIGTERM, SIG_IGN);
    dispatch_source_t term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0));
    dispatch_source_set_event_handler(term, ^{ atomic_store(&g_pc_stop, 1); }); dispatch_resume(term);
    setenv("DM_NVN_SH_RELEASE", "1", 1);   // 整张清单几万支着色器：编过的隔一段放掉，内存不跟着清单长
    g_warm_started = 1; g_pb_only = 1; uint64_t t0 = bp_now();
    mtl_init(); shmap_load(); pc_state_begin(); par_open_dir(); pc_speed_up();
    if (!g_par_on || g_par_nowrite) { MLOG("【红】 precompile: the device pipeline archive cannot be written here: nothing to keep the pipelines in"); return 1; }
    NSArray<NSString *> *paths = warm_paths(1); NSSet<NSData *> *marks = nil; long lines = 0, mk = 0;
    NSArray<WarmTask *> *tasks = paths ? warm_front_order(warm_parse_marks(paths, &lines, &marks), marks, &mk) : @[]; long n = (long)tasks.count;
    if (!lines) { MLOG("precompile: the lists hold nothing to build"); pc_state_write("done"); return 0; }   // 记下来，启动器不再请玩家编
    // 深度模式：玩过一局就记着（pc_watch_tick）。没玩过：两种各查清单最前面几十行，哪一种在归档里（随包的或本机的）明显多就是哪一种；分不出就两种都编，进度按两倍算
    int depth = atomic_load(&g_pc_depth), modes = 1;
    if (depth < 0 && g_pc_modes != 2) {
        long k = MIN(n, (long)PC_PROBE_ROWS); uint64_t hit[2];
        for (int m = 0; m < 2; m++) { nvn_be_set_depth_zero(m); uint64_t h0 = atomic_load(&g_par_hits); pc_build(tasks, 0, k, nil); hit[m] = atomic_load(&g_par_hits) - h0; }
        if (hit[0] >= hit[1] + 4) depth = 0; else if (hit[1] >= hit[0] + 4) depth = 1;
        MLOG("precompile: depth mode not recorded yet: the first %ld tasks found %llu (GL) / %llu (near=0) in the archives: %s", k, (unsigned long long)hit[0], (unsigned long long)hit[1], depth < 0 ? "both are built" : depth ? "near=0" : "GL");
    }
    if (depth < 0) modes = 2;
    if (modes != g_pc_modes) g_pc_base = 0;
    long from = MIN(modes == 1 ? g_pc_next : 0, n), skipped = 0; for (long i = 0; i < from; i++) skipped += tasks[(NSUInteger)i]->kind == 1 ? (long)tasks[(NSUInteger)i]->rs.count : 1;
    g_pc_modes = modes; atomic_store(&g_pc_depth, depth); atomic_store(&g_pc_total, lines * modes);
    MLOG("precompile: %ld lines, %ld tasks, %d depth mode(s), %d workers, continuing from %ld, the first %ld tasks were finished before", lines, n, modes, pc_workers(), g_pc_base, from);
    int done = 1;
    for (int m = 0; m < modes && done; m++) {
        nvn_be_set_depth_zero(modes == 2 ? !m : depth); atomic_store(&g_warm_done, skipped);
        __block uint64_t rel = 0;
        done = pc_build(tasks, from, n, ^{
            pc_advance(m * lines + MIN(atomic_load(&g_warm_done), lines - 1), lines * modes); pc_report();
            uint64_t b = (uint64_t)atomic_load(&g_warm_done) / 4096; if (b != rel) { rel = b; sh_release_unused(); } });
    }
    par_seal_all(0);   // 内存批都落盘才算数
    if (done) { pc_clean_batches(); atomic_store(&g_pc_done, lines * modes); }   // 清理算在任务里：清完才报编完，中途被结束下次再来
    pc_report(); pc_state_write(done ? "done" : "paused");
    MLOG("precompile %s: %ld of %ld, %llu compiled, %llu taken from the archive, %llu written, %llu failed to write, %.1f s", done ? "done" : "stopped", atomic_load(&g_pc_done), lines * modes,
         (unsigned long long)atomic_load(&g_par_compiled), (unsigned long long)atomic_load(&g_par_hits), (unsigned long long)atomic_load(&g_par_written), (unsigned long long)atomic_load(&g_par_write_failed), (bp_now() - t0) / 1e9);
    MLOG("precompile: specialized functions %llu from the archive, %llu specialized (%.1f s of worker time); source libraries %llu loaded, %llu kept", (unsigned long long)atomic_load(&g_parf_hit), (unsigned long long)atomic_load(&g_parf_made),
         atomic_load(&g_parf_made_ns) / 1e9, (unsigned long long)atomic_load(&g_parl_hit), (unsigned long long)atomic_load(&g_parl_made));
    return done ? 0 : 2;
}
#else
static void pc_watch_start(void) {}
#endif
// ---- 本机补随包计算管线（12-12，苹果线 (b)）：随包没有本机系统大版本的计算管线归档时，在设备上把出包本该随包的那一份补进本机归档。
//   为什么：Windows / Linux 出包机的 Metal 工具出不了 iOS 27 目标（graphics/tools/direct/cs_pipelines.py TOOL_LEVEL，12-12 Windows 版 Metal Developer Tools 最新 6.2 仍不行），
//   这些包在 iOS 27 设备上 pipelines.ios27/ 不存在（par_bundle_dir 退回 pipelines/，里面是别的大版本、查不中）：每个计算着色器第一次派发都在提交线程现编
//   （par_compute_wait，诊断里一停 5–60 秒），之后才进本机归档。这里不等首遇：首帧过后在后台按出包同一份清单（映射表里阶段为 compute 的键 = cs_pipelines.py compute_keys）
//   逐支编、写进本机归档（同预热的写法：par_write_in_place → 编进一批 → 满批落盘，par_compile_kept），下一次首遇从本机归档取。只等开局一段：开局那一段照旧由预热（种子里的 C 行）在首帧前建，
//   这里一条都不挡首帧。描述同 par_compute_（只设 computeFunction），键同 par_ckey(cs, 0)：与随包那份同键，出包机日后出得了这个目标、随包有了，这里就不再做。
//   一次一支、后台 QoS，游戏自己在编管线（g_par_inflight > 0）时先让；收局（g_par_ending）就停，已写进的留着，下一局按本机归档已有的跳过、接着补。
//   让路与限速（bf_pace）：设备已发热（严重及以上）或这一秒的出帧掉到本局最好那一秒的九成以下，就先不编；至多连让 BF_HOLD_MS，之后放一支过去（一直掉帧的游戏也补得完）。
//   不掉帧时编一支歇两支的时间（占一颗核至多三分之一）
//   采样模拟变体（fc ≠ 0）与张量网络程序不补（出包同样不出：前者首遇按需建，后者从不派发）。DM_BUNDLE_FILL=0 关
static _Atomic int g_bf_state;   // 0 没起 / 1 在跑 / 2 做完 / 3 不用做
static _Atomic uint64_t g_bf_todo, g_bf_compiled, g_bf_hit, g_bf_skip, g_bf_fail, g_bf_yield;
static NSString *par_ckey_pc(NSString *pc) { const char *k = pc.UTF8String; return [@"c" stringByAppendingString:par_hash(k, strlen(k))]; }   // = par_ckey(cs, 0)，cs->key 就是 pc
// 要不要补：归档开着且能写、随包这一系统大版本一支计算管线归档都没有（随包有就照旧用随包，不补）
static int bf_wanted(int par_on, int nowrite, unsigned long bundle_have, const char *env) {
    if (env && !strcmp(env, "0")) return 0;
    return par_on && !nowrite && bundle_have == 0;
}
// 要补的着色器（库名 <16 位键>_b）：映射表里阶段为 compute 的键，减去本机归档已有的；按键排序（每局同一顺序）
static NSArray<NSString *> *bf_todo_of(NSDictionary<NSString *, NSString *> *shmap, NSSet<NSString *> *have) {
    NSMutableArray<NSString *> *o = [NSMutableArray array];
    for (NSString *k in shmap) {
        if (k.length != 16 || ![shmap[k] isEqualToString:@"compute"]) continue;
        NSString *pc = [lib_name_canon(k) stringByAppendingString:@"_b"];
        if (![have containsObject:par_ckey_pc(pc)]) [o addObject:pc];
    }
    [o sortUsingSelector:@selector(compare:)];
    return o;
}
enum { BF_HOLD_MS = 10000, BF_REST = 2, BF_REST_MAX_MS = 1000 };
static _Atomic uint64_t g_bf_held, g_bf_held_ns, g_bf_rest_ns;
typedef struct { uint64_t t, f; double best, cur; } bf_rate;   // 出帧速率：每满一秒算一次
// 纯函数（单测直接判）：记一次（时刻 ns、帧号），返回这一刻算不算吃紧。thermal：0 正常 1 偏热 2 严重 3 危急，-1 不知道
static int bf_tight(bf_rate *r, uint64_t now, uint64_t frame, int thermal) {
    if (!r->t) { r->t = now; r->f = frame; }
    else if (now - r->t >= 1000000000ull) {
        r->cur = (double)(frame - r->f) * 1e9 / (double)(now - r->t); r->t = now; r->f = frame;
        if (r->cur > r->best) r->best = r->cur;
    }
    return thermal >= 2 || (r->best >= 10 && r->cur < r->best * 0.9);   // 还没出过像样的帧率时不判
}
static void bf_pace(bf_rate *r, uint64_t spent) {
    uint64_t t0 = bp_now(), rest = spent * BF_REST; if (rest > BF_REST_MAX_MS * 1000000ull) rest = BF_REST_MAX_MS * 1000000ull;
    while (!atomic_load(&g_par_ending) && !atomic_load(&g_par_closing) && bp_now() - t0 < rest) hl_usleep(5000);
    atomic_fetch_add(&g_bf_rest_ns, bp_now() - t0);
    uint64_t t1 = bp_now(); int held = 0;
    while (!atomic_load(&g_par_ending) && !atomic_load(&g_par_closing) && bp_now() - t1 < BF_HOLD_MS * 1000000ull
           && bf_tight(r, bp_now(), atomic_load(&g_cur_frame), (int)NSProcessInfo.processInfo.thermalState)) { held = 1; hl_usleep(50000); }
    if (held) { atomic_fetch_add(&g_bf_held, 1); atomic_fetch_add(&g_bf_held_ns, bp_now() - t1); }
}
static void bf_run(void) { @autoreleasepool {
    const char *ev = getenv("DM_BUNDLE_FILL");
    hl_mutex_lock(&g_par_mu); unsigned long bh = (unsigned long)g_par_bhave.count; NSSet<NSString *> *have = [g_par_have copy] ?: [NSSet set]; pthread_mutex_unlock(&g_par_mu);
    if (!bf_wanted(g_par_on, g_par_nowrite, bh, ev)) { atomic_store(&g_bf_state, 3); return; }
    NSArray<NSString *> *todo = bf_todo_of(g_shmap ?: @{}, have);
    atomic_store(&g_bf_todo, todo.count);
    if (!todo.count) { atomic_store(&g_bf_state, 2); MLOG("pipeline bundle fill: the package has no compute pipeline archive for this OS (%s), and every compute pipeline is already in this device's archive", g_par_bdir.UTF8String ?: "?"); return; }
    MLOG("pipeline bundle fill: the package has no compute pipeline archive for this OS (%s): %lu compute pipelines to build into this device's archive in the background, one at a time (%lu already there)",
         g_par_bdir.UTF8String ?: "?", (unsigned long)todo.count, (unsigned long)have.count);
    uint64_t t0 = bp_now(); unsigned long i = 0; bf_rate rate = {0};
    for (NSString *pc in todo) {
        if (atomic_load(&g_par_ending) || atomic_load(&g_par_closing)) break;
        while (atomic_load(&g_par_inflight) > 0 && !atomic_load(&g_par_ending) && !atomic_load(&g_par_closing)) { atomic_fetch_add(&g_bf_yield, 1); hl_usleep(20000); }   // 游戏自己在编：先让
        uint64_t tc = bp_now();
        @autoreleasepool {
            NvShader *cs = warm_shader(pc, 5); NSError *e = nil;
            if (!cs || cs->tensor == 1 || !cs->fn) { atomic_fetch_add(&g_bf_skip, 1); }
            else {
                uint64_t c0 = atomic_load(&g_par_compiled);
                par_write_in_place = 2; id ps = par_compute(cs->fn, par_ckey(cs, 0), &e); par_write_in_place = 0;   // 2 = 补编的（写法同预热，各线程各装各的批，不排在预热后面）
                if (!ps) { if (atomic_fetch_add(&g_bf_fail, 1) < 4) MLOG("【黄】 pipeline bundle fill: compute pipeline %s failed: %s", pc.UTF8String, e.localizedDescription.UTF8String ?: "?"); }
                else atomic_fetch_add(atomic_load(&g_par_compiled) > c0 ? &g_bf_compiled : &g_bf_hit, 1);
            }
        }
        bf_pace(&rate, bp_now() - tc);
        if (!(++i % 64)) { sh_release_unused(); MLOG("pipeline bundle fill: %lu of %lu done (%llu compiled), %.1f s", i, (unsigned long)todo.count, (unsigned long long)atomic_load(&g_bf_compiled), (bp_now() - t0) / 1e9); }
    }
    sh_release_unused();
    par_seal_all(0);   // 内存批落盘才算补完（之后 App 被杀，下一局照样命中）
    MLOG("pipeline bundle fill %s: %lu of %lu compute pipelines, %llu compiled, %llu were already compiled in this run, %llu skipped (not loadable / tensor network), %llu failed, gave way to the game's own compiles %llu times, held back %llu times for heat or a low frame rate (%.1f s), rested %.1f s, %.1f s in all",
         atomic_load(&g_par_ending) || atomic_load(&g_par_closing) ? "stopped at the run's end" : "done", i, (unsigned long)todo.count, (unsigned long long)atomic_load(&g_bf_compiled), (unsigned long long)atomic_load(&g_bf_hit),
         (unsigned long long)atomic_load(&g_bf_skip), (unsigned long long)atomic_load(&g_bf_fail), (unsigned long long)atomic_load(&g_bf_yield),
         (unsigned long long)atomic_load(&g_bf_held), atomic_load(&g_bf_held_ns) / 1e9, atomic_load(&g_bf_rest_ns) / 1e9, (bp_now() - t0) / 1e9);
    atomic_store(&g_bf_state, 2);
} }
// 开局预热做完（warm_finish）或没有预热清单（warm_start）时调：首帧之后才开工
static void bf_start(void) {
    if (atomic_exchange(&g_bf_state, 1)) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{
        while (!atomic_load(&g_cur_frame) && !atomic_load(&g_par_closing)) hl_usleep(100000);
        par_open_dir(); bf_run();
    });
}
