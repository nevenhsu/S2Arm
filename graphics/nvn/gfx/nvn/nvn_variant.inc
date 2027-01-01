// Which function of a shader a pipeline runs: the specializations and retranslated variants (blending in the shader, output types, alpha test, sampler emulation, padded vertex outputs,
//   read marks off), and pso_desc, which puts them in a pipeline descriptor. Order of precedence: fs_variant. The variant bits of a pipeline key: FC_SE / FC_PM (nvn_red.h).
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// main0 specialized with the programmable-blend switches on, together with the constants pso_desc would otherwise set (alpha test / multisampling off, output types on a fout_fc library).
//   mode: the NVN advanced mode — the variant's main0 (advb_build), whose constants are set only where it declares them
// #1369：可编程混合的混合状态也是函数常量（gal_colorround.h GAL_PBST_FC0）。值 = 方程 | 源系数 << 8 | 目标系数 << 16 | 高位 << 24，与 27 号槽 f[n] 同编码（pso_pb_note）。
//   原先片元每个像素从 27 号槽读状态、走通用 switch 求值：全屏后处理遍一写 3 个附件，同样的活 GPU 时间是固定混合的 3–5 倍（暗黑 2，0.6.10 → 0.6.13 渲染遍 9.26 → 10.72 ms，
//   关掉可编程混合回到 9.08 ms），GPU 变重又把 CPU 推上性能核。状态本来就在管线键里：特化时定下，编译器把求值折成定式，只有混合常量色仍从 27 号槽读
static uint32_t pb_st_rgb(const blend_st *b) { return (uint32_t)b->eq_rgb | (uint32_t)b->src_rgb << 8 | (uint32_t)b->dst_rgb << 16 | (uint32_t)b->adv_mode << 24; }
static uint32_t pb_st_a(const blend_st *b) { return (uint32_t)b->eq_a | (uint32_t)b->src_a << 8 | (uint32_t)b->dst_a << 16 | (uint32_t)(b->adv_premul | (uint32_t)b->adv_overlap << 1) << 24; }
// 一次特化的身份（fs_pb_fn 建、fs_pb_peek 查）：定长结构按字节比，挂在片元着色器的小表 fs->pb_specs 上（一个着色器通常一两种混合组合）。
//   fs_pb_peek 每次绘制都走：只能零分配。15df7192e 用字符串键（每次绘制 stringWithFormat + appendFormat + 字典查）：同场景 CPU 0.15 → 0.34 W、性能核 0.07 → 0.53 核（iPhone 实机，暗黑 2）
typedef struct { uint32_t pb, need, mode; int32_t at, msoff; uint32_t st[8][2]; uint32_t nd; } pb_spec_key;
@interface NvPbSpec : NSObject { @public pb_spec_key k; id<MTLFunction> fn; int failed; } @end
@implementation NvPbSpec @end
// 片元写深度 / 模板、这一遍没有那种附件（12-05，Dsh.cs ND_DECL）：S2A_ND 位 0 = 没有深度附件、位 1 = 没有模板附件；不写的着色器（nd_fc = 0）恒 0，不多出特化
static uint32_t pso_nd_bits(const NvShader *fs, const pso_key *k) { return fs && fs->nd_fc ? (k->dfmt ? 0u : 1u) | (k->sfmt ? 0u : 2u) : 0u; }
// main0 of a fragment shader whose only writes are the host's pool-table hints runs its depth test early (Dsh.cs EarlyHint), so the hidden-surface removal those writes would turn off
//   stays. Depth is then written before the shader decides coverage: a pipeline whose coverage it decides (alpha test, full sample mask, alpha to coverage) takes the entry without it
static int fs_late(const NvShader *fs, const pso_key *k) { return fs && fs->at_late && (k->at || k->msoff || k->a2c); }
static void fs_pb_key(pb_spec_key *o, const pso_key *k, uint32_t pb, uint32_t need, uint32_t mode, int at, int msoff, uint32_t nd) {
    memset(o, 0, sizeof *o); o->pb = pb; o->need = need & 0xffffffu; o->mode = mode; o->at = at; o->msoff = (msoff != 0) | (k->a2c != 0) << 1; o->nd = nd;
    for (int i = 0; i < 8; i++) if (pb >> i & 1) { o->st[i][0] = pb_st_rgb(&k->blend[i]); o->st[i][1] = pb_st_a(&k->blend[i]); }
}
static NvPbSpec *fs_pb_find(NvShader *fs, const pb_spec_key *key) {   // 调用方持 g_atfn_lock
    for (NvPbSpec *e in fs->pb_specs) if (!memcmp(&e->k, key, sizeof *key)) return e;
    return nil;
}
static char k_pm_off_fn;
static os_unfair_lock g_pm_fn_lock = OS_UNFAIR_LOCK_INIT;
static id<MTLFunction> pool_mark_off_fn(id<MTLFunction> f) {
    if (!f) return nil;
    hl_unfair_lock(&g_pm_fn_lock);
    id cached = objc_getAssociatedObject(f, &k_pm_off_fn);
    os_unfair_lock_unlock(&g_pm_fn_lock);
    if (cached) return cached == [NSNull null] ? nil : cached;
    NvFnSpec *r = objc_getAssociatedObject(f, &k_fn_spec);
    if (!r || !r->lib || !r->name) {
        hl_unfair_lock(&g_pm_fn_lock); objc_setAssociatedObject(f, &k_pm_off_fn, [NSNull null], OBJC_ASSOCIATION_RETAIN_NONATOMIC); os_unfair_lock_unlock(&g_pm_fn_lock);
        return nil;
    }
    id<MTLFunction> base = [r->lib newFunctionWithName:r->name];
    if (!base || !fc_has_index(base.functionConstantsDictionary, POOL_MARK_FC)) {
        hl_unfair_lock(&g_pm_fn_lock); objc_setAssociatedObject(f, &k_pm_off_fn, [NSNull null], OBJC_ASSOCIATION_RETAIN_NONATOMIC); os_unfair_lock_unlock(&g_pm_fn_lock);
        return nil;
    }
    MTLFunctionConstantValues *cv = r->cv ? [r->cv copy] : [MTLFunctionConstantValues new];
    BOOL yes = YES; [cv setConstantValue:&yes type:MTLDataTypeBool atIndex:POOL_MARK_FC];
    NSError *e = nil;
    id<MTLFunction> g = fn_spec_k(r->lib, r->name, cv, r->key ? [r->key stringByAppendingString:@"|pm"] : nil, &e);
    hl_unfair_lock(&g_pm_fn_lock);
    id prev = objc_getAssociatedObject(f, &k_pm_off_fn);
    if (!prev) objc_setAssociatedObject(f, &k_pm_off_fn, g ? (id)g : (id)[NSNull null], OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    else g = prev == [NSNull null] ? nil : prev;
    os_unfair_lock_unlock(&g_pm_fn_lock);
    return g;
}
// The pool-mark part of fc: f with the read marks off when fc asks for it and its shader has the constant, else f itself (also when the specialization failed: marks on is always right)
static id<MTLFunction> fc_pm_fn(const NvShader *sh, id<MTLFunction> f, int fc) {
    id<MTLFunction> g = f && sh && sh->pm_fc && FC_PM(fc) ? pool_mark_off_fn(f) : nil;
    return g ? g : f;
}
// The pool-mark part a draw / dispatch of these shaders asks for now (nil = no such stage)
static int fc_pm_now(const NvShader *a, const NvShader *b, const NvShader *c) {
    return ((a && a->pm_fc) || (b && b->pm_fc) || (c && c->pm_fc)) && pool_mark_off() ? PSO_FC_PM_OFF : 0;
}
static int fc_mask(void) { return se_mask() | (pool_mark_skip_on() ? PSO_FC_PM_OFF : 0); }   // the parts this device runs: recorded pipelines keep only these
static const char *fc_suffix(int fc) { return FC_PM(fc) ? " (pool-mark-off variant)" : FC_SE(fc) ? " (sampler-emulation variant)" : ""; }
static NSString *fc_note(const NvShader *sh, int fc) { return FC_SE(fc) ? [@"sampler-emulation variant of " stringByAppendingString:sh->mslnote ?: @"?"] : sh->mslnote; }
static id<MTLFunction> fs_pb_fn(NvShader *fs, const pso_key *k, int at, int msoff, uint32_t need, uint32_t pb, uint32_t mode) {
    id<MTLLibrary> lib = fs->has_atms ? fs->at_lib : fs->plib;
    int late = fs_late(fs, k);
    NSString *name = fs->has_atms ? (late ? fs->at_late : fs->at_main) : fs->fn.name;
    NSDictionary *afc = nil;
    if (mode && advb_state(fs, mode, &lib, &afc) == ADVB_READY) name = late && [lib.functionNames containsObject:@"main0_late"] ? @"main0_late" : @"main0"; else mode = 0;
    if (!lib || !name) return nil;
    uint32_t nd = pso_nd_bits(fs, k);
    pb_spec_key key; fs_pb_key(&key, k, pb, need, mode, at, msoff, nd);
    hl_unfair_lock(&g_atfn_lock); NvPbSpec *got = fs_pb_find(fs, &key); id<MTLFunction> f = got ? got->fn : nil; int failed = got && got->failed; os_unfair_lock_unlock(&g_atfn_lock);
    if (got) return failed ? nil : f;
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new]; bool on = true;
    if (!mode) set_native_lod(fs, cv);   // 高级混合用另编的库，仍走表
    uint8_t stav = mode ? pb_st_avail(afc) : fs->pb_stav;   // 只设库里声明了的（旧库没有，照旧读 27 号槽）
    for (int i = 0; i < 8; i++) if (pb >> i & 1) {
        [cv setConstantValue:&on type:MTLDataTypeBool withName:[NSString stringWithFormat:@"s2a_pb%d_c", i]];
        if (stav >> i & 1) { uint32_t r = pb_st_rgb(&k->blend[i]), a = pb_st_a(&k->blend[i]);
            [cv setConstantValue:&r type:MTLDataTypeUInt atIndex:GAL_PBST_FC0 + 2 * i]; [cv setConstantValue:&a type:MTLDataTypeUInt atIndex:GAL_PBST_FC0 + 2 * i + 1]; }
    }
    int has_at = mode ? afc[@"S2A_AT"] != nil : fs->has_atms, has_fu = mode ? afc[@"S2A_FU"] != nil : fs->fout_fc;
    if (has_at && at) { int32_t a = at; [cv setConstantValue:&a type:MTLDataTypeInt withName:@"S2A_AT"]; }
    if (has_at && msoff) { bool b = true; [cv setConstantValue:&b type:MTLDataTypeBool withName:@"S2A_MSOFF"]; }
    if (need && has_fu) { uint32_t fu = need & 0xff, fsg = need >> 8; [cv setConstantValue:&fu type:MTLDataTypeUInt withName:@"S2A_FU"]; [cv setConstantValue:&fsg type:MTLDataTypeUInt withName:@"S2A_FS"]; }
    if (nd && (mode ? fc_has_index(afc, 104) : fs->nd_fc)) [cv setConstantValue:&nd type:MTLDataTypeUInt atIndex:104];   // S2A_ND（Dsh.cs ND_DECL），按编号设
    NSString *ck = [NSString stringWithFormat:@"pb%@|%d%d%d%d", par_hash(&key, sizeof key), fs->native_lb, stav, has_at, has_fu];
    NSError *e = nil; f = fn_spec_k(lib, name, cv, fn_key(fs->key, name, ck), &e);
    if (!f) { MLOG("【红】 fragment shader %s: specializing programmable blending for targets %#x failed (%s): its pipelines keep Metal's blender", fs->key, pb, e.localizedDescription.UTF8String); fs->pb_bad = 1; }
    NvPbSpec *ne = [NvPbSpec new]; ne->k = key; ne->fn = f; ne->failed = !f;
    hl_unfair_lock(&g_atfn_lock); if (!fs_pb_find(fs, &key)) { if (!fs->pb_specs) fs->pb_specs = [NSMutableArray array]; [fs->pb_specs addObject:ne]; } os_unfair_lock_unlock(&g_atfn_lock);
    return f;
}
// What fs_pb_fn knows about one specialization without making it: 1 = made, 0 = failed (or nothing to specialize), −1 = not made yet. The draw path asks this and never
//   specializes itself: newFunctionWithName:constantValues: is a full compile of main0, which the submit thread used to wait for at every first use of a fragment shader and blend
//   state (11-29 0400486024DEC000 walking into new ground on a Mac: the submit thread waited in it 101 of 1,308 samples, frames up to 431 ms). pso_desc makes it where the pipeline
//   is built (pso_pend_kick: off the submit thread), before that pipeline can be returned
static int fs_pb_peek(NvShader *fs, const pso_key *k, int at, int msoff, uint32_t need, uint32_t pb, uint32_t mode) {
    int adv = mode && advb_state(fs, mode, NULL, NULL) == ADVB_READY;
    if (!adv && !((fs->has_atms ? fs->at_lib : fs->plib) && (fs->has_atms ? fs->at_main : fs->fn.name))) return 0;
    pb_spec_key key; fs_pb_key(&key, k, pb, need, adv ? mode : 0, at, msoff, pso_nd_bits(fs, k));   // 同 fs_pb_fn 的键
    hl_unfair_lock(&g_atfn_lock); NvPbSpec *e = fs_pb_find(fs, &key); int r = !e ? -1 : e->failed ? 0 : 1; os_unfair_lock_unlock(&g_atfn_lock);
    return r;
}
// The fragment output interface beyond main0: integer outputs, and PSO_FOUT_DUAL when attachment 0 blends with the second source and Metal's blender does it (blended in the shader,
//   the second source is output 1 read there: no dual-source entry)
static uint32_t pso_fout_need(const pso_key *k, NvShader *fs, int merged) {
    return pso_int_need(k, fs, merged) | (pso_dual_source(k, merged) && !(pso_pb_eff(k, fs, merged, 0) & 1) ? PSO_FOUT_DUAL : 0);
}
// Compute beside the selected key, then cache beside each draw path's cur_ps.
// lmap maps physical attachments to logical shader outputs; the shader's RTZ
// calls affect only float4 source-0 outputs, including typed mixed-output entries.
// Bits 0..7: non-blended FP16 targets needing RTZ quantization (s2a_half_rtz).
// Bits 8..15: floating-point targets blended with SRC_ALPHA as src_rgb (Maxwell ROP treats 0 * NaN/Inf as 0,
//   whereas Metal's hardware blender propagates IEEE-754 0 * NaN = NaN into the framebuffer, #674).
static uint16_t pso_color_round_mask(const pso_key *k, NvShader *fs, int merged) {
    if (!fs) return 0;
    uint16_t mask = 0;
    for (int i = 0; i < 8; i++) {
        int l = merged ? k->lmap[i] : i;
        if (l > 7 || (fs->rf.color_known && !(fs->rf.color_mask >> l & 1)) ||
            !((k->chmask >> (4 * l)) & 15u)) continue;
        MTLPixelFormat f = (MTLPixelFormat)k->cfmt[i];
        int is_half = (f == MTLPixelFormatR16Float || f == MTLPixelFormatRG16Float || f == MTLPixelFormatRGBA16Float);
        int is_flt  = is_half || f == MTLPixelFormatRG11B10Float || f == MTLPixelFormatR32Float || f == MTLPixelFormatRG32Float || f == MTLPixelFormatRGBA32Float;
        if (!(k->blend_en >> l & 1)) {
            if (!k->a2c && is_half) mask |= (uint16_t)(1u << l);
        } else if (is_flt && k->blend[l].src_rgb == NVN_BLEND_FUNC_SRC_ALPHA) {
            mask |= (uint16_t)(256u << l);
        }
    }
    return mask;
}
// S2Arm: the fragment shader's typed-output entry point for this need mask: cached, else loaded from the fallback directory's <key>_t<u>_<s>.metal that an earlier pso_fout_variant wrote (this run or
// an earlier one: the background prewarm of a recorded pipeline has no guest program to translate from, but the variant is on disk). nil when there is none. Pipelines are built on several threads
static pthread_mutex_t g_fnt_mu = PTHREAD_MUTEX_INITIALIZER;
static id<MTLFunction> fs_atms_fn(NvShader *fs, int u, int at, int msoff, int late, uint32_t need, uint32_t nd);
static id<MTLFunction> fs_typed_fn(NvShader *fs, uint32_t need) {
    // #427: a library whose main0 takes its output types as function constants (Dsh.cs FsFout) is only specialized: no entry from the package's _ft, no source compile on the device
    if (fs->fout_fc) return fs_atms_fn(fs, 0, 0, 0, 0, need, 0);
    // 读包、特化、现编都在锁外（同 fs_atms_fn）：g_fnt_mu 是全局的，持着它等编译服务会把要别的着色器的提交线程一起卡住（D-MRKW 12-28，bf_fn 同类）；
    //   同时首遇同一个变体各建一份，先放回的算数
    hl_mutex_lock(&g_fnt_mu);
    id f = fs->fn_t[@(need)]; const int load = !f && !fs->ft_tried; id<MTLLibrary> lib = fs->ft_lib;
    pthread_mutex_unlock(&g_fnt_mu);
    if (f) return f == NSNull.null ? nil : f;
    // the library first: the package compiles the variants its pipeline seeds need into <key>_ft (dmsh_build.py ft_finish), so a new chain does not turn them into first-use builds
    if (load) { char nm[32]; snprintf(nm, sizeof nm, "%.16s_ft", fs->key); lib = lib_from_pack(nm, NULL); }
    f = lib_entry(lib, [NSString stringWithFormat:@"main0_t%x_%x", need & 0xff, need >> 8]);
    const char *fb = getenv("DM_MSL_FALLBACK");
    if (!f && fb && *fb && dm_shader_fout_fresh(fs->key, need & 0xff, need >> 8)) {   // a variant from another translation chain or older than its source is not loaded (its bindings may not match fs->rf)
        char p[1200]; snprintf(p, sizeof p, "%s/%.16s_t%x_%x.metal", fb, fs->key, need & 0xff, need >> 8);
        NSError *e = nil; NSString *src = [NSString stringWithContentsOfFile:@(p) encoding:NSUTF8StringEncoding error:nil];
        if (src) {
            id<MTLLibrary> slib = s2a_src_lib(g_dev, src, dm_msl_opts(), &e);
            f = slib ? fn_spec(slib, @"main0_t", [MTLFunctionConstantValues new], &e) : nil;
            if (!f) { MLOG("【红】 fragment shader %s: typed-output variant %#x failed to build: %s", fs->key, need, e.localizedDescription.UTF8String); f = NSNull.null; }
        }
    }
    hl_mutex_lock(&g_fnt_mu);
    if (load && !fs->ft_tried) { fs->ft_tried = 1; fs->ft_lib = lib; }
    id have = fs->fn_t[@(need)];
    if (have) f = have;   // 别的线程先放回了
    else if (f) { if (!fs->fn_t) fs->fn_t = [NSMutableDictionary dictionary]; fs->fn_t[@(need)] = f; }
    pthread_mutex_unlock(&g_fnt_mu);
    return f == NSNull.null ? nil : f;
}
// S2Arm (#800): the shader's sampler-emulation variant <key>_se (nvn_red.h SE_RD), run by a draw / dispatch that binds a min / max sampler on a GPU without the native reduction or
//   (11-01, gap family 31, every GPU) a sampler with a border colour Metal does not have (its log lines keep the name 归约变体: the census reads them). Not in the
//   package's library (10-29 night: Animal Crossing to its MARK and Mario Kart 8 Deluxe bind such a sampler with 0 shaders, while the whole static set made Animal Crossing's library
//   75 % larger): made on this device at the shader's first such use (se_want): S2A.Dsh writes <key>_se.metal into the fallback directory (dm_shader_se; a file a run before made
//   is loaded as it is) and it is compiled there, in the background (se_kick): until it is ready the shader's draws keep main0 (averaged, the stand-in), from the next draw after it
//   they run the variant. S2A_SE_SYNC=1 makes it on the submit thread instead, so its first draw already runs it. One line per shader when it is ready or failed, with the time
//   (se_done: "[s2a] 归约变体：程序号 … 着色器 … 后台编完成 x ms", the census reads it). The variant takes the argument buffer as main0 does (the same translation): checked once
//   (arg_len). The LOD bias is in main0 itself (lb_fill). Pipelines are built on several threads: se_st is read and written atomically, se_main is set before se_st turns SE_READY
enum { SE_VERSION = 4 };   // = S2A.Dsh RED_BEGIN (4: folded linear textures, s2a_fx, 11-03; 3: S2ASe entries, custom border colours, every filter combination reduced; 11-01)
enum { SE_NONE, SE_BUSY, SE_READY, SE_FAIL };   // NvShader.se_st: not asked yet / being made / se_main is the variant / none (its draws keep main0)
static _Atomic uint64_t g_se_made, g_se_failed;   // shaders whose variant this run made and loaded / could not
// D-92BW 收局汇总（dsh_miss.inc dsh_summary）：[0] 预热后放掉的着色器 [1] 之后补回 [2] 补回合计 ns [3] 最长一次 ns [4] 补回失败 [5] 此刻库切片在宿主高位区的在用字节
void mtl_libact_stats(uint64_t out[6]) { out[0] = atomic_load(&g_rel_n); out[1] = atomic_load(&g_hyd_n); out[2] = atomic_load(&g_hyd_ns); out[3] = atomic_load(&g_hyd_max_ns); out[4] = atomic_load(&g_hyd_fail); out[5] = atomic_load(&g_lp_hi_live); }
void mtl_se_stats(uint64_t out[2]) { out[0] = atomic_load(&g_se_made); out[1] = atomic_load(&g_se_failed); }   // the run's summary line (dsh_miss.inc dsh_summary)
static int prog_stage_of(const prog_t *p, const char *key, uint8_t md[8]);
static id<MTLFunction> se_warm(NvShader *sh, int fc);
static id<MTLFunction> se_fn(NvShader *sh, int fc) {   // the variant's main0 once it is ready, else nil (never compiles: any thread)
    return sh && (fc & SE_RD) && __atomic_load_n(&sh->se_st, __ATOMIC_ACQUIRE) == SE_READY ? sh->se_main : nil;
}
// Make the variant and load it (the caller claimed the shader: se_st SE_BUSY): the fallback directory's <key>_se.metal when it is this chain's and not older than its source
//   (dm_shader_se_fresh), else S2A.Dsh writes it from the guest code / control (code 0: none to make it from). → its main0, nil with why
// The fallback directory's <key>_se.metal is of this host's format version (an older host's is made again at the first use, which has the guest code: se_build)
static int se_file_current(const char *key) {
    const char *fb = getenv("DM_MSL_FALLBACK"); if (!fb || !*fb) return 0;
    char p[1200], l[64] = ""; snprintf(p, sizeof p, "%s/%.16s_se.metal", fb, key); FILE *f = fopen(p, "r"); if (!f) return 0;
    char want[48]; snprintf(want, sizeof want, "// s2a:samp-emu %d ", SE_VERSION); int ok = fgets(l, sizeof l, f) && !strncmp(l, want, strlen(want)); fclose(f); return ok;
}
static int se_lib_fold(id<MTLLibrary> lib) { return [lib.functionNames containsObject:@"s2a_se_fold"]; }   // the variant reads folded textures (S2A.Dsh RedHelp's marker kernel; format 4 on)
static id<MTLFunction> se_build(NvShader *sh, const uint8_t md[8], uint64_t code, const void *ctl, char *why, size_t n) {
    const char *fb = getenv("DM_MSL_FALLBACK");
    if (!fb || !*fb) { snprintf(why, n, "DM_MSL_FALLBACK is not set"); return nil; }
    if (!dm_shader_se_fresh(sh->key)) {
        char path[1200]; int rc;
        // 游戏已收回控制段：本机同链源码，或包里的客体输入（库容器种类 56，dm_shader_se_cached；同顶点补齐 vp_build）
        if (!code) { rc = dm_shader_se_cached(md, sh->stage == 5 ? 2 : 1, path, sizeof path);
            if (rc == 1) { snprintf(why, n, "the game no longer holds its control section, and neither the package (guest input, kind 56) nor this device has a translation of it"); return nil; } }
        else rc = dm_shader_se(md, code, ctl, path, sizeof path);
        if (rc) { snprintf(why, n, "%s", rc == 3 ? "main0 samples through no sampler member the variant rewrites" : "the device could not make it"); return nil; }
    }
    char p[1200]; snprintf(p, sizeof p, "%s/%.16s_se.metal", fb, sh->key);
    NSString *src = [NSString stringWithContentsOfFile:@(p) encoding:NSUTF8StringEncoding error:nil], *ver = [NSString stringWithFormat:@"// s2a:samp-emu %d ", SE_VERSION];
    // A variant an older host made (another format version, still fresh by its source): made again from the guest code when there is some (version 4 added folded textures, 11-03)
    if (src && ![src hasPrefix:ver] && code && !dm_shader_se(md, code, ctl, p, sizeof p)) { snprintf(p, sizeof p, "%s/%.16s_se.metal", fb, sh->key); src = [NSString stringWithContentsOfFile:@(p) encoding:NSUTF8StringEncoding error:nil]; }
    if (!src || ![src hasPrefix:ver]) { snprintf(why, n, "%s %s", p, src ? "is of another format" : "is unreadable"); return nil; }
    NSError *e = nil; id<MTLLibrary> lib = s2a_src_lib(g_dev, src, dm_msl_opts(), &e);
    if (!lib) { snprintf(why, n, "failed to build: %s", e.localizedDescription.UTF8String); return nil; }
    id<MTLFunction> f = lib_entry(lib, @"main0");
    NSUInteger al = fn_arg_len(f, sh);
    if (!f || al != sh->arg_len) { snprintf(why, n, "%s", f ? "it takes another argument buffer than the library's main0" : "it has no main0"); return nil; }
    sh->se_fold = se_lib_fold(lib);
    return f;
}
// The variant the package precompiled (library container kind LP_K_SE, <key>_se.metallib, entry main0, or s<key>_main0 in a batched one; the package builds it for the keys whose pipelines a census run recorded
//   with the SE_RD bit: pso_user.tsv C lines' fc, R lines' pso_key.fc): loaded at once, so its first draw already runs it. nil: not in the package (made on the device, se_build)
// 12-10 起（S2A.Dsh FsSe）：main0 自带采样模拟、由函数常量 S2A_SE（SE_FC）开关 —— 变体就是 main0 特化 S2A_SE = true（同步特化编译，首遇耗时见归约变体那行的 ms）。
//   没有这个常量的（此前出的包、本机兜底目录里旧翻译）照旧找包里的 _se 库
static id<MTLFunction> se_spec(NvShader *sh) {
    id<MTLLibrary> lib = sh->se_lib; NSString *nm = sh->se_name; if (!lib || !nm) return nil;
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new]; bool on = true; [cv setConstantValue:&on type:MTLDataTypeBool atIndex:SE_FC];
    set_native_lod(sh, cv);
    NSError *e = nil; id<MTLFunction> f = fn_spec_k(lib, nm, cv, fn_key(sh->key, nm, sh->native_lb ? @"se|lb" : @"se"), &e);
    NSUInteger al = fn_arg_len(f, sh);
    if (!f || al != sh->arg_len) { MLOG("【红】 shader %s: specializing main0's sampler emulation (S2A_SE) %s", sh->key, f ? "gave another argument buffer than main0" : e.localizedDescription.UTF8String); return nil; }
    sh->se_fold = se_lib_fold(lib);
    return f;
}
static id<MTLFunction> se_packed(NvShader *sh) {
    if (sh->se_fc) return se_spec(sh);
    char nm[32]; snprintf(nm, sizeof nm, "%.16s_se", sh->key);
    if (!lp_pack_get()) return nil;
    NSError *e = nil; id<MTLLibrary> lib = lib_from_pack(nm, &e); if (!lib) return nil;
    // a batched variant library (11-20: the package compiles the variants in batches, S2A.Dsh Build.SeFinish): its functions are s<key>_main0 / s<key>_main0_fold (the folded-texture marker s2a_se_fold, renamed so a batch has one per key)
    NSString *pre = [NSString stringWithFormat:@"s%.16s_", sh->key];
    BOOL batched = [lib.functionNames containsObject:[pre stringByAppendingString:@"main0"]];
    id<MTLFunction> f = lib_entry(lib, batched ? [pre stringByAppendingString:@"main0"] : @"main0");
    NSUInteger al = fn_arg_len(f, sh);
    if (!f || al != sh->arg_len) { MLOG("【红】 packaged sampler-emulation variant %s %s: made on the device instead", nm, f ? "takes another argument buffer than the library's main0" : "has no main0"); return nil; }
    sh->se_fold = batched ? [lib.functionNames containsObject:[pre stringByAppendingString:@"main0_fold"]] : se_lib_fold(lib);
    return f;
}
// The variant is there (f) or not (why): published to the draws (se_st), counted, one line (t0: when its first use asked for it; how: 包内 / 后台编 / 同步现编)
// 审计 #1534 P1-96：读折行贴图的绘制等变体时用（se_fold_wait）。变体的状态离开 SE_BUSY 时广播：se_done、预热放弃（se_warm 退回 SE_NONE）
static pthread_mutex_t g_se_mu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_se_cv = PTHREAD_COND_INITIALIZER;
static void se_signal(void) { hl_mutex_lock(&g_se_mu); pthread_cond_broadcast(&g_se_cv); pthread_mutex_unlock(&g_se_mu); }
static void se_done(NvShader *sh, id<MTLFunction> f, const char *why, uint64_t t0, const char *how) {
    if (f) sh->se_main = f;
    __atomic_store_n(&sh->se_st, f ? SE_READY : SE_FAIL, __ATOMIC_RELEASE); se_signal();
    atomic_fetch_add(f ? &g_se_made : &g_se_failed, 1);
    fprintf(stderr, "[s2a] 归约变体：程序号 %s 着色器 %.16s %s%s %.1f ms%s%s\n", s2a_nvn_game_id(), sh->key, how, f ? "完成" : "失败", (bp_now() - t0) / 1e6, f ? "" : "：", f ? "" : why);
    if (!f) MLOG("【红】 shader %s binds a sampler this GPU cannot do natively (min / max without native reduction, or a custom border colour), but it has no emulation variant: %s; its draws keep main0 (averaged / nearest standard border colour)", sh->key, why);
}
static int se_sync(void) {   // S2A_SE_SYNC=1: the variant is made on the submit thread at its first use (se_want)
    static int v; static dispatch_once_t once;
    dispatch_once(&once, ^{ const char *e = getenv("S2A_SE_SYNC"); v = e && !strcmp(e, "1"); if (v) MLOG("S2A_SE_SYNC=1: sampler reduction variants are made on the submit thread at their first use"); });
    return v;
}
// Ask for the variant at the shader's first use that needs it (se_want, submit thread; the caller claimed the shader). The guest code / control come from program p as for
//   pso_fout_variant: the control section is only valid during SetShaders, so its key is recomputed (prog_stage_of); for the background both are copied here first (dm_shader_snap)
static dispatch_queue_t se_queue(void) {   // the background queue of se_kick (a function so t_nvn_red can hold it: dispatch_suspend until its first draw is read back)
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("dm.nvn.se", s2a_qos_queue_attr(DISPATCH_QUEUE_SERIAL, S2A_QOS_SHADER_VARIANT)); });
    return q;
}
static void se_kick(const prog_t *p, NvShader *sh, int sync) {   // sync: made here on the submit thread (S2A_SE_SYNC=1, or a draw reading a folded texture: se_want)
    uint8_t md[8] = {0}; int at = p ? prog_stage_of(p, sh->key, md) : -1; uint64_t t0 = bp_now();
    if (sync || se_sync()) { char why[300] = ""; id<MTLFunction> f = se_build(sh, md, at < 0 ? 0 : p->sd[at].data, at < 0 ? NULL : p->sd[at].control, why, sizeof why); se_done(sh, f, why, t0, "同步现编"); return; }
    uint64_t code = 0; const void *ctl = NULL; void *snap = at < 0 ? NULL : dm_shader_snap(p->sd[at].data, p->sd[at].control, &code, &ctl); uint64_t key; memcpy(&key, md, 8);
    fprintf(stderr, "[s2a] 归约变体：程序号 %s 着色器 %.16s 首遇，后台编，编好前这支照常用 main0 画（取平均）\n", s2a_nvn_game_id(), sh->key);
    FIRST_PEND_IN(); dispatch_async(se_queue(), ^{ @autoreleasepool { FIRST_PEND_SCOPE;
        if (dm_gfx_session_stopping()) { free(snap); return; }
        uint8_t m[8]; memcpy(m, &key, 8); char why[300] = "";
        id<MTLFunction> f = se_build(sh, m, code, ctl, why, sizeof why); free(snap);
        se_done(sh, f, why, t0, "后台编");
    } });
}
// v0.4.1 重译抢跑（#065090）：出包库里旧翻译器出的计算着色器（pkg_oldx），管线编满 5 秒还没完时，pso_archive.h par_compute_wait 在后台调这里：
//   按本机翻译器重出源码（dm_shader_retrans，带大计算核拆分），核对能原样顶替，编出管线。做不了 / 不必要 → nil（原管线照等）。
//   顶替的条件：新 MSL 的摘要不等于出包函数名里的摘要（相等 = 内容没变，重编也一样慢）；宿主读的反射字段（rt_same_keys）与出包 json 相同；参数缓冲长度相同（同 se_build）。
//   赢了就留 <键>.retrans 标记，下一局 shader_build 直接载本机这份
static const char *const rt_same_keys[] = {"stage", "entry", "bindings", "threadgroup_size", "c1", "cbuf_use", "spill", "spill_slot", "s2a_push", "tex_scales",
    "resolution_scale_abi", "resolution_scale_exact", "scale_exact", "tensor_mma_count", "drv_reads", "drv_unfillable"};
static id<MTLComputePipelineState> cps_retrans(NvShader *cs, const uint8_t md[8], uint64_t code, const void *ctl) {
    const char *fb = getenv("DM_MSL_FALLBACK"); NSString *pc = @(cs->key); uint64_t t0 = bp_now(); char why[200] = "";
    id<MTLComputePipelineState> ps = nil;
    do {
        if (!fb || !*fb) { snprintf(why, sizeof why, "DM_MSL_FALLBACK is not set"); break; }
        if (dm_shader_retrans(md, code, ctl)) { snprintf(why, sizeof why, "the device could not translate it"); break; }
        NSString *src = [NSString stringWithContentsOfFile:[NSString stringWithFormat:@"%s/%@.metal", fb, pc] encoding:NSUTF8StringEncoding error:nil];
        NSData *fj = [NSData dataWithContentsOfFile:[NSString stringWithFormat:@"%s/%@.json", fb, pc]], *pj = json_from_pack(cs->key);
        NSDictionary *nj = fj ? [NSJSONSerialization JSONObjectWithData:fj options:0 error:nil] : nil, *oj = pj ? [NSJSONSerialization JSONObjectWithData:pj options:0 error:nil] : nil;
        if (!src || ![nj isKindOfClass:[NSDictionary class]] || ![oj isKindOfClass:[NSDictionary class]]) { snprintf(why, sizeof why, "its source or reflection is unreadable"); break; }
        const char *u = src.UTF8String; uint8_t d[CC_SHA256_DIGEST_LENGTH]; CC_SHA256(u, (CC_LONG)strlen(u), d);
        char pfx[24]; snprintf(pfx, sizeof pfx, "s%02x%02x%02x%02x%02x%02x%02x%02x_", d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
        if ([cs->fnpfx isEqualToString:@(pfx)]) { snprintf(why, sizeof why, "this build translates it to the same MSL as the package"); break; }
        for (size_t i = 0; i < sizeof rt_same_keys / sizeof *rt_same_keys && !why[0]; i++) { NSString *f = @(rt_same_keys[i]); id a = nj[f], b = oj[f];
            if ((a || b) && ![a isEqual:b]) snprintf(why, sizeof why, "its reflection field %s differs from the package's", rt_same_keys[i]); }
        if (why[0]) break;
        NSError *e = nil; id<MTLLibrary> lib = s2a_src_lib(g_dev, src, dm_msl_opts(), &e);
        if (!lib) { snprintf(why, sizeof why, "failed to build: %s", e.localizedDescription.UTF8String); break; }
        NSString *fp = [nj[@"fn_prefix"] isKindOfClass:[NSString class]] ? nj[@"fn_prefix"] : @"";
        id<MTLFunction> f = lib_entry(lib, [fp stringByAppendingString:@"main0"]);
        NSUInteger al = fn_arg_len(f, cs);
        if (!f || al != cs->arg_len) { snprintf(why, sizeof why, "%s", f ? "it takes another argument buffer than the package's main0" : "it has no main0"); break; }
        ps = [g_dev newComputePipelineStateWithFunction:f error:&e];
        if (!ps) { snprintf(why, sizeof why, "failed to create its pipeline: %s", e.localizedDescription.UTF8String); break; }
        int fd = open([NSString stringWithFormat:@"%s/%@.retrans", fb, pc].fileSystemRepresentation, O_CREAT | O_WRONLY, 0644); if (fd >= 0) close(fd);
    } while (0);
    if (ps) MLOG("compute shader %s: retranslated on this device (%s) and built in %.0f ms: this dispatch runs it, and later runs load it instead of the package's", cs->key, cs->mslnote.UTF8String ?: "-", (bp_now() - t0) / 1e6);
    else MLOG("%scompute shader %s: no retranslation to replace its slow compile (%s): its own compile is waited for", strstr(why, "same MSL") ? "" : "【红】 ", cs->key, why);   // 同一份 MSL 是正常结论（本机翻译器对它没改动）
    return ps;
}
// S2Arm (10-30, Kirby Star Allies, census c1029c: "vertex … does not write user(locn) mask 0x8 that fragment … reads: draw skipped"): a vertex shader the game pairs at run time with a
//   pixel shader that reads a user(locn) it does not write. Metal refuses the pipeline (pso_pair_ok). The package's pairs (shader_pairs.tsv → offline vs_pad) cannot know every pair a
//   game makes stage by stage, and the old answer (skip the draw, record the pair in pso_user.tsv for the next build) never reached a player: the package is built once.
//   Now the variant is made on this device at the pair's first use (vp_ask, submit thread): S2A.Dsh writes <key>_vp<mask>.metal (dm_shader_vpad: the shader's own translation with
//   those outputs (0,0,0,1), the offline vs_pad's rule, what the hardware reads there) and it is compiled in the background (vp_kick); until it is ready the pair's draws are skipped
//   as before, from the next draw after it they draw with it (pso_desc). One variant per vertex shader, for the union of the masks asked for: a pair that needs more rebuilds it.
//   S2A_SE_SYNC=1 makes it on the submit thread too. One line per variant ("[s2a] 顶点补齐变体：…"), and a count in the run's summary (mtl_vp_stats)
static pthread_mutex_t g_vp_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_vp_made, g_vp_failed;
void mtl_vp_stats(uint64_t out[2]) { out[0] = atomic_load(&g_vp_made); out[1] = atomic_load(&g_vp_failed); }
static uint32_t pso_pair_miss(NvShader *vs, NvShader *fs) {   // the user(locn) fs reads and vs does not write (0 = none, or positions unknown on either side)
    if (!vs || !fs || !(vs->rf.has_user & 1) || !(fs->rf.has_user & 2)) return 0;
    return fs->rf.user_in & ~vs->rf.user_out;
}
// 0.6.0 出包着色器全覆盖：the package's <key>_vp (container kind LP_K_VP, Build.cs VpFinish) pads the union of every pixel shader's user(locn) inputs the vertex shader does not
//   write, so it covers any pair's miss; its mask rides in the library as an empty function dm_vp_mask_<hex>. Tried once per shader (vp_pk); not there / unusable: the device makes
//   one per pair at first use as before (vp_ask)
static void vp_pack(NvShader *vs) {
    hl_mutex_lock(&g_vp_mu); int tried = vs->vp_pk, st = vs->vp_st; vs->vp_pk = 1; pthread_mutex_unlock(&g_vp_mu);
    if (tried || st == SE_READY || st == SE_BUSY || !lp_pack_get()) return;
    char nm[32]; snprintf(nm, sizeof nm, "%.16s_vp", vs->key);
    NSError *e = nil; id<MTLLibrary> lib = lib_from_pack(nm, &e); if (!lib) return;
    // a batched variant library (11-20, Build.cs VarBatches): the shader's functions are s<key>_<entry> and its mask s<key>_main0_vpmask_<hex>
    NSString *pre = [NSString stringWithFormat:@"s%.16s_", vs->key], *ent = vs->ventry;
    BOOL batched = [lib.functionNames containsObject:[pre stringByAppendingString:ent]];
    NSString *mp = batched ? [pre stringByAppendingString:@"main0_vpmask_"] : @"dm_vp_mask_";
    uint32_t mask = 0;
    for (NSString *n in lib.functionNames) if ([n hasPrefix:mp]) mask = (uint32_t)strtoul(n.UTF8String + mp.length, NULL, 16);
    id<MTLFunction> f = lib_entry(lib, batched ? [pre stringByAppendingString:ent] : ent);
    NSUInteger al = fn_arg_len(f, vs);
    if (!f || !mask || al != vs->arg_len) { MLOG("【红】 packaged padded vertex variant %s %s: made on the device per pair instead", nm, !f ? "has no such entry" : !mask ? "carries no mask" : "takes another argument buffer than the library's entry"); return; }
    hl_mutex_lock(&g_vp_mu); int took = vs->vp_st != SE_READY; if (took) { vs->vp_main = f; vs->vp_mask = mask; vs->vp_st = SE_READY; } pthread_mutex_unlock(&g_vp_mu);
    static _Atomic uint64_t n; uint64_t c = took ? atomic_fetch_add(&n, 1) + 1 : 0;
    if (c && (c <= 8 || !(c & (c - 1)))) MLOG("vertex %s: packaged padded variant in use (user(locn) mask %#x), no device build (%llu so far)", vs->key, mask, (unsigned long long)c);
}
static id<MTLFunction> vp_fn(NvShader *vs, uint32_t miss) {   // the padded variant when it covers miss, else nil (any thread)
    hl_mutex_lock(&g_vp_mu); id<MTLFunction> f = vs->vp_st == SE_READY && (vs->vp_mask & miss) == miss ? vs->vp_main : nil; pthread_mutex_unlock(&g_vp_mu);
    return f;
}
// Make the variant and load it: S2A.Dsh writes it from the guest code / control (code 0: none to make it from). → the shader's entry point in it, nil with why
static id<MTLFunction> vp_build(NvShader *vs, const uint8_t md[8], uint64_t code, const void *ctl, uint32_t mask, char *why, size_t n) {
    char path[1200]; int rc;
    if (!code) {   // the game reused its control section: this device's translation, or the package's guest input (container kind 56, dm_shader_vpad_cached)
        rc = dm_shader_vpad_cached(md, vs->mesh_kind == 2 ? 5 : 0, mask, path, sizeof path);
        if (rc == 1) { snprintf(why, n, "the game no longer holds its control section, and neither the package (guest input, kind 56) nor this device has a translation of it"); return nil; }
    }
    else rc = dm_shader_vpad(md, code, ctl, mask, path, sizeof path);
    if (rc) { snprintf(why, n, "%s", rc == 3 ? "its translation already writes those outputs (or has no main0_out to add them to)" : "the device could not make it"); return nil; }
    NSString *src = [NSString stringWithContentsOfFile:@(path) encoding:NSUTF8StringEncoding error:nil];
    if (!src || ![src hasPrefix:@"// s2a:vs-pad 1 "]) { snprintf(why, n, "%s %s", path, src ? "is of another format" : "is unreadable"); return nil; }
    NSError *e = nil; id<MTLLibrary> lib = s2a_src_lib(g_dev, src, dm_msl_opts(), &e);
    if (!lib) { snprintf(why, n, "failed to build: %s", e.localizedDescription.UTF8String); return nil; }
    id<MTLFunction> f = lib_entry(lib, vs->ventry);   // the logical entry the library's function is (main0 / main0_z / the layer ones); a source library has no name prefix
    NSUInteger al = fn_arg_len(f, vs);
    if (!f || al != vs->arg_len) { snprintf(why, n, "%s", f ? "it takes another argument buffer than the library's entry" : "it has no such entry"); return nil; }
    return f;
}
static void vp_done(NvShader *vs, id<MTLFunction> f, uint32_t mask, const char *why, uint64_t t0, const char *how) {
    hl_mutex_lock(&g_vp_mu); if (f) { vs->vp_main = f; vs->vp_mask = mask; } vs->vp_st = f ? SE_READY : SE_FAIL; pthread_mutex_unlock(&g_vp_mu);
    atomic_fetch_add(f ? &g_vp_made : &g_vp_failed, 1);
    fprintf(stderr, "[s2a] 顶点补齐变体：程序号 %s 顶点 %.16s 补 user(locn) 掩码 %#x %s%s %.1f ms%s%s\n", s2a_nvn_game_id(), vs->key, mask, how, f ? "完成" : "失败", (bp_now() - t0) / 1e6, f ? "" : "：", f ? "" : why);
    if (!f) MLOG("【红】 vertex shader %s has no padded variant for user(locn) mask %#x: %s; draws pairing it with such a fragment shader stay skipped", vs->key, mask, why);
}
// Prewarm (background thread): a recorded padded mesh row (pso_user.tsv M row, pad mask) whose variant this run has not made yet. It is made here from this device's own
//   variant on disk (code 0: dm_shader_vpad_cached; an earlier run wrote it when the draw first asked), so the pipeline the prewarm builds is the padded one and the draw finds it.
//   Before (#1269, D-FVDM 0400486024DEC000): mtk_warm skipped the row because the variant was not ready, so every run the first draw built the unpadded pipeline, Metal refused it
//   (user(locn5) not written), and the pair's draws were skipped until vp_ask had made the variant in the background. Nothing on disk to make it from: the state goes back to SE_NONE
//   (not SE_FAIL, which would stop the draw's own vp_ask from trying with the guest's code) and the row is skipped as before. → the variant covering mask, or nil
static id<MTLFunction> vp_warm(NvShader *vs, uint32_t mask) {
    hl_mutex_lock(&g_vp_mu);
    if (vs->vp_st == SE_READY && (vs->vp_mask & mask) == mask) { id<MTLFunction> f = vs->vp_main; pthread_mutex_unlock(&g_vp_mu); return f; }
    if (vs->vp_st != SE_NONE) { pthread_mutex_unlock(&g_vp_mu); return nil; }   // being made by the draw's vp_ask, failed, or a narrower variant is ready: leave it to the draw
    // only a variant an earlier run already wrote (<key>_vp<mask>.metal; dm_shader_vpad_cached still checks it is this chain's and not older than its source): the prewarm
    //   does not translate, and with no translation on disk the cached path would translate from the package's guest input here, on the prewarm thread
    const char *fb = getenv("DM_MSL_FALLBACK"); char vp[1200];
    if (!fb || !*fb || snprintf(vp, sizeof vp, "%s/%.16s_vp%x.metal", fb, vs->key, mask) >= (int)sizeof vp || access(vp, R_OK)) { pthread_mutex_unlock(&g_vp_mu); return nil; }
    vs->vp_st = SE_BUSY; pthread_mutex_unlock(&g_vp_mu);
    uint8_t md[8] = {0}; for (int i = 0; i < 8; i++) { unsigned b = 0; if (sscanf(vs->key + 2 * i, "%2x", &b) != 1) break; md[i] = (uint8_t)b; }
    char why[300] = ""; uint64_t t0 = bp_now(); id<MTLFunction> f = vp_build(vs, md, 0, NULL, mask, why, sizeof why);
    if (f) { vp_done(vs, f, mask, why, t0, "预热按本机译文"); return f; }
    hl_mutex_lock(&g_vp_mu); vs->vp_st = SE_NONE; pthread_mutex_unlock(&g_vp_mu);
    return nil;
}
// #674 (11-12): the program a draw passes to vp_ask is not always the one the shader to pad was bound from.
//   bind_stages makes a host stand-in carrying only a serial (no stages); a mesh draw's S.prog is the fragment
//   stage's program while its mesh shader was bound at stage 4. prog_stage_of then found nothing, vp_build saw
//   code = 0 and reported "the game no longer holds its control section" — a misread: the stages were never in
//   that program. vp_done pinned the variant to SE_FAIL and the caller put the pair on the failed list for the
//   whole run. Fall back to the per-stage binds (vp_prog_pick.h, tested by t_vp_prog_pick.c).
static int vp_stage_of_at(const void *prog, const char *key, uint8_t md[8], void *ctx) { (void)ctx; return prog_stage_of((const prog_t *)prog, key, md); }
static const void *vp_bst_at(unsigned st, void *ctx) { (void)ctx; return st < 5 ? (const void *)S.bst[st] : NULL; }
// A pair needs outputs the vertex shader does not write (miss): ask for the variant (submit thread). 1 = being made or just made (the caller skips this draw, nothing is recorded as
//   failed), 0 = it cannot be made (the caller records the pair as failed, as before)
static int vp_ask(const prog_t *p, NvShader *vs, uint32_t miss) {
    hl_mutex_lock(&g_vp_mu);
    int st = vs->vp_st; uint32_t want = (st == SE_READY ? vs->vp_mask : 0) | miss;
    if (st == SE_BUSY || st == SE_FAIL || (st == SE_READY && (vs->vp_mask & miss) == miss)) { pthread_mutex_unlock(&g_vp_mu); return st != SE_FAIL; }
    vs->vp_st = SE_BUSY; pthread_mutex_unlock(&g_vp_mu);
    // The library shader's key stays valid after the guest reuses its program / control section: md always comes from vs->key
    //   (the cached mesh source is looked up by it); vp_pick_prog only supplies live guest inputs and leaves its own key copy at zero on a miss.
    uint8_t md[8] = {0}, live[8]; int at = -1; uint64_t t0 = bp_now();
    for (int i = 0; i < 8; i++) { unsigned b = 0; if (sscanf(vs->key + 2 * i, "%2x", &b) != 1) break; md[i] = (uint8_t)b; }
    const prog_t *gp = (const prog_t *)vp_pick_prog(p, vp_bst_at, 5, vs->key, live, vp_stage_of_at, NULL, &at);
    if (at < 0) { static unsigned n; if (!n++ || !(n & (n - 1))) MLOG("顶点补齐变体：%s 在绘制 program 与 5 个按阶段绑定的 program 里都没有有效控制段（%u 次）", vs->key, n); }
    if (se_sync()) { char why[300] = ""; id<MTLFunction> f = vp_build(vs, md, at < 0 ? 0 : gp->sd[at].data, at < 0 ? NULL : gp->sd[at].control, want, why, sizeof why); vp_done(vs, f, want, why, t0, "同步现编"); return f != nil; }
    uint64_t code = 0; const void *ctl = NULL; void *snap = at < 0 ? NULL : dm_shader_snap(gp->sd[at].data, gp->sd[at].control, &code, &ctl); uint64_t key; memcpy(&key, md, 8);
    fprintf(stderr, "[s2a] 顶点补齐变体：程序号 %s 顶点 %.16s 首遇缺 user(locn) 掩码 %#x，后台编，编好前这对的绘制照旧跳过\n", s2a_nvn_game_id(), vs->key, want);
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("dm.nvn.vp", s2a_qos_queue_attr(DISPATCH_QUEUE_SERIAL, S2A_QOS_SHADER_VARIANT)); });
    FIRST_PEND_IN(); dispatch_async(q, ^{ @autoreleasepool { FIRST_PEND_SCOPE;
        if (dm_gfx_session_stopping()) { free(snap); hl_mutex_lock(&g_vp_mu); vs->vp_st = SE_NONE; pthread_mutex_unlock(&g_vp_mu); return; }
        uint8_t m[8]; memcpy(m, &key, 8); char why[300] = "";
        id<MTLFunction> f = vp_build(vs, m, code, ctl, want, why, sizeof why); free(snap);
        vp_done(vs, f, want, why, t0, "后台编");
    } });
    return 1;
}
// Gap families 34 / 37 (contract: state/直连缺陷线.md, Dsh.cs FsAlphaMs): the fragment entry (main0, or main0_u when u) specialized with S2A_AT = the NVN alpha function
//   (1 NEVER … 7 GEQUAL; not given when 0, the test compiled out) and S2A_MSOFF = sample mask written full. Built once per (u, at, msoff, need) and kept; nil when the shader declares none.
//   need (#427, pso_fout_need): the output types, given as S2A_FU = bits 0–7 (unsigned integer targets) and S2A_FS = bits 8–16 (signed, bit 8 there = dual-source blending) when main0
//   declares them (fout_fc, Dsh.cs FsFout); nil for a need on a shader without them (the caller goes the old way: main0_u / _ft / a variant compiled on the device)
static id<MTLFunction> fs_atms_fn(NvShader *fs, int u, int at, int msoff, int late, uint32_t need, uint32_t nd) {
    if (!fs || !fs->has_atms || (u && !fs->at_u) || (need && !fs->fout_fc)) return nil;
    if (!fs->nd_fc) nd = 0;
    NSNumber *key = @((uint64_t)need << 16 | (uint64_t)(nd << 10 | u << 9 | (late != 0) << 8 | at << 1 | (msoff != 0)));
    hl_unfair_lock(&g_atfn_lock); id<MTLFunction> f = fs->at_fns[key]; os_unfair_lock_unlock(&g_atfn_lock);
    if (f) return f;
    MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
    if (at) { int32_t a = at; [cv setConstantValue:&a type:MTLDataTypeInt withName:@"S2A_AT"]; }
    if (msoff) { bool b = true; [cv setConstantValue:&b type:MTLDataTypeBool withName:@"S2A_MSOFF"]; }
    if (need) { uint32_t fu = need & 0xff, fsg = need >> 8; [cv setConstantValue:&fu type:MTLDataTypeUInt withName:@"S2A_FU"]; [cv setConstantValue:&fsg type:MTLDataTypeUInt withName:@"S2A_FS"]; }
    if (nd) [cv setConstantValue:&nd type:MTLDataTypeUInt atIndex:104];   // S2A_ND（Dsh.cs ND_DECL）：没有深度 / 模板附件，不写深度 / 模板（pso_nd_bits）；按编号设
    if (!u) set_native_lod(fs, cv);
    NSString *nm = u ? fs->at_u : late ? fs->at_late : fs->at_main;
    NSError *e = nil; f = fn_spec_k(fs->at_lib, nm, cv, fn_key(fs->key, nm, [NSString stringWithFormat:@"at%@|%d", key, !u && fs->native_lb]), &e);
    if (!f) { MLOG("【红】 fragment shader %s: specializing alpha test %d / multisampling off %d / output types %#x failed: %s", fs->key, at, msoff, need, e.localizedDescription.UTF8String); return nil; }
    hl_unfair_lock(&g_atfn_lock); if (!fs->at_fns) fs->at_fns = [NSMutableDictionary dictionary]; fs->at_fns[key] = f; os_unfair_lock_unlock(&g_atfn_lock);
    return f;
}
// The fragment function this pipeline runs, chosen in one place for the prewarm, the draw and the task / mesh pipelines. base: the entry point so far (main0, a merged pass's own
//   function when given, DM_NVN_HILITE's). First that applies: blending in the shader, output types together with the alpha test, main0_u, the typed entry, sampler emulation; then the
//   alpha test / sample mask / missing attachments on a plain main0 / main0_u. *pbo = targets the returned function blends itself. The pool-mark part comes last (fc_pm_fn in pso_desc)
static id<MTLFunction> fs_variant(const pso_key *k, NvShader *fs, id<MTLFunction> base, int given, int merged, uint32_t *pbo) {
    id<MTLFunction> cur = base;   // this file's parameters are read-only under ARC
    uint32_t need = fs && !given && cur == fs->fn ? pso_fout_need(k, fs, merged) : 0;
    // #674: targets blended in the fragment shader: main0 specialized with the switches (and the constants below in the same specialization), their fixed blending off further down
    uint32_t pb = fs && !given && cur == fs->fn ? pso_pb_eff(k, fs, merged, 1) : 0;   // one count per pipeline built (prewarm or first use) that wanted the switch and has none
    id<MTLFunction> pbf = pb ? fs_pb_fn(fs, k, k->at, k->msoff, need, pb, advb_mode(k, pb)) : nil;
    if (!pbf) pb = 0;
    int late = fs_late(fs, k);
    uint32_t nd = pso_nd_bits(fs, k);   // 片元写深度 / 模板、这一遍没有那种附件：特化掉（否则 Mac 建不出、iPhone 归档拒收）
    id<MTLFunction> fcf = !pb && need && fs->fout_fc ? fs_atms_fn(fs, 0, k->at, k->msoff, late, need, nd) : nil;   // #427: output types, alpha test and sample mask in one specialization of main0
    if (pbf) cur = pbf;
    else if (fcf) cur = fcf;
    else if (need && fs->fn_u && need == fs->u_mask) cur = fs->fn_u;   // the integer attachments are exactly the outputs main0_u turns (dmsh_build.py fs_uint u_mask)
    else if (need) { id<MTLFunction> t = fs_typed_fn(fs, need); if (t) cur = t; }   // S2Arm: mixed float / integer targets, dual-source blending (pso_fout_variant)
    else if (FC_SE(k->fc) && fs && cur == fs->fn) {   // S2Arm #800: the sampler-emulation variant (se_want: never with integer outputs)
        int se = FC_SE(k->fc);
        id<MTLFunction> f = se_fn(fs, se); if (f) cur = f; else MLOG("【红】 fragment shader %s: pipeline keyed for its sampler-emulation variant (bits %d), which is not there: main0", fs->key, se); }
    if (fs && (k->at || k->msoff || late || nd) && (cur == fs->fn || (fs->fn_u && cur == fs->fn_u))) {   // gap families 34 / 37: main0 / main0_u with the alpha test / full sample mask (and no depth / stencil output without the attachment)
        id<MTLFunction> f = fs_atms_fn(fs, cur == fs->fn_u, k->at, k->msoff, late, 0, nd); if (f) cur = f; }
    else if (fs && (k->at || k->msoff) && !fcf && !pbf) RED_ONCE(135, "fragment shader %s: alpha test %d / multisampling off %d on a variant entry point without the constants (typed / sampler-emulation / merged): drawn without them", fs->key, k->at, k->msoff);
    *pbo = pb; return cur;
}
static MTLRenderPipelineDescriptor *pso_desc(const pso_key *k, NvShader *vs, NvShader *fs, id<MTLFunction> fsfn, int merged) {
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    // vs nil: no vertex stage, the fragment half of a task / mesh pipeline (mtk_pso copies it into its mesh descriptor). Setting the mesh function as vertexFunction is what Metal's
    //   validation layer (MTL_DEBUG_LAYER=1) aborts on (#376: the tool that checks the M1 Metal 4 hang could not be turned on)
    if (vs) { uint32_t pm = pso_pair_miss(vs, fs); id<MTLFunction> vf = pm ? vp_fn(vs, pm) : nil; d.vertexFunction = vf ? vf : vs->fn; }   // a pair the vertex shader needs padding for (vp_ask)
    d.fragmentFunction = fsfn ? fsfn : fs ? fs->fn : nil;
    // Diagnostic DM_NVN_HILITE=fragment shader key,...: these draws use a solid-color fragment instead (keys 1–6 in order magenta / green / cyan / yellow / blue / white), to see where the geometry lands
    // Pipelines are built on several threads at once: the keys and the library are set up once (a lazy setup raced, and a thread used a library another had just replaced: Hades II, 6 keys)
    if (fs) { static char keys[6][24]; static int nk; static id<MTLLibrary> hl; static dispatch_once_t once;
        dispatch_once(&once, ^{ const char *e = getenv("DM_NVN_HILITE");
            for (const char *q = e; q && *q && nk < 6; q = strchr(q, ',') ? strchr(q, ',') + 1 : q + strlen(q)) { size_t n = strcspn(q, ","); if (n > 23) n = 23; memcpy(keys[nk], q, n); keys[nk++][n] = 0; }
            if (!nk) return;
            NSError *err = nil; hl = [g_dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\nstruct O { float4 c0 [[color(0)]]; float4 c1 [[color(1)]]; float4 c2 [[color(2)]]; };\n"
                "fragment O hl0() { return {float4(1,0,1,1),float4(1,0,1,1),float4(1,0,1,1)}; } fragment O hl1() { return {float4(0,1,0,1),float4(0,1,0,1),float4(0,1,0,1)}; }\n"
                "fragment O hl2() { return {float4(0,1,1,1),float4(0,1,1,1),float4(0,1,1,1)}; } fragment O hl3() { return {float4(1,1,0,1),float4(1,1,0,1),float4(1,1,0,1)}; }\n"
                "fragment O hl4() { return {float4(0,0,1,1),float4(0,0,1,1),float4(0,0,1,1)}; } fragment O hl5() { return {float4(1,1,1,1),float4(1,1,1,1),float4(1,1,1,1)}; }\n" options:nil error:&err];
            if (!hl) MLOG("【红】 HILITE shader compile failed %s", err.localizedDescription.UTF8String); });
        for (int i = 0; i < nk; i++) if (!strncmp(fs->key, keys[i], strlen(keys[i]))) {
            if (hl) d.fragmentFunction = [hl newFunctionWithName:[NSString stringWithFormat:@"hl%d", i]];
            break; } }
    uint32_t pb = 0;   // targets blended in the fragment shader: their fixed blending is off below
    d.fragmentFunction = fs_variant(k, fs, d.fragmentFunction, fsfn != nil, merged, &pb);
    if (vs && vs->layer_out && k->fsfn != GEO_MARK) d.inputPrimitiveTopology = vs->geo_output == 1 ? MTLPrimitiveTopologyClassPoint : vs->geo_output == 6 ? MTLPrimitiveTopologyClassLine : MTLPrimitiveTopologyClassTriangle;
    if (vs && (k->fsfn == TF_MARK || k->fsfn == GEO_MARK)) { d.vertexFunction = k->fsfn == GEO_MARK ? vs->geo_fn : vs->tf_fn; d.fragmentFunction = nil; d.rasterizationEnabled = NO; }   // transform feedback capture (tf_draw)
    d.rasterSampleCount = k->samples ? k->samples : 1;
    d.alphaToCoverageEnabled = k->a2c;
    for (int i = 0; i < 8; i++) {
        if (!k->cfmt[i]) continue;
        MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
        c.pixelFormat = (MTLPixelFormat)k->cfmt[i];
        int l = merged ? k->lmap[i] : i;
        uint32_t m = l == 0xff ? 0 : (k->chmask >> (4 * l)) & 0xf;
        // Output numbers the fragment shader does not write: zero write mask, no blending. Maxwell writes only the targets in the shader's output map and leaves the others untouched (whatever the blend state and channel mask);
        // on Metal an attachment the shader does not write has undefined contents, and with blending enabled that undefined value is blended in. Super Mario 3D World + Bowser's Fury's volume draws after the G-buffer (50d813761ca3f1f9 and others) write only outputs 0 and 2,
        // while targets 1 (normals) and 3 (pre-lighting) have SRC_ALPHA blending and all channels enabled
        int unwritten = fs && fs->rf.color_known && !fsfn && l != 0xff && !(fs->rf.color_mask >> l & 1);
        if (unwritten) m = 0;
        c.writeMask = mtl_color_write_mask(c.pixelFormat, m);
        // Integer targets never blend: Maxwell ignores the blend state for them, Metal aborts on a pipeline that enables it (Xenoblade 3 G-buffer: RG32Uint / R32Uint with blending on)
        if (l != 0xff && k->blend_en >> l & 1 && !unwritten && !pf_int_kind(c.pixelFormat) && !(pb >> l & 1)) {   // #674: pb targets blend in the fragment shader
            c.blendingEnabled = YES;
            c.sourceRGBBlendFactor = bfac(k->blend[l].src_rgb); c.destinationRGBBlendFactor = bfac(k->blend[l].dst_rgb);
            c.sourceAlphaBlendFactor = bfac(k->blend[l].src_a); c.destinationAlphaBlendFactor = bfac(k->blend[l].dst_a);
            c.rgbBlendOperation = bop(k->blend[l].eq_rgb); c.alphaBlendOperation = bop(k->blend[l].eq_a);
        }
    }
    {   // 兜底（D-94H2）：Metal 的双源混合只许一个颜色附件，否则建管线时校验直接中止进程。正常由 pso_pb_want 把这种附件 0 改到片元里混合；
        //   片元做不了（库早于可编程混合开关 / 合并遍 / 多重采样）时第二源系数换成同位的第一源系数：混合偏、但不崩，报红计数
        int nc = 0, s1 = 0;
        for (int i = 0; i < 8; i++) if (d.colorAttachments[i].pixelFormat != MTLPixelFormatInvalid) { nc++; MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
            if (c.blendingEnabled && (bf_src1(c.sourceRGBBlendFactor) || bf_src1(c.destinationRGBBlendFactor) || bf_src1(c.sourceAlphaBlendFactor) || bf_src1(c.destinationAlphaBlendFactor))) s1 |= 1 << i; }
        if (s1 && nc > 1) {
            for (int i = 0; i < 8; i++) if (s1 >> i & 1) { MTLRenderPipelineColorAttachmentDescriptor *c = d.colorAttachments[i];
                c.sourceRGBBlendFactor = bf_no_src1(c.sourceRGBBlendFactor); c.destinationRGBBlendFactor = bf_no_src1(c.destinationRGBBlendFactor);
                c.sourceAlphaBlendFactor = bf_no_src1(c.sourceAlphaBlendFactor); c.destinationAlphaBlendFactor = bf_no_src1(c.destinationAlphaBlendFactor); }
            uint64_t n = atomic_fetch_add(&g_dual_mrt_sub, 1) + 1;
            if (!(n & (n - 1))) MLOG("【红】 fragment shader %s: dual-source blending on attachments %#x with %d colour attachments, which Metal refuses, and not blended in the shader: second-source factors replaced by the first source's (%llu such pipelines so far)",
                                    fs ? fs->key : "-", s1, nc, (unsigned long long)n);
        }
    }
    d.fragmentFunction = fc_pm_fn(fs, d.fragmentFunction, k->fc);
    d.depthAttachmentPixelFormat = (MTLPixelFormat)k->dfmt; d.stencilAttachmentPixelFormat = (MTLPixelFormat)k->sfmt;
    if (!vs) return d;   // no vertex fetch
    MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
    const nvn_refl *rf = &vs->rf; int nconv = 0, on = vin_on(vs, k, k->fsfn == TF_MARK || k->fsfn == GEO_MARK);
    if (on) { d.vertexFunction = vs->vfn; g_vin_psos++; }   // the shadow-input entry point (see vin_on)
    d.vertexFunction = fc_pm_fn(vs, d.vertexFunction, k->fc);
    #define ZERO_ATTR(i, ct_) do { vd.attributes[i].format = (ct_) == NVN_CT_UINT ? MTLVertexFormatUInt4 : (ct_) == NVN_CT_INT ? MTLVertexFormatInt4 : MTLVertexFormatFloat4; vd.attributes[i].offset = 0; vd.attributes[i].bufferIndex = 30; \
                                  vd.layouts[30].stride = 16; vd.layouts[30].stepFunction = MTLVertexStepFunctionConstant; vd.layouts[30].stepRate = 0; } while (0)   // reads the zero buffer
    for (int v = 0; v < rf->nv; v++) {
        int loc = rf->v[v].loc, a = rf->v[v].nvn;   // Metal slot loc ← NVN attribute a
        MTLVertexFormat vf = a < 16 ? vfmt(k->attr[a].fmt) : MTLVertexFormatInvalid;
        // With the shadow inputs the attribute goes to the declaration of its format's class (at) and the input's other declarations read the zero buffer
        int ct = on ? vin_ct(rf, v, vin_fmt(k, a), 1) : rf->v[v].ct, at = ct == rf->v[v].ct ? loc : rf->v[v].sh[ct];
        if (on) { if (at != loc) ZERO_ATTR(loc, rf->v[v].ct); for (int q = 0; q < 3; q++) if (rf->v[v].sh[q] != 0xff && rf->v[v].sh[q] != at) ZERO_ATTR(rf->v[v].sh[q], q); }
        // When a >= S.nattr, k.attr[a] keeps the 0 from memset, vfmt(0) is Invalid, the same fallback branch is taken and the RED_ONCE condition of fmt being non-0 does not hold.
        if (a < 16 && k->attr[a].fmt && vf == MTLVertexFormatInvalid) RED_ONCE(15, "vertex attribute format %#x not mapped", k->attr[a].fmt);
        if (vf == MTLVertexFormatInvalid) { ZERO_ATTR(at, ct); continue; }
        int st = k->attr[a].stream;
        if (vconv_wanted(rf, v, k, on) && nconv < VCONV_MAX) {   // converted on the CPU at draw time (vconv_bind): the register's 32-bit values, 4 components, its own slot
            int slot = VCONV_SLOT0 + nconv++;
            vd.attributes[loc].format = rf->v[v].ct == NVN_CT_UINT ? MTLVertexFormatUInt4 : rf->v[v].ct == NVN_CT_INT ? MTLVertexFormatInt4 : MTLVertexFormatFloat4; vd.attributes[loc].offset = 0; vd.attributes[loc].bufferIndex = slot;
            vd.layouts[slot].stride = 16;
            vd.layouts[slot].stepFunction = k->stream[st].stride == 0 ? MTLVertexStepFunctionConstant : k->stream[st].divisor ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            vd.layouts[slot].stepRate = k->stream[st].stride == 0 ? 0 : k->stream[st].divisor ? k->stream[st].divisor : 1;
            continue;
        }
        vf = vfmt_for_ct(vf, ct, k->attr[a].fmt);
        vd.attributes[at].format = vf; vd.attributes[at].offset = k->attr[a].offset; vd.attributes[at].bufferIndex = VB_SLOT(st);
        vd.layouts[VB_SLOT(st)].stride = k->stream[st].stride ? k->stream[st].stride : 4;
        vd.layouts[VB_SLOT(st)].stepFunction = k->stream[st].stride == 0 ? MTLVertexStepFunctionConstant : k->stream[st].divisor ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
        vd.layouts[VB_SLOT(st)].stepRate = k->stream[st].stride == 0 ? 0 : k->stream[st].divisor ? k->stream[st].divisor : 1;
    }
    #undef ZERO_ATTR
    d.vertexDescriptor = vd;
    return d;
}
// Bytes of a pipeline key that pso_desc never reads go to 0, so one Metal descriptor is one key (S2Arm 10-25). The game leaves blend state, channel masks and blend-enable bits on targets
// it does not draw to, or on targets whose blending is off; kept in the key they split one pipeline into several builds, and keys from elsewhere (recorded seeds of other runs, community
// pipeline data) never matched them: in Mario Kart 8 Deluxe's recorded keys, 279 of 400 carried blend bytes of targets with blending off. Normal passes only: a merged pass reads target i's
// state at lmap[i] (pso_desc), kept as it is. fs: the fragment shader (its output map), or nil. Called where the key is made (pso_key_fill) and on recorded keys as they are read (warm_task)
// 新键从零开始：只拷贝需要的状态。外部记录已带全部槽和顶点数据，未用部分仍逐项清零。
// 合并遍按逻辑槽映射取混合状态，不按物理附件裁剪。
static inline void pso_key_colors(pso_key *k, NvShader *fs, int merged, int from_state) {
    uint32_t written = fs && fs->rf.color_known ? fs->rf.color_mask : 0xffu;
    for (int i = 0; i < 8; i++) {
        if (!merged) {
            if (!k->cfmt[i] || !(written >> i & 1)) {
                k->chmask &= ~(0xfu << (4 * i));
                k->blend_en &= ~(1u << i);
                if (!from_state) memset(&k->blend[i], 0, sizeof k->blend[i]);
                continue;
            }
            if (!(k->blend_en >> i & 1) || pf_int_kind((MTLPixelFormat)k->cfmt[i])) {
                k->blend_en &= ~(1u << i);
                if (!from_state) memset(&k->blend[i], 0, sizeof k->blend[i]);
                continue;
            }
        }
        if (from_state) { k->blend[i] = S.blend[i]; k->blend[i].adv_normdst = 0; }
        if (!merged) k->blend[i].target = 0;
        // 未就绪的高级混合仍用普通键，和 advb_gate 的使用时机一致。
        if (k->blend[i].adv_mode && advb_state(fs, k->blend[i].adv_mode, NULL, NULL) != ADVB_READY) k->blend[i].adv_mode = 0;
        if (!k->blend[i].adv_mode) k->blend[i].adv_overlap = k->blend[i].adv_premul = 0;
    }
}
static void pso_key_norm(pso_key *k, NvShader *vs, NvShader *fs, int merged) {
    pso_key_colors(k, fs, merged, 0);
    if (vs) {   // vertex attributes the vertex shader does not read, and streams no kept attribute uses (pso_key_fill copies only those; keys from elsewhere may carry more)
        uint32_t read = 0, used = 0; for (int v = 0; v < vs->rf.nv; v++) if (vs->rf.v[v].nvn < 16) read |= 1u << vs->rf.v[v].nvn;
        for (int a = 0; a < 16; a++) { if (!(read >> a & 1)) memset(&k->attr[a], 0, sizeof k->attr[a]); else if (k->attr[a].stream < 16) used |= 1u << k->attr[a].stream; }
        for (int i = 0; i < 16; i++) if (!(used >> i & 1)) memset(&k->stream[i], 0, sizeof k->stream[i]);
    }
}
// Pipeline key: current state S + pass formats (normal pass; a merged pass additionally carries lmap / specialized function, filled in by pso_get)
// 游戏最近一次 BindVertexAttribState 绑的条数（不截）：状态表只收 16 条，16 号起的属性顶点描述符里绑零缓冲（pso_desc ZERO_ATTR），着色器读到就是 0。
//   D-P3D5（12-18，Mac 一款 Switch 2 游戏 n=17）：原先绑定时一律报「后 N 条不生效」，读不读都报，定不了是不是画面错的原因；改成在建键处按着色器实际读的输入号核，只提交线程用
static int g_vattr_bound;
static void pso_key_fill(pso_key *k, NvShader *vs, NvShader *fs, const uint32_t cfmt[8], uint32_t dfmt, uint32_t sfmt, uint32_t samples, int lmap) {
    memset(k, 0, sizeof *k);
    k->vs = (__bridge void *)vs; k->fs = (__bridge void *)fs;
    memcpy(k->cfmt, cfmt, sizeof k->cfmt); k->dfmt = dfmt; k->sfmt = sfmt; k->samples = samples;
    k->blend_en = S.color.blend_en; k->chmask = S.chmask.mask; k->a2c = S.ms.a2c;
    { int af = (int)S.color.alpha_func, ms_off = !S.ms.enable && samples > 1;   // gap families 34 / 37: NVN alpha test (ALWAYS 8 = off) and multisampling off on a multisampled target
      if (fs && fs->has_atms) { k->at = af >= 1 && af <= 7 ? (uint8_t)af : 0; k->msoff = (uint8_t)ms_off; }
      else if (fs && ((af >= 1 && af <= 7) || ms_off)) RED_ONCE(134, "fragment shader %s: alpha test %d / multisampling off %d asked, but its library has no S2A_AT / S2A_MSOFF (built before the gap-family translator): drawn without them", fs->key, af, ms_off); }
    // 高级混合（blend_st.adv_mode / adv_overlap / adv_premul）进键：在片元里算（#674 可编程混合 + gal_advblend.inc，pso_pb_note 放进 27 号槽）。adv_normdst 只为 NVN 查询保真、不影响画面，清掉
    pso_key_colors(k, fs, lmap, 1);
    // 键已整体清零。着色器声明遍历一次，只复制它读取的属性和关联的流。
    // 旧记录仍需 pso_key_norm 的顶点清理步骤。
    const nvn_refl *rf = &vs->rf;
    for (int v = 0; v < rf->nv; v++) {
        int a = rf->v[v].nvn;
        if (a < 16 && a < S.nattr) {
            k->attr[a] = S.attr[a];
            int st = S.attr[a].stream;
            if (st < 16) k->stream[st] = S.stream[st];
        } else if (a >= 16 && a < g_vattr_bound) {
            static int nred;
            if (nred++ < 8) MLOG("【红】 顶点着色器 %s 读第 %d 号输入：游戏绑了 %d 条属性，状态表只收 16 条，这个输入读到的是 0", vs->key, a, g_vattr_bound);
        }
    }
}
