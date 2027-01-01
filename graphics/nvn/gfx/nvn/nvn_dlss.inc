// NVN2（Switch 2）nvnCommandBufferEvaluateDlss 的回放：DLSS 时域超分换成 MetalFX 时域放大（MTLFXTemporalScaler，iOS 16 / macOS 13 起，Metal 4 走 MTL4FX 接口）。
// 两者输入一一对应：输入色 / 深度 / 运动向量 / 输出色四张图，抖动、运动向量缩放、预曝光、历史重置、输入内容尺寸（子矩形大小）、深度反向（网络标志第 3 位）。
// 不做就没有 3D 场景：火纹 Fortune's Weave 960x540 的场景经这一遍放进 1920x1080 的输出图（11-03 Mac 局 fe_dl1 第 9000 帧：输出图 ser=5930 本帧先被采样、之前没人写），
//   之后的后处理、界面层都画在它上面——没有这一遍时剧情对话背景全黑、捏人页背景全白没有角色。
// 放大器每个网络对象一个（历史随网络：驱动按输出尺寸 / 预设给网络算的那块存储就是它的历史）；求值序号只选「求值条目」（每条 0x10000 字节的每次求值参数区，
//   让几次求值同时在飞），不分历史——火纹的最多条目是 2、序号 0 / 1 交替用，按序号分放大器会让每个只见隔一帧的画面。图的格式 / 尺寸变了才重建。放大倍数超出 MetalFX 时域放大的上限
//   （supportedInputContentMaxScale，M5 Max 实测 3）时退到 MetalFX 空间放大，报红一次。子矩形起点非 0 的情况 MetalFX 不支持（它从原点读写），报红一次照原点做。
// 顺序：前后各一个空的拷贝编码器（自带队列级全屏障，blit / enc_close_blit），保证「场景各遍 → MetalFX → 后处理」按序；放大器另带一个栅栏
//   （Metal 4 不带时校验层断言，同上屏放大 nvn_present_fx.inc；Metal 3 用 g_fence3，与回放各编码器同一个栅栏）。
// 编码线程（DM_NVN_ENC_THREAD，iOS 缺省开）：放大器与四张图、参数录成一条 RO_FX，在编码线程上设属性、编码进真的命令缓冲（nvn_rec.h）。
// 不链 MetalFX 框架：类按名字取（首次 dlopen 系统框架，同 nvn_present_fx.inc）；没有 MetalFX 的设备报红一次、这一遍不做。
#include "../../host/dm_hl.h"   // 宿主阻塞原语走 hl_*（D-E2KY：游戏线程真阻塞时放核）
@interface NvDlss : NSObject {
@public
    id scaler; BOOL spatial, m4;
    uint64_t net;
    MTLPixelFormat cf, df, mf, of; NSUInteger iw, ih, ow, oh; uint32_t flags;
}
@end
@implementation NvDlss @end
static NvDlss *g_dlss[4];
static uint64_t g_dlss_evals, g_dlss_skips;

static Class dlss_class(const char *name) {
    static int opened; if (!opened) { opened = 1; dlopen("/System/Library/Frameworks/MetalFX.framework/MetalFX", RTLD_LAZY); }
    Class c = NSClassFromString(@(name));
    return c && [c supportsDevice:g_dev] ? c : nil;
}
static NvDlss *dlss_scaler(const p_dlss *d, id<MTLTexture> c, id<MTLTexture> dp, id<MTLTexture> mv, id<MTLTexture> o, NSUInteger cw, NSUInteger ch) {
    BOOL m4 = !g_m3; int free_i = -1, hit = -1;
    for (int i = 0; i < 4; i++) { if (!g_dlss[i]) { if (free_i < 0) free_i = i; continue; } if (g_dlss[i]->net == d->network) hit = i; }
    NvDlss *f = hit >= 0 ? g_dlss[hit] : nil;
    if (f && f->m4 == m4 && f->cf == c.pixelFormat && f->df == dp.pixelFormat && f->mf == mv.pixelFormat && f->of == o.pixelFormat && f->iw == c.width && f->ih == c.height
        && f->ow == o.width && f->oh == o.height && f->flags == d->flags) return f;
    int slot = hit >= 0 ? hit : free_i >= 0 ? free_i : (int)(g_dlss_evals % 4);
    Class tc = dlss_class("MTLFXTemporalScalerDescriptor");
    if (!tc) { RED_ONCE(143, "DLSS：这台设备没有 MetalFX 时域放大，这一遍不做（场景不会进输出图）"); return nil; }
    float maxs = [tc supportedInputContentMaxScaleForDevice:g_dev];
    double need = MAX((double)o.width / (double)MAX(cw, 1u), (double)o.height / (double)MAX(ch, 1u));
    id sc = nil; BOOL spatial = NO;
    if (need <= maxs + 1e-3) {
        MTLFXTemporalScalerDescriptor *td = [tc new];
        td.colorTextureFormat = c.pixelFormat; td.depthTextureFormat = dp.pixelFormat; td.motionTextureFormat = mv.pixelFormat; td.outputTextureFormat = o.pixelFormat;
        td.inputWidth = c.width; td.inputHeight = c.height; td.outputWidth = o.width; td.outputHeight = o.height;
        // 输入内容尺寸逐帧给（子矩形大小，动态分辨率）：比例范围放到设备上限
        td.inputContentPropertiesEnabled = YES; td.inputContentMinScale = 1.0f; td.inputContentMaxScale = maxs;
        td.autoExposureEnabled = (d->flags & DLF_AUTO_EXPOSURE) != 0;
        if (m4) { if (@available(macOS 26.0, iOS 26.0, *)) { id comp = present_fx_compiler(); if (comp) sc = [td newTemporalScalerWithDevice:g_dev compiler:comp]; } }
        else sc = [td newTemporalScalerWithDevice:g_dev];
        if (sc) [(id<MTLFXTemporalScalerBase>)sc setDepthReversed:(d->flags & DLF_DEPTH_INVERTED) != 0];
    }
    if (!sc) {
        Class scl = dlss_class("MTLFXSpatialScalerDescriptor");
        RED_ONCE(144, "DLSS：%lux%lu → %lux%lu 要放大 %.2f 倍，MetalFX 时域放大做不了（上限 %.2f 倍 / 格式 色 %lu 深 %lu 动 %lu 出 %lu），改用 MetalFX 空间放大（没有历史累积，画面更软）",
                 (unsigned long)cw, (unsigned long)ch, (unsigned long)o.width, (unsigned long)o.height, need, maxs, (unsigned long)c.pixelFormat, (unsigned long)dp.pixelFormat,
                 (unsigned long)mv.pixelFormat, (unsigned long)o.pixelFormat);
        if (scl) {
            MTLFXSpatialScalerDescriptor *sd = [scl new];
            sd.colorTextureFormat = c.pixelFormat; sd.outputTextureFormat = o.pixelFormat; sd.inputWidth = c.width; sd.inputHeight = c.height; sd.outputWidth = o.width; sd.outputHeight = o.height;
            sd.colorProcessingMode = d->flags & DLF_LDR ? MTLFXSpatialScalerColorProcessingModePerceptual : MTLFXSpatialScalerColorProcessingModeHDR;
            if (m4) { if (@available(macOS 26.0, iOS 26.0, *)) { id comp = present_fx_compiler(); if (comp) sc = [sd newSpatialScalerWithDevice:g_dev compiler:comp]; } }
            else sc = [sd newSpatialScalerWithDevice:g_dev];
            spatial = sc != nil;
        }
    }
    if (!sc) { RED_ONCE(145, "DLSS：建 MetalFX 放大器失败（%lux%lu → %lux%lu 格式 色 %lu 深 %lu 动 %lu 出 %lu），这一遍不做", (unsigned long)c.width, (unsigned long)c.height,
                        (unsigned long)o.width, (unsigned long)o.height, (unsigned long)c.pixelFormat, (unsigned long)dp.pixelFormat, (unsigned long)mv.pixelFormat, (unsigned long)o.pixelFormat); return nil; }
    // 放大器自己的栅栏：Metal 4 不带时校验层断言（同 nvn_present_fx.inc），前后顺序由两侧的队列级全屏障保证；Metal 3 用回放各编码器同一个 g_fence3
    id<MTLFence> fence = m4 ? [g_dev newFence] : g_fence3;
    if (spatial) [(id<MTLFXSpatialScalerBase>)sc setFence:fence]; else [(id<MTLFXTemporalScalerBase>)sc setFence:fence];
    if (g_dlss[slot]) defer_obj_unref(g_dlss[slot]->scaler);   // 在飞的命令缓冲可能还在用：等它们完成再放
    f = [NvDlss new];
    f->scaler = sc; f->spatial = spatial; f->m4 = m4; f->net = d->network; f->flags = d->flags;
    f->cf = c.pixelFormat; f->df = dp.pixelFormat; f->mf = mv.pixelFormat; f->of = o.pixelFormat; f->iw = c.width; f->ih = c.height; f->ow = o.width; f->oh = o.height;
    g_dlss[slot] = f;
    MLOG("DLSS → MetalFX %s放大（%s）：网络 %#llx，输入 %lux%lu（内容 %lux%lu）格式 色 %lu 深 %lu 动 %lu → 输出 %lux%lu 格式 %lu，深度%s，网络输出 %dx%d 方法 %d 标志 %#x",
         spatial ? "空间" : "时域", m4 ? "Metal 4" : "Metal 3", (unsigned long long)d->network, (unsigned long)c.width, (unsigned long)c.height, (unsigned long)cw, (unsigned long)ch,
         (unsigned long)c.pixelFormat, (unsigned long)dp.pixelFormat, (unsigned long)mv.pixelFormat, (unsigned long)o.width, (unsigned long)o.height, (unsigned long)o.pixelFormat,
         d->flags & DLF_DEPTH_INVERTED ? "反向" : "正向", d->out_w, d->out_h, d->method, d->flags);
    return f;
}
// 设属性并编码（提交线程直接调，或编码线程放 RO_FX 时调）：a[0] 放大器，a[1..4] 色 / 深 / 动 / 出，a[5..9] 抖动 xy、运动向量缩放 xy、预曝光（rec_f），a[10] 重置，a[11..12] 内容宽高，a[13] 空间放大
static void dlss_fx_run(id cb, const uint64_t *a) {
    id s = rec_id(a[0]);
    if (a[13]) {
        id<MTLFXSpatialScalerBase> sp = s;
        sp.colorTexture = rec_id(a[1]); sp.outputTexture = rec_id(a[4]); sp.inputContentWidth = a[11]; sp.inputContentHeight = a[12];
    } else {
        id<MTLFXTemporalScalerBase> t = s;
        t.colorTexture = rec_id(a[1]); t.depthTexture = rec_id(a[2]); t.motionTexture = rec_id(a[3]); t.outputTexture = rec_id(a[4]);
        t.jitterOffsetX = rec_fv(a[5]); t.jitterOffsetY = rec_fv(a[6]); t.motionVectorScaleX = rec_fv(a[7]); t.motionVectorScaleY = rec_fv(a[8]); t.preExposure = rec_fv(a[9]);
        t.reset = a[10] != 0; t.inputContentWidth = a[11]; t.inputContentHeight = a[12];
    }
    [(id)s encodeToCommandBuffer:cb];
}
// ---------- 獨立佇列（DM_NVN_DLSS_QUEUE，缺省關；參考 nxnative f89d14ef6，MIT） ----------
// MetalFX 的提交可能在呼叫端同步跑一段神經引擎排程（nxnative 讀數 1.1–1.6 ms），編進主命令緩衝時這段時間落在編碼執行緒上。開了之後：
//   主命令緩衝在這裡切開，放大器編進自己的命令緩衝，由自己的執行緒交給自己的 Metal 佇列；主佇列後面的工作在 GPU 上等它。
// 次序用兩個共享事件，值都是求值序號 n：主佇列交完輸入後把 in 推到 n，放大佇列等到才做，做完把 out 推到 n，主佇列等到才繼續。
//   分成兩個事件，是因為出錯時 CPU 要能直接放行 out；同一個事件的話，GPU 之後才補上的較小值會把它蓋回去。
// 放大佇列掛整個 g_res（同 g_q4b）：輸入輸出可能住在回收堆或稀疏堆裡，另列一份清單容易漏。
// 切不開（清除還掛著、遍合併中）、第二佇列的段、Metal 3：走原路，編進主命令緩衝。
static dispatch_queue_t g_dlssq; static id g_dlssq4; static id<MTLSharedEvent> g_dlssq_in, g_dlssq_out;
static _Atomic uint64_t g_dlssq_n; static uint64_t g_dlssq_nocut;
static int dlss_q_on(void) {
    static int on = -1; if (on >= 0) return on;
    on = 0;
    if (!s2a_port_sw(S2A_SW_DLSS_QUEUE) || g_m3) return 0;
    NSError *e = nil;
    g_dlssq4 = m4_queue_new(&e); g_dlssq_in = [g_dev newSharedEvent]; g_dlssq_out = [g_dev newSharedEvent];
    if (!g_dlssq4 || !g_dlssq_in || !g_dlssq_out) { MLOG("【红】 DLSS：建獨立佇列失敗（%s），編進主命令緩衝", e.localizedDescription.UTF8String); return 0; }
    [g_dlssq4 addResidencySet:g_res];
    g_dlssq = dispatch_queue_create("dm.nvn.dlss", s2a_qos_queue_attr(DISPATCH_QUEUE_SERIAL, S2A_QOS_ENCODE));
    MLOG("DLSS：MetalFX 走獨立佇列");
    return on = 1;
}
static void dlss_q_drain(void) { if (g_dlssq) hl_dispatch_sync(g_dlssq, ^{}); }
static void dlss_q_done(uint64_t n) { if (g_dlssq_out.signaledValue < n) g_dlssq_out.signaledValue = n; }
// 安全停 / 收局：兩邊還在等的都放掉（mtl_gpu_waits_release）
static void dlss_q_release(void) {
    uint64_t n = atomic_load(&g_dlssq_n); if (!n) return;
    if (g_dlssq_in.signaledValue < n) g_dlssq_in.signaledValue = n;
    dlss_q_done(n);
}
// 編碼執行緒放 RO_FX_Q 時呼叫（沒有編碼執行緒時提交執行緒直接呼叫）：a[0..13] 同 dlss_fx_run，a[14] 求值序號
static void dlss_q_run(const uint64_t *a) {
    if (mtl_gpu_halted()) return;
    typedef struct { uint64_t a[15]; } args_t; args_t p; memcpy(&p, a, sizeof p);
    const uint64_t n = a[14], f = atomic_load(&g_cur_frame);
    NSMutableArray *keep = [NSMutableArray arrayWithCapacity:5]; for (int i = 0; i < 5; i++) if (a[i]) [keep addObject:rec_id(a[i])];
    dispatch_async(g_dlssq, ^{ @autoreleasepool {
        static id al[4]; static uint64_t used[4];   // 只有這條佇列碰
        if (!gpu_go()) { dlss_q_done(n); return; }
        if (@available(macOS 26.0, iOS 26.0, *)) {
        int i = (int)(n % 4);
        if (!al[i] || g_dlssq_out.signaledValue < used[i]) al[i] = m4_alloc_new(@"nvn-mtl MetalFX allocator", NULL);   // 舊的還在飛：由它的完成回呼持有到做完
        id alloc = al[i], cb = [g_dev newCommandBuffer];
        if (!alloc || !cb) MDIE("DLSS: no command buffer for the MetalFX queue");
        used[i] = n;
        m4_begin_on(cb, alloc);
        dlss_fx_run(cb, p.a);
        [cb endCommandBuffer];
        double sub = gpu_tag_begin(f);
        id o = fb_new();
        fb_add(o, ^(id fb) {
            (void)keep; (void)alloc;
            gpu_tag_done(f, 0, sub, [fb GPUStartTime], [fb GPUEndTime]);   // 主佇列這段時間在等它，和主佇列記在同一條時間線
            NSError *err = [fb error]; if (!err) return;
            atomic_store(&g_last_commit_error, 1); atomic_fetch_add(&g_commit_error_n, 1);
            if (!mtl_gpu_cb_error(err, "MetalFX", n)) MLOG("【红】 DLSS：獨立佇列的命令緩衝出錯：%s", err.description.UTF8String);
            dlss_q_done(n);
        });
        [g_dlssq4 waitForEvent:g_dlssq_in value:n];
        m4_commit_to(g_dlssq4, cb, o);
        [g_dlssq4 signalEvent:g_dlssq_out value:n];
        }
    } });
    [g_q4 waitForEvent:g_dlssq_out value:n];
}
// 切開主命令緩衝、把這次求值排進獨立佇列。0 = 做不到，呼叫端編進主命令緩衝
static int dlss_q_submit(const uint64_t a[15]) {
    if (!dlss_q_on() || g_xq_tgt) return 0;
    if (!sub_cut_now()) { g_dlssq_nocut++; RED_ONCE(221, "DLSS：主命令緩衝在這裡切不開，這次編進主命令緩衝"); return 0; }
    uint64_t p[15]; memcpy(p, a, sizeof p); p[14] = atomic_fetch_add(&g_dlssq_n, 1) + 1;
    rec_signal(g_dlssq_in, p[14]);
    sub_held();
    if (rec_on()) { rec_t *r = rec_put(RO_FX_Q, 5); memcpy(r->a, p, sizeof p); for (int i = 0; i < 5; i++) r->a[i] = rec_obj(rec_id(p[i])); }
    else dlss_q_run(p);
    return 1;
}
// 这张图满足放大器要的用途（读 / 写 / 渲染目标），不满足就升级（tex_upgrade：同格式同尺寸新建、拷内容、换进序号表）
static id<MTLTexture> dlss_usage(const tex_t *t, id<MTLTexture> m, MTLTextureUsage need) { return (m.usage & need) == need ? m : tex_upgrade(t, m, need & ~m.usage, m.pixelFormat); }
static void dlss_eval(const p_dlss *d, uint32_t size) {
    (void)size;
    const tex_t *tc = d->tex[DLT_COLOR], *to = d->tex[DLT_OUTPUT], *td = d->tex[DLT_DEPTH], *tm = d->tex[DLT_MOTION];
    id<MTLTexture> c = tc ? tex_mtl(tc) : nil, o = to ? tex_mtl(to) : nil, dp = td ? tex_mtl(td) : nil, mv = tm ? tex_mtl(tm) : nil;
    PD("L %llu dlss color=%llu depth=%llu motion=%llu output=%llu in=%dx%d jitter=%g,%g mv=%g,%g reset=%d index=%d", g_stat_pass, tc ? (unsigned long long)tc->serial : 0ull,
       td ? (unsigned long long)td->serial : 0ull, tm ? (unsigned long long)tm->serial : 0ull, to ? (unsigned long long)to->serial : 0ull, d->in_w, d->in_h,
       d->jitter[0], d->jitter[1], d->mv_scale[0], d->mv_scale[1], d->reset, d->index);
    // 内部分辨率放大（S2A_RES_SCALE > 1）：下面按存储尺寸配 MetalFX（输入内容尺寸、输出尺寸），四张图里被放大过的先退回原尺寸（游戏自己做放大的画面不再叠一层倍率）
    if (rs_up_on()) {
        #define DLSS_RS_BACK(m, tx) if (m && rs_state(m) == RS_SCALED) { rs_rescale(m, 0, "DLSS 求值读写"); m = tex_mtl(tx); }
        DLSS_RS_BACK(c, tc) DLSS_RS_BACK(o, to) DLSS_RS_BACK(dp, td) DLSS_RS_BACK(mv, tm)
        #undef DLSS_RS_BACK
    }
    if (!c || !o || !dp || !mv) { g_dlss_skips++; RED_ONCE(146, "DLSS：求值缺图（色 %d 出 %d 深 %d 动 %d），这一遍不做", c != nil, o != nil, dp != nil, mv != nil); return; }
    for (int k = 0; k < DLT_N; k++) if (d->has_view[k] && (d->view[k].set_levels || d->view[k].set_layers || d->view[k].set_format)) {
        static int once; if (!once++) MLOG("【红】 DLSS：第 %d 张图带视图（层级 / 层 / 格式），MetalFX 用整张图的第 0 级", k); break; }
    for (int k = 0; k < 5; k++) if (d->base[k][0] || d->base[k][1]) {
        static int once; if (!once++) MLOG("【红】 DLSS：子矩形起点 %d,%d（第 %d 项）不是原点，MetalFX 从原点读写", d->base[k][0], d->base[k][1], k); break; }
    // 内容尺寸：子矩形大小（0 = 输入图的游戏尺寸），换到存储尺寸（满屏放宽 / 内部分辨率会改存储，与 copy_t2t 同口径）
    NSUInteger gw = d->in_w > 0 ? (NSUInteger)d->in_w : tc->d.width, gh = d->in_h > 0 ? (NSUInteger)d->in_h : tc->d.height;
    NSUInteger cw = MIN(c.width, (NSUInteger)llround((double)gw * c.width / MAX(tc->d.width, 1u))), ch = MIN(c.height, (NSUInteger)llround((double)gh * c.height / MAX(tc->d.height, 1u)));
    if (d->out_w > 0 && d->out_h > 0 && ((NSUInteger)d->out_w < o.width || (NSUInteger)d->out_h < o.height)) {
        static int once; if (!once++) MLOG("【红】 DLSS：网络输出 %dx%d 小于输出图 %lux%lu，MetalFX 写满整张输出图", d->out_w, d->out_h, (unsigned long)o.width, (unsigned long)o.height); }
    NvDlss *f = dlss_scaler(d, c, dp, mv, o, cw, ch);
    if (!f) { g_dlss_skips++; return; }
    id<MTLFXTemporalScalerBase> ts = f->spatial ? nil : f->scaler; id<MTLFXSpatialScalerBase> ss = f->spatial ? f->scaler : nil;
    c = dlss_usage(tc, c, ts ? ts.colorTextureUsage : ss.colorTextureUsage);
    o = dlss_usage(to, o, ts ? ts.outputTextureUsage : ss.outputTextureUsage);
    if (ts) { dp = dlss_usage(td, dp, ts.depthTextureUsage); mv = dlss_usage(tm, mv, ts.motionTextureUsage); }
    zskip_del(to->serial);
    pkg_gpu_wrote(to, 0, 0, 1, 0, 0, (uint32_t)to->d.width, (uint32_t)to->d.height);
    if (g_wd > 0) { hl_mutex_lock(&g_wd_mu); s2a_widen_gpu_wrote((uint32_t)to->serial, (uint32_t)tc->serial); pthread_mutex_unlock(&g_wd_mu); }
    uint64_t a[15] = {0};
    a[0] = (uint64_t)(__bridge void *)f->scaler; a[1] = (uint64_t)(__bridge void *)c; a[2] = (uint64_t)(__bridge void *)(ts ? dp : nil); a[3] = (uint64_t)(__bridge void *)(ts ? mv : nil); a[4] = (uint64_t)(__bridge void *)o;
    a[5] = rec_f(d->jitter[0]); a[6] = rec_f(d->jitter[1]); a[7] = rec_f(d->mv_scale[0]); a[8] = rec_f(d->mv_scale[1]); a[9] = rec_f(d->pre_exposure);
    a[10] = d->reset; a[11] = cw; a[12] = ch; a[13] = f->spatial;
    if (!ts || !dlss_q_submit(a)) {
        // 前一侧的全屏障：一个空的拷贝编码器（开时等此前全部工作、关时让此后全部等它），MetalFX 的编码器排在它之后
        rp_flush(); (void)blit(); enc_close_blit();
        if (rec_on()) {   // 编码线程：放大器与四张图由记录持有到调用完
            rec_t *r = rec_put(RO_FX, 5); memcpy(r->a, a, sizeof a);
            for (int i = 0; i < 5; i++) r->a[i] = rec_obj(rec_id(a[i]));
        } else { dlss_q_drain(); dlss_fx_run(g_cb, a); }
    }
    // 后一侧：下一个编码器开时做全屏障（不按放宽的上一遍结尾算），也不沿用「上一编码器已全屏障」的证明
    g_last_end_relaxed = 0; main_barrier_reset();
    g_dlss_evals++;
}
