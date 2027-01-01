// Indirect draws: the kinds Metal does not take, 8-bit indices, indirect counts (masked or GPU-encoded, DM_NVN_MDI_ICB), baseInstance.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Indirect draws Metal cannot take as they are ----------
// Quads and triangle fans (DrawArraysIndirect), and indexed quads / fans / 8-bit indices (DrawElementsIndirect). The {count, instances, first, ...} record is usually written by the GPU earlier
// in the frame (Hyrule Warriors: Age of Calamity draws GPU-driven effects as indirect quads in its first battle), so the CPU cannot expand it at replay. A compute pass converts each record into
// MTLDrawIndexedPrimitivesIndirectArguments in the frame arena, and the draw becomes an indexed indirect draw: arrays index the shared g_quad_ib / g_fan_ib with first as the base vertex,
// indexed ones are expanded into a 32-bit list of at most IXC_CAP indices. The compute pass cannot run inside a render pass. When the first such draw is met, ixc_run converts it and every
// such draw after it up to the next buffer write outside a render pass (copy, update / fill, texture → buffer, dispatch: they bump g_wr_epoch), so each record is read after its last writer
// and the later draws find their conversion. Only a draw met inside an open render pass with no conversion yet splits that pass.
#define IXC_MAX 512
#define IXC_CAP (3 * 16384)
typedef struct { uint64_t ind, ibuf; int32_t prim, itype; uint64_t args, ixb; uint32_t ixlen; } ixc_ent;   // args 0: the record could not be converted
static ixc_ent g_ixc[IXC_MAX]; static int g_ixc_n; static uint64_t g_ixc_epoch, g_ixc_sub, g_ixc_runs, g_ixc_splits;
static const char k_ixc_msl[] =
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct ajob { device const uint *rec; device uint *args; uint prim, cap; };\n"   // arrays record {count, instances, first, base instance}; cap: indices in the shared index buffer
"kernel void ixc_arrays(device const ajob *j [[buffer(0)]], uint i [[threadgroup_position_in_grid]]) {\n"
"  if (j[i].prim == 0x40) { device const uint *s = j[i].rec; device uint *d = j[i].args; d[0] = s[0]; d[1] = 1; d[2] = 1; d[3] = 0; d[4] = s[1]; return; }\n"   // NVN2 DrawMeshTasksIndirect {count, first} → MTLDispatchThreadgroupsIndirectArguments {count, 1, 1}, first at word 4 (buffer 29 of the task / mesh draw; nvn_geometry.inc mtk_encode)
"  device const uint *s = j[i].rec; uint n = s[0], c = j[i].prim == 7 ? n / 4 * 6 : n >= 3 ? (n - 2) * 3 : 0;\n"
"  device uint *d = j[i].args; d[0] = min(c, j[i].cap); d[1] = s[1]; d[2] = 0; d[3] = s[2]; d[4] = s[3]; }\n"
"struct ejob { device const uint *rec; device const uchar *ib; device uint *out; device uint *args; uint prim, isz, ilen, cap; };\n"   // elements record {count, instances, first index, base vertex, base instance}; ilen: bytes readable at ib
"kernel void ixc_expand(constant ejob &j [[buffer(0)]], uint i [[thread_position_in_grid]]) {\n"
"  uint n = j.rec[0], m = min(j.prim == 7 ? n / 4 * 6 : j.prim == 6 ? (n >= 3 ? (n - 2) * 3 : 0) : n, j.cap);\n"
"  if (i == 0) { j.args[0] = m; j.args[1] = j.rec[1]; j.args[2] = 0; j.args[3] = j.rec[3]; j.args[4] = j.rec[4]; }\n"
"  if (i >= m) return;\n"
"  uint t = i / 3, c = i % 3, p = j.prim == 7 ? t / 2 * 4 + (c ? c + (t & 1) : 0) : j.prim == 6 ? (c ? t + c : 0) : i, x = j.rec[2] + p;\n"   // quads (q, q+1+h, q+2+h), fans (0, t+1, t+2), as the CPU expansion in draw
"  j.out[i] = (ulong)x * j.isz + j.isz > j.ilen ? 0u : j.isz == 1 ? uint(j.ib[x]) : j.isz == 2 ? uint(((device const ushort *)j.ib)[x]) : ((device const uint *)j.ib)[x]; }\n";
// 录制线程可以在两次提交之间首见另一种间接绘制，不能缓存否定结果。原始列表未走录制时由实际绘制补记。
static unsigned g_indirect_seen;
static inline int indirect_seen(unsigned kind) {
    if (!(g_indirect_seen & kind)) g_indirect_seen |= nvn_cmd_indirect_recorded();
    return (g_indirect_seen & kind) != 0;
}
static int ixc_wanted(const p_draw *dw, const p_draw_idx *di) {
    if (dw) return dw->ind && nvn_indirect_kind(dw->prim, -1) == NVN_INDIRECT_CONVERT;   // and NVN2 DrawMeshTasksIndirect (nvn_geometry.inc mesh_tasks_draw)
    return di->ind && nvn_indirect_kind(di->prim, di->itype) == NVN_INDIRECT_CONVERT;
}
static const ixc_ent *ixc_find(const p_draw *dw, const p_draw_idx *di) {
    if (g_ixc_epoch != g_wr_epoch || g_ixc_sub != g_arena_gen) return NULL;
    uint64_t ind = dw ? dw->ind : di->ind, ib = dw ? 0 : di->ibuf; int prim = dw ? dw->prim : di->prim, it = dw ? -1 : di->itype;
    for (int i = 0; i < g_ixc_n; i++) if (g_ixc[i].ind == ind && g_ixc[i].ibuf == ib && g_ixc[i].prim == prim && g_ixc[i].itype == it) return &g_ixc[i];
    return NULL;
}
static void ixc_take(const p_draw *dw, const p_draw_idx *di) {
    if (g_ixc_n < IXC_MAX && !ixc_find(dw, di)) g_ixc[g_ixc_n++] = (ixc_ent){dw ? dw->ind : di->ind, dw ? 0 : di->ibuf, dw ? dw->prim : di->prim, dw ? -1 : di->itype, 0, 0, 0};
}
// S2Arm #674: k_ixc_msl is compiled from source (newLibraryWithSource). Built at the first such draw (a Switch 2 game's indirect task / mesh draws, in its first 3D scene) it held the
//   submit thread 24-160 ms whenever the system's compile cache missed (the first launch of a new build, or the entry evicted), under 1 ms when it hit. On Switch 2 mtl_init starts the
//   build in the background (ixc_prewarm); the first use waits for it (ixc_ready), so g_ixc_ps / g_ixc_err are written on that queue only and read after the wait. Elsewhere (or before
//   mtl_init) nothing is started and the first use builds as before
static id<MTLComputePipelineState> g_ixc_ps[2]; static NSError *g_ixc_err;
static dispatch_group_t g_ixc_pre;   // the background build, NULL = not started
S2A_HELPER(h_ixc, "ixc", k_ixc_msl);   // registered helper (nvn_helper.h)
static void ixc_build(void) {
    NSError *e = nil; id<MTLLibrary> lib = s2a_helper_lib(&h_ixc, g_dev, &e);
    for (int k = 0; k < 2 && lib; k++) { id<MTLFunction> f = [lib newFunctionWithName:k ? @"ixc_expand" : @"ixc_arrays"]; g_ixc_ps[k] = f ? [g_dev newComputePipelineStateWithFunction:f error:&e] : nil; }
    g_ixc_err = e;
}
static void ixc_prewarm(void) { if (!nvn2_on() || g_ixc_pre) return; g_ixc_pre = dispatch_group_create(); dispatch_group_async(g_ixc_pre, s2a_qos_global(S2A_QOS_SHADER_PREFETCH), ^{ @autoreleasepool { ixc_build(); } }); }
static int ixc_ready(void) { if (g_ixc_pre) hl_group_wait(g_ixc_pre, DISPATCH_TIME_FOREVER); else ixc_build(); return g_ixc_ps[0] && g_ixc_ps[1]; }   // once: ixc_run keeps the table
static void ixc_run(const p_draw *dw, const p_draw_idx *di) {
    g_indirect_seen |= NVN_INDIRECT_CONVERT;
    static id at; static int failed;
    if (failed) return;
    if (!at) { NSError *e = nil;
        if (ixc_ready()) at = rec_table(tab_new(1, 0, 0, &e)); else e = g_ixc_err;
        if (!at) { failed = 1; MLOG("【红】 indirect draw conversion: cannot create the compute pipeline %s (indirect draws of quads / fans / 8-bit indices are skipped)", e.localizedDescription.UTF8String); return; } }
    if (g_ixc_epoch != g_wr_epoch || g_ixc_sub != g_arena_gen || g_ixc_n > IXC_MAX - 8) { g_ixc_n = 0; g_ixc_epoch = g_wr_epoch; g_ixc_sub = g_arena_gen; }
    int n0 = g_ixc_n; ixc_take(dw, di);
    if (g_exec_next && g_ret_n <= 8) {   // Later draws in replay order (current list → callers → the rest of this submission), up to the next buffer write
        fz_cursor cur = fz_cursor_from_exec();
        const uint8_t *q; op_hdr h; const void *a;
        uint64_t ulo[256], uhi[256]; int nu = 0; int ubd = ubd_on();
        for (int guard = 0; guard < 200000 && g_ixc_n < IXC_MAX && fz_next(&cur, &q, &h, &a); guard++) {
            if (h.op == OP_DISPATCH || h.op == OP_COPY_B2B || h.op == OP_CLEAR_BUF || h.op == OP_COPY_T2B) break;
            if (h.op == OP_UPDATE_UB) {
                if (!ubd || nu >= 256) break;
                uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8);
                int hit = 0;
                for (int k = n0; k < g_ixc_n && !hit; k++) {
                    uint64_t isz = g_ixc[k].prim == DM_PRIM_MESH_TASKS ? 8 : g_ixc[k].itype < 0 ? 16 : 20;
                    if (d < g_ixc[k].ind + isz && g_ixc[k].ind < d + n) hit = 1;
                }
                if (hit) break;
                ulo[nu] = d; uhi[nu] = d + n; nu++;
                continue;
            }
            p_draw dt; p_draw_idx it; const p_draw *d = h.op == OP_DRAW ? draw_rec(a, h.size, &dt) : NULL; const p_draw_idx *x = h.op == OP_DRAW_IDX ? draw_idx_rec(a, h.size, &it) : NULL;
            if ((d && ixc_wanted(d, NULL)) || (x && ixc_wanted(NULL, x))) {
                uint64_t ind = d ? d->ind : x->ind;
                uint64_t isz = d ? (d->prim == DM_PRIM_MESH_TASKS ? 8 : 16) : 20;
                int hit = 0;
                for (int k = 0; k < nu && !hit; k++) if (ulo[k] < ind + isz && ind < uhi[k]) hit = 1;
                if (hit) break;
                ixc_take(d, x);
            }
        }
    }
    if (g_enc) { g_ixc_splits++; PD("M %llu indirect draw conversion: render pass split here", g_stat_pass); rp_end(); }
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    int n = g_ixc_n - n0, na = 0; if (n <= 0) return;
    typedef struct { uint64_t rec, args; uint32_t prim, cap; } ajob;
    typedef struct { uint64_t rec, ib, out, args; uint32_t prim, isz, ilen, cap; } ejob;
    id<MTLBuffer> ab; size_t ao = arena_alloc((size_t)n * (32 + sizeof(ajob)), &ab); uint64_t ag = ab.gpuAddress + ao;   // n argument records (32 bytes apart), then the arrays jobs
    ajob *aj = (ajob *)((uint8_t *)ab.contents + ao + (size_t)n * 32);
    id<MTL4ComputeCommandEncoder> ce = enc_c_begin(NULL); enc_c_table(ce, at);
    for (int i = 0; i < n; i++) {
        ixc_ent *e = &g_ixc[n0 + i]; uint64_t rec, ib = 0; void *mb; uint64_t mo; e->args = 0;
        if (!mtl_gpu_addr(e->ind, e->prim == DM_PRIM_MESH_TASKS ? 8 : e->itype < 0 ? 16 : 20, &mb, &mo, &rec)) continue;
        if (e->prim == DM_PRIM_MESH_TASKS) {   // NVN2 DrawMeshTasksIndirect: {count, first} → the indirect mesh arguments and the first workgroup after them (ixc_arrays); no index buffer
            if (rec & 3) continue;
            aj[na++] = (ajob){rec, ag + 32 * (uint64_t)i, DM_PRIM_MESH_TASKS, 0}; e->args = ag + 32 * (uint64_t)i;
        } else if (e->itype < 0) {   // DrawArraysIndirect quads / fans: the shared index buffers, one thread per record
            if (e->prim == 7) quad_ib_make(); else fan_ib_make();
            e->ixb = e->prim == 7 ? g_quad_gpu : g_fan_gpu; e->ixlen = (uint32_t)(e->prim == 7 ? g_quad_ib.length : g_fan_ib.length);
            aj[na++] = (ajob){rec, ag + 32 * (uint64_t)i, (uint32_t)e->prim, e->ixlen / 4}; e->args = ag + 32 * (uint64_t)i;
        } else {   // DrawElementsIndirect: expanded into a 32-bit list, one thread per output index
            if (!mtl_gpu_addr(e->ibuf, 1, &mb, &mo, &ib)) continue;
            id<MTLBuffer> ob; size_t oo = arena_alloc(IXC_CAP * 4 + sizeof(ejob), &ob);
            ejob *j = (ejob *)((uint8_t *)ob.contents + oo + IXC_CAP * 4);
            *j = (ejob){rec, ib, ob.gpuAddress + oo, ag + 32 * (uint64_t)i, (uint32_t)e->prim, e->itype == 0 ? 1u : e->itype == 1 ? 2u : 4u, (uint32_t)MIN(((__bridge id<MTLBuffer>)mb).length - mo, 0xffffffffull), IXC_CAP};
            tab_buf(at, ob, oo + IXC_CAP * 4, 0); [ce setComputePipelineState:g_ixc_ps[1]];
            enc_c_dispatch(ce, MTLSizeMake(IXC_CAP / 64, 1, 1), MTLSizeMake(64, 1, 1));
            e->ixb = ob.gpuAddress + oo; e->ixlen = IXC_CAP * 4; e->args = ag + 32 * (uint64_t)i;
            { static int once; if (!once++) MLOG("indirect indexed draw (primitive %d, %d-byte indices) expanded to 32-bit indices on the GPU, at most %d", e->prim, e->itype == 0 ? 1 : e->itype == 1 ? 2 : 4, IXC_CAP); }
        }
    }
    if (na) { tab_addr(at, ag + (uint64_t)n * 32, 0); [ce setComputePipelineState:g_ixc_ps[0]]; enc_c_dispatch(ce, MTLSizeMake((NSUInteger)na, 1, 1), MTLSizeMake(1, 1, 1)); }
    enc_c_end(ce);
    args_dirty_all();
    if (!g_ixc_runs++) MLOG("indirect draw conversion: first time, %d draws (records for quads / fans / 8-bit indices become indexed indirect arguments in a compute pass before the render pass)", n);
    else if (g_ixc_runs % 3600 == 0) MLOG("indirect draw conversion: %llu times, render pass split %llu times", (unsigned long long)g_ixc_runs, (unsigned long long)g_ixc_splits);
    // DM_NVN_IXCLOG=<n>: logs the first n conversions (record → arguments) once the GPU has run them
    static int lg = -1; if (lg < 0) { const char *v = getenv("DM_NVN_IXCLOG"); lg = v ? atoi(v) : 0; }
    for (int i = 0; i < n && lg > 0; i++) { const ixc_ent *e = &g_ixc[n0 + i]; if (!e->args) continue; lg--;
        const uint32_t *src = (const uint32_t *)(uintptr_t)e->ind, *arg = (const uint32_t *)((const uint8_t *)ab.contents + ao + 32 * (size_t)i);
        int prim = e->prim, it = e->itype; unsigned long long fr = (unsigned long long)atomic_load(&g_cur_frame), pass = g_stat_pass, splits = g_ixc_splits; id<MTLBuffer> keep = ab;
        [g_commit_blocks addObject:^{ (void)keep; MLOG("indirect draw conversion frame %llu pass %llu: primitive %d index type %d record %u,%u,%u,%u → arguments %u,%u,%u,%d,%u (splits so far %llu)", fr, pass, prim, it, src[0], src[1], src[2], src[3], arg[0], arg[1], arg[2], (int)arg[3], arg[4], splits); }]; }
}
// Before a render pass opens (rp_begin_ex_), look ahead within the same target set for the first uncovered indirect draw needing ixc_run so it batch-converts up front and
//   avoids splitting the render pass mid-way. Same OP_UPDATE_UB overlap guard as ixc_run.
static void ixc_prefetch(void) {
    if (!indirect_seen(NVN_INDIRECT_CONVERT)) return;
    if (!g_exec_next || g_ret_n > 8 || g_hoist_n || g_defer_nact || g_fz.active) return;
    fz_cursor cur = fz_cursor_from_exec();
    const uint8_t *q; op_hdr h; const void *a;
    uint64_t ulo[256], uhi[256]; int nu = 0; int ubd = ubd_on();
    for (int guard = 0; guard < 16384 && fz_next(&cur, &q, &h, &a); guard++) {
        if (h.op == OP_DISPATCH || h.op == OP_COPY_B2B || h.op == OP_CLEAR_BUF || h.op == OP_COPY_T2B || h.op == OP_BARRIER || h.op == OP_WAIT_SYNC || h.op == OP_FENCE_SYNC) break;
        if (h.op == OP_SET_RT) {
            p_set_rt rb; const p_set_rt *r = set_rt_rec(a, h.size, &rb);
            if (!r || !rt_same(&R.rt, r)) break;
            continue;
        }
        if (h.op == OP_UPDATE_UB) {
            if (!ubd || nu >= 256) break;
            uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8);
            ulo[nu] = d; uhi[nu] = d + n; nu++;
            continue;
        }
        p_draw dt; p_draw_idx it; const p_draw *d = h.op == OP_DRAW ? draw_rec(a, h.size, &dt) : NULL; const p_draw_idx *x = h.op == OP_DRAW_IDX ? draw_idx_rec(a, h.size, &it) : NULL;
        if ((d && ixc_wanted(d, NULL) && !ixc_find(d, NULL)) || (x && ixc_wanted(NULL, x) && !ixc_find(NULL, x))) {
            uint64_t ind = d ? d->ind : x->ind;
            uint64_t isz = d ? (d->prim == DM_PRIM_MESH_TASKS ? 8 : 16) : 20;
            for (int k = 0; k < nu; k++) if (ulo[k] < ind + isz && ind < uhi[k]) return;
            ubd_land();
            ixc_run(d, x);
            return;
        }
    }
}
// ---------- 8-bit indices written by the GPU earlier in the submission ----------
// Metal has no 8-bit index type, so draw widens 8-bit indices to 16-bit on the CPU at replay. When a buffer write encoded earlier in this submission (copy / update / fill,
// see pend_hits) covers them, the CPU reads the bytes from before that write (Tears of the Kingdom). Those draws are widened on the GPU instead: a compute pass reads the
// 8-bit indices from a 16-byte-aligned address, with the byte shift as a constant (index data may start anywhere), and writes 16-bit ones into the frame arena, which lives
// until the submission completes. As in ixc_run, a compute pass cannot run inside a render pass: the first such draw widens itself and every such draw after it up to the next
// buffer write outside a render pass, so only a draw met inside an open render pass with no widening yet splits it. Draws whose indices no write covers keep the CPU widening.
// Adapted from MacNativeGames' widen_u8_gpu (github.com/ly05010419/MacNativeGames, MIT).
#define WIDE_MAX 256
typedef struct { uint64_t ibuf; int32_t count; uint64_t gpu; } wide_ent;   // gpu: the 16-bit indices in the frame arena (0: not widened)
static wide_ent g_wide[WIDE_MAX]; static int g_wide_n; static uint64_t g_wide_epoch, g_wide_sub, g_wide_runs, g_wide_draws, g_wide_splits;
static const char k_wide_msl[] =
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct wjob { device const uchar *src; device ushort *dst; uint n, shift; };\n"   // src: 16-byte aligned, the indices start shift bytes after it
"kernel void wide_u8(device const wjob &j [[buffer(0)]], uint i [[thread_position_in_grid]]) { if (i < j.n) j.dst[i] = ushort(j.src[j.shift + i]); }\n";   // as the CPU widening (0xff stays 0x00ff)
static int wide_wanted(const p_draw_idx *di) { return !di->ind && di->itype == 0 && di->prim != 6 && di->prim != 7 && di->count > 0 && pend_hits(di->ibuf, (uint64_t)di->count); }
static const wide_ent *wide_find(const p_draw_idx *di) {
    if (g_wide_epoch != g_wr_epoch || g_wide_sub != g_arena_gen) return NULL;
    for (int i = 0; i < g_wide_n; i++) if (g_wide[i].ibuf == di->ibuf && g_wide[i].count == di->count) return &g_wide[i];
    return NULL;
}
static void wide_take(const p_draw_idx *di) { if (g_wide_n < WIDE_MAX && !wide_find(di)) g_wide[g_wide_n++] = (wide_ent){di->ibuf, di->count, 0}; }
S2A_HELPER(h_wide, "wide", k_wide_msl);   // registered helper (nvn_helper.h)
static void wide_run(const p_draw_idx *di) {
    static id<MTLComputePipelineState> ps; static id at; static int failed;
    if (failed) return;
    if (!at) { NSError *e = nil; id<MTLLibrary> lib = s2a_helper_lib(&h_wide, g_dev, &e); id<MTLFunction> f = lib ? [lib newFunctionWithName:@"wide_u8"] : nil;
        ps = f ? [g_dev newComputePipelineStateWithFunction:f error:&e] : nil;
        at = ps ? rec_table(tab_new(1, 0, 0, &e)) : nil;
        if (!at) { failed = 1; MLOG("【红】 8-bit index GPU expansion: cannot create the compute pipeline %s (the CPU expands them as before)", e.localizedDescription.UTF8String); return; } }
    if (g_wide_epoch != g_wr_epoch || g_wide_sub != g_arena_gen || g_wide_n > WIDE_MAX - 8) { g_wide_n = 0; g_wide_epoch = g_wr_epoch; g_wide_sub = g_arena_gen; }
    int n0 = g_wide_n; wide_take(di);
    if (g_exec_next && g_ret_n <= 8) {   // Later draws in replay order (current list → callers → the rest of this submission), up to the next buffer write
        fz_cursor cur = fz_cursor_from_exec();
        const uint8_t *q; op_hdr h; const void *a;
        for (int guard = 0; guard < 200000 && g_wide_n < WIDE_MAX && fz_next(&cur, &q, &h, &a); guard++) {
            if (h.op == OP_DISPATCH || h.op == OP_COPY_B2B || h.op == OP_UPDATE_UB || h.op == OP_CLEAR_BUF || h.op == OP_COPY_T2B) break;
            p_draw_idx it; const p_draw_idx *x = h.op == OP_DRAW_IDX ? draw_idx_rec(a, h.size, &it) : NULL;
            if (x && wide_wanted(x)) wide_take(x);
        }
    }
    int n = g_wide_n - n0; if (n <= 0) return;
    if (g_enc) { g_wide_splits++; PD("M %llu 8-bit index GPU expansion: render pass split here", g_stat_pass); rp_end(); }
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    typedef struct { uint64_t src, dst; uint32_t n, shift; } wjob;
    id<MTLBuffer> jb; size_t jo = arena_alloc((size_t)n * sizeof(wjob), &jb); wjob *jp = (wjob *)((uint8_t *)jb.contents + jo);
    id<MTL4ComputeCommandEncoder> ce = enc_c_begin(NULL); enc_c_table(ce, at); [ce setComputePipelineState:ps];
    for (int i = 0; i < n; i++) {
        wide_ent *e = &g_wide[n0 + i]; void *mb; uint64_t mo, src; e->gpu = 0;
        if (!mtl_gpu_addr(e->ibuf, (uint64_t)e->count, &mb, &mo, &src)) continue;   // the draw reports it (RED_ONCE 22)
        id<MTLBuffer> ob; size_t oo = arena_alloc((size_t)e->count * 2, &ob);
        jp[i] = (wjob){src & ~15ull, ob.gpuAddress + oo, (uint32_t)e->count, (uint32_t)(src & 15)};
        tab_buf(at, jb, jo + (uint64_t)i * sizeof(wjob), 0);
        enc_c_dispatch(ce, MTLSizeMake(((NSUInteger)e->count + 63) / 64, 1, 1), MTLSizeMake(64, 1, 1));
        e->gpu = ob.gpuAddress + oo;
    }
    enc_c_end(ce);
    args_dirty_all();
    g_wide_draws += (uint64_t)n;
    if (!g_wide_runs++) MLOG("8-bit index GPU expansion: first time, %d draws (the indices have GPU-side writes in this submission; a compute pass expands them to 16 bits before the render pass)", n);
    else if (g_wide_runs % 3600 == 0) MLOG("8-bit index GPU expansion: %llu times, %llu draws, render pass split %llu times", (unsigned long long)g_wide_runs, (unsigned long long)g_wide_draws, (unsigned long long)g_wide_splits);
}
// Diagnostic DM_NVN_UBP_CHECK=1: each shadow made from memory (ubp_get) is checked against the GPU. The pass ends, the deferred updates land, the replay waits for the GPU (as an indirect-count
// multi-draw does), and the bytes the draw would have read from the shadow are compared with memory, which now holds exactly what the GPU reads. The draw then goes on as without the shadows
static void mdi_wait(void);
static uint64_t g_ubpk_same, g_ubpk_diff;
static int ubp_check_on(void) { static int v = -1; if (v < 0) { v = getenv("DM_NVN_UBP_CHECK") != NULL; if (v) MLOG("DM_NVN_UBP_CHECK: every uniform shadow made from memory is compared with the GPU's memory after the updates land (slow)"); } return v; }
static void ubp_check(uint64_t lo, uint64_t hi, const uint8_t *sh) {
    ubq_cpu(g_ubp_q);   // the shadow ubp_get just returned is made now (it may not be yet)
    size_t n = (size_t)(hi - lo); uint8_t *tmp = malloc(n); memcpy(tmp, sh, n);
    mdi_wait();
    const uint8_t *m = (const uint8_t *)(uintptr_t)lo; size_t bad = 0, first = 0;
    for (size_t i = 0; i < n; i++) if (tmp[i] != m[i]) { if (!bad++) first = i; }
    if (bad) { g_ubpk_diff++; if (g_ubpk_diff <= 10) MLOG("【红】 uniform shadow check: [%#llx +%zu] differs from the GPU's memory in %zu bytes, first at +%zu (shadow %02x, memory %02x) frame %llu pass %llu",
        (unsigned long long)lo, n, bad, first, tmp[first], m[first], (unsigned long long)atomic_load(&g_cur_frame), g_stat_pass); }
    else g_ubpk_same++;
    if ((g_ubpk_same + g_ubpk_diff) % 2000 == 0) MLOG("uniform shadow check: %llu equal, %llu different", (unsigned long long)g_ubpk_same, (unsigned long long)g_ubpk_diff);
    free(tmp);
}
// Whether this draw needs more from the inline updates deferred in the open pass than the uniform shadows give (see mtl_sub_update): a uniform binding they cover only in part whose rest
// cannot be read from memory (ubp_get; a binding counts only as far as the shader can read it, cb_len), a bindless handle in such a part, or their data read as vertices, indices, indirect
// arguments or a storage buffer. Then the pass ends first and the updates land before the draw, as before
static int ubd_conflict_sh(NvShader *sh, int st) {   // one stage's bindings (encode_args binds the vertex, fragment and compute stages)
    if (!sh->fb_tex) shader_bind_index(sh);
    bind_walk w = {sh->ub_slots, 64};
    for (int i; (i = bind_next(&w)) < sh->rf.nb;) { const nvn_rbind *b = &sh->rf.b[i];
        if (b->kind == NVN_RB_GMEM) { if (ubd_hits(0, UINT64_MAX)) return 1; continue; }   // reads any pool
        if (b->reg >= 16) continue;
        const p_bind_buf *u = b->kind == NVN_RB_SBUFP ? &S.ssbo[st][b->reg] : &S.ubo[st][b->reg];
        if (!u->addr) continue;
        if (b->kind == NVN_RB_CBUF) { uint64_t g, ul = cb_len(sh, b->reg, u->size); const uint8_t *c;
            if (ubd_hits(u->addr, u->addr + ul) && !ubd_covers(u->addr, u->addr + ul)) {
                if (!ubp_get(u->addr, u->addr + ul, &g, &c)) { g_ubp_refused++; return 1; }
                if (ubp_check_on()) { ubp_check(u->addr, u->addr + ul, c); return 1; } } }
        else if (b->kind == NVN_RB_TEXU || b->kind == NVN_RB_TBUFU || b->kind == NVN_RB_IMGU || b->kind == NVN_RB_SAMPU || b->kind == NVN_RB_SBUFU) { uint64_t h = u->addr + (b->n ? 0 : b->off), n = b->n ? 8ull * b->n : b->kind == NVN_RB_SBUFU ? 8 : 4; uint64_t g; const uint8_t *c;   // an array: its handles at 8k
            if (ubd_hits(h, h + n) && !ubd_covers(h, h + n) && !ubp_get(h, h + n, &g, &c)) { g_ubp_refused++; return 1; }
            if (b->pair && b->pair_reg < 16 && S.ubo[st][b->pair_reg].addr) { uint64_t h2 = S.ubo[st][b->pair_reg].addr + b->pair_off;   // the handle's other word (ubo_packed)
                if (ubd_hits(h2, h2 + 4) && !ubd_covers(h2, h2 + 4) && !ubp_get(h2, h2 + 4, &g, &c)) { g_ubp_refused++; return 1; } } }
        else if (b->kind == NVN_RB_SBUFP || b->kind == NVN_RB_UBOP) { if (ubd_hits(u->addr, u->addr + (u->size ? u->size : 1))) return 1; } }
    return 0;
}
static int ubd_conflict(NvProg *pr, const p_draw *dw, const p_draw_idx *di) {
    for (int s_ = 0; s_ < 16; s_++) if (S.vbuf[s_].address && ubd_hits(S.vbuf[s_].address, S.vbuf[s_].address + S.vbuf[s_].size)) return 1;
    if (di && di->ibuf && ubd_hits(di->ibuf, di->ibuf + (uint64_t)di->count * 4)) return 1;
    uint64_t ind = dw ? dw->ind : di ? di->ind : 0; if (ind && ubd_hits(ind, ind + 32)) return 1;
    for (int st = 0; pr && st < 2; st++) if (pr->sh[st] && ubd_conflict_sh(pr->sh[st], st)) return 1;
    return 0;
}
// The same for a dispatch: updates kept past their pass (DM_NVN_UB_LAZY) land before a dispatch that reads or writes their memory through a storage buffer or its indirect arguments, or reads a
// part of a uniform binding the shadows cannot give (else they would land after it, at the next copy into the encoder it shares, dispatch_enc). Uniform reads they cover take shadows (encode_args)
static int ubd_conflict_cs(NvShader *cs, uint64_t ind) { return (ind && ubd_hits(ind, ind + 12)) || ubd_conflict_sh(cs, 5); }
// Draws of an indirect-count multi-draw (hle_nvn.c nvnCommandBufferMultiDrawElementsIndirectCount): draw i is made only while i < the u32 count the game's GPU culling wrote earlier in the
// submission. Metal cannot skip draws by a count in GPU memory. Most such draws are masked on the GPU (mdx_run below); the rest (quads, fans and 8-bit indices, whose records ixc_run
// converts, and records or counts in no Metal buffer) wait here: before the first such draw after GPU writes (a dispatch, copy, update or fill since the last wait, g_wr_epoch; or a new
// submission) the replay ends the render pass, commits what it has encoded and waits for it, then reads the count on the CPU; later draws of the group use the same value
static id<MTLSharedEvent> g_mdi_ev; static uint64_t g_mdi_v, g_mdi_waits, g_mdi_epoch = ~0ull, g_mdi_sub, g_mdi_addr; static uint32_t g_mdi_count;
static void mdi_wait(void) {
    rp_end(); ubd_land();
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    up_flush(); res_commit();
    if (!g_mdi_ev) g_mdi_ev = [g_dev newSharedEvent];
    if (g_m3) { rec_commit_m3(g_cb, nil, g_mdi_ev, ++g_mdi_v, 1); rec_drain(); }   // the CPU waits on the event: the signal must be on the queue first
    else {
        [g_cb endCommandBuffer];
        rec_commit(g_cb, nil);
        rec_signal(g_mdi_ev, ++g_mdi_v); rec_drain();
    }
    int mdi_hr = s2a_core_hl_begin(); BOOL mdi_ok = [g_mdi_ev waitUntilSignaledValue:g_mdi_v timeoutMS:10000]; s2a_core_hl_end(mdi_hr);   // hl:raw 等 GPU 事件，两头放 / 取核
    if (!mdi_ok) RED_ONCE(97, "indirect-count multi-draw: the GPU did not finish within 10 s; the count is read anyway");
    main_barrier_reset();
    if (g_m3) g_cb = rec_cb_new();
    else {
        g_cb = rec_cb_new();
        [g_cb beginCommandBufferWithAllocator:g_alloc4[g_alloc_cur]];
    }
    if (!g_mdi_waits++) MLOG("indirect-count multi-draw: first wait for the GPU-written count at frame %llu pass %llu", (unsigned long long)atomic_load(&g_cur_frame), g_stat_pass);
}
static uint32_t mdi_count(uint64_t cnt) {
    if (cnt != g_mdi_addr || g_mdi_epoch != g_wr_epoch || g_mdi_sub != g_sub_serial) {
        if (g_mdi_epoch != g_wr_epoch || g_mdi_sub != g_sub_serial) { mdi_wait(); g_mdi_epoch = g_wr_epoch; g_mdi_sub = g_sub_serial; }
        uint32_t v = 0;
        const uint8_t *hc = nvn_host_ptr(cnt, 4); if (hc) memcpy(&v, hc, 4);
        else RED_ONCE(98, "indirect-count multi-draw: the count at %#llx is in an unmapped page of a sparse pool, nothing drawn", (unsigned long long)cnt);
        g_mdi_addr = cnt; g_mdi_count = v;
    }
    return g_mdi_count;
}
static int mdi_live(uint64_t cnt, int i) { return (uint32_t)i < mdi_count(cnt); }
// ---------- Indirect-count multi-draws masked on the GPU ----------
// The wait above held the submitting thread for the GPU at every GPU-driven pass: in Monster Hunter Rise's Kamura Village, 14 of the 20 ms a submission took on an iPhone were that wait
// (6 ms of work), and the game ran at 36–54 fps. Instead a compute pass copies each such draw's record into the frame arena, or zeros for a draw past the count, and the draw reads the copy:
// past the count it draws nothing, and the CPU never waits. As in ixc_run, a compute pass cannot run inside a render pass: at the first such draw with no copy yet, mdx_run copies it and every
// such draw after it in replay order up to the next write that could change a record or count (a dispatch, copy, fill or texture → buffer copy, which bump g_mdx_epoch; a uniform update only
// when it covers one: g_mdx_stop), so only a draw met inside an open render pass splits it. Copies are found by record and count address in an open-addressing table, valid for one g_mdx_tag
// (Kamura Village draws the same records with two counts between the same writes: keyed by the record alone, the second multi-draw found no copy and waited for the GPU each frame)
#define MDX_SLOTS 16384   // a power of two; a scan fills at most a quarter
typedef struct { uint64_t ind, cnt, out, tag; uint32_t id; } mdx_ent;   // out: GPU address of the copy, 0 when the record or count is in no Metal buffer (those draws wait, mdi_live)
static const p_multi_draw *g_mdx_range;   // only while draw_multi replays a range through the GPU mask: mdx_run takes the range's later draws instead of looking ahead
static mdx_ent g_mdx[MDX_SLOTS]; static int g_mdx_n; static uint64_t g_mdx_tag = 1, g_mdx_ep = ~0ull, g_mdx_sub, g_mdx_runs, g_mdx_splits, g_mdx_draws, g_mdx_fast; static const uint8_t *g_mdx_stop;
#include "nvn_mdx_msl.h"   // k_mdx_msl: the copy-and-clamp kernel (graphics/nvn/tests/t_nvn_icl.m runs it)
// #2320 安全阀：间接绘制的参数在 GPU 上夹紧（同 mdx 的拷贝核，mdx_mask）。参数是 GPU 写的、CPU 看不到，一笔坏参数（Nintendo Switch Sports 的几何着色器把下标写过界，
//   盖到下一笔的参数上：索引数 2274 万 × 实例数 2261 万）让 GPU 一直画不完：Mac 出帧停住、iOS 被看门狗复位。夹紧规则：索引数不超过索引缓冲所在存储剩下的长度（减起始索引）；
//   一笔超过 2^28 个顶点（索引数 × 实例数）当坏参数，画成空。不静默：每次夹紧 GPU 记一笔（g_icl_st），每 300 帧报一行【黄】点名是哪笔（icl_report）；
//   夹紧只挡症状，根因（谁把参数写坏）照查。DM_NVN_IND_CLAMP=0 关（普通间接绘制照旧直接读游戏的参数，对照用）
static int icl_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_NVN_IND_CLAMP"); v = !(e && !strcmp(e, "0")); if (!v) MLOG("DM_NVN_IND_CLAMP=0: indirect draw arguments are not clamped"); } return v; }
enum { ICL_INFO = 4096 };
typedef struct { uint64_t ind, ib, frame, pass; } icl_info;
static icl_info g_icl_info[ICL_INFO]; static uint32_t g_icl_id;   // job id → the draw it copied (ring; the GPU writes the ids it clamped into g_icl_st)
static id<MTLBuffer> g_icl_st; static uint32_t g_icl_seen; static uint64_t g_icl_total;   // [0] clamps so far, [1..64] the last ids clamped (shared storage)
static uint64_t icl_st_gpu(void) {
    if (!g_icl_st) { g_icl_st = [g_dev newBufferWithLength:65 * 4 options:MTLResourceStorageModeShared]; if (!g_icl_st) return 0; memset(g_icl_st.contents, 0, 65 * 4); res_add(g_icl_st); }
    return g_icl_st.gpuAddress;
}
// Every 300 frames (with fb_report): the clamps since the last report, each named by its arguments' and index buffer's addresses and where it was copied (frame, pass); a yellow line, not red
static void icl_report(uint64_t frame) {
    if (!g_icl_st) return;
    const uint32_t *st = (const uint32_t *)g_icl_st.contents; uint32_t n = __atomic_load_n(&st[0], __ATOMIC_RELAXED);
    if (n == g_icl_seen) return;
    uint32_t d = n - g_icl_seen; g_icl_total += d;
    char line[640]; int at = 0;
    for (uint32_t k = n - (d < 4 ? d : 4); k != n && at < (int)sizeof line - 96; k++) { uint32_t id = st[1 + (k & 63u)]; const icl_info *f = &g_icl_info[id % ICL_INFO];
        at += snprintf(line + at, sizeof line - (size_t)at, "%s args %#llx index buffer %#llx (frame %llu pass %llu)", at ? ";" : "", (unsigned long long)f->ind, (unsigned long long)f->ib, (unsigned long long)f->frame, (unsigned long long)f->pass); }
    g_icl_seen = n;
    MLOG("【黄】 indirect draw arguments clamped on the GPU up to frame %llu: %u draws (%llu in all; more than 2^28 vertices drawn as nothing, or indices past the index buffer cut) — last: %s",
         (unsigned long long)frame, d, (unsigned long long)g_icl_total, line);
}
static int mdx_wanted(const p_draw *dw, const p_draw_idx *di) {   // indirect-count multi-draws, and (the clamp, icl_on) every other indirect draw
    return dw ? (dw->mdi_cnt || (icl_on() && dw->ind && !dw->tfc)) && !ixc_wanted(dw, NULL) : (di->mdi_cnt || (icl_on() && di->ind)) && !ixc_wanted(NULL, di); }
static const uint8_t *g_mdx_pre_recs[64];
static int g_mdx_pre_n, g_mdx_pre_rem;
static uint64_t g_mdx_pre_ep = ~0ull, g_mdx_pre_sub;
static int g_mdx_pre_active;
static mdx_ent *mdx_slot(uint64_t ind, uint64_t cnt) {   // its entry in this tag, or the free slot for it
    for (uint64_t h = ((ind ^ cnt * 0xD6E8FEB86659FD93ull) * 0x9E3779B97F4A7C15ull) >> 50;; h = (h + 1) & (MDX_SLOTS - 1)) { mdx_ent *e = &g_mdx[h]; if (e->tag != g_mdx_tag || (e->ind == ind && e->cnt == cnt)) return e; }
}
static int mdx_find(uint64_t ind, uint64_t cnt, uint64_t *out) {   // → 1 when mdx_run has taken this draw (*out: its copy, or 0)
    if (g_mdx_ep != g_mdx_epoch || g_mdx_sub != g_arena_gen) return 0;
    const mdx_ent *e = mdx_slot(ind, cnt); if (e->tag != g_mdx_tag) return 0;
    *out = e->out; return 1;
}
typedef struct { mdx_ent *e; uint32_t i, words; uint64_t ib; uint32_t isz; } mdx_qent;   // ib / isz: the draw's index buffer and index size (0: not indexed), for the clamp
S2A_HELPER(h_mdx, "mdx", k_mdx_msl);   // registered helper (nvn_helper.h)
static int mdx_pipe(id<MTLComputePipelineState> *pso, id *ato) {
    static id<MTLComputePipelineState> ps; static id at; static int failed;
    if (failed) return 0;
    if (!at) { NSError *e = nil; id<MTLLibrary> lib = s2a_helper_lib(&h_mdx, g_dev, &e); id<MTLFunction> f = [lib newFunctionWithName:@"mdx_mask"];
        ps = f ? [g_dev newComputePipelineStateWithFunction:f error:&e] : nil;
        at = ps ? rec_table(tab_new(1, 0, 0, &e)) : nil;
        if (!at) { failed = 1; MLOG("【红】 indirect-count multi-draw masking: cannot create the compute pipeline %s (those draws wait for the GPU)", e.localizedDescription.UTF8String); return 0; } }
    *pso = ps; *ato = at; return 1;
}
static void mdx_emit_q(mdx_qent *q, int nq, int prepass) {
    if (!nq) return;
    id<MTLComputePipelineState> ps; id at;
    if (!mdx_pipe(&ps, &at)) return;
    if (g_enc) { g_mdx_splits++; PD("M %llu indirect-count multi-draw masking: render pass split here", g_stat_pass); rp_end(); }
    if (prepass && g_nubd) ubd_land_compute();
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    typedef struct { uint64_t rec, cnt, out, st; uint32_t i, words, id, pad; uint64_t lim; } mjob;   // as k_mdx_msl's mjob
    int nj = (nq + 63) & ~63;
    id<MTLBuffer> ab; size_t ao = arena_alloc((size_t)nj * sizeof(mjob) + (size_t)nq * 32, &ab);   // the jobs (padded to whole threadgroups), then the copies 32 bytes apart
    mjob *j = (mjob *)((uint8_t *)ab.contents + ao); uint64_t og = ab.gpuAddress + ao + (uint64_t)nj * sizeof(mjob);
    memset(j, 0, (size_t)nj * sizeof(mjob));
    uint64_t st = icl_on() ? icl_st_gpu() : 0;
    for (int k = 0; k < nq; k++) { mdx_ent *e = q[k].e; void *mb; uint64_t mo, rg, cg = 0, lim = 0;
        if (!mtl_gpu_addr(e->ind, 4 * q[k].words, &mb, &mo, &rg) || (e->cnt && !mtl_gpu_addr(e->cnt, 4, &mb, &mo, &cg))) continue;   // cnt 0: a plain indirect draw (always live)
        if (q[k].ib && mtl_gpu_addr(q[k].ib, 1, &mb, &mo, &(uint64_t){0})) lim = (((__bridge id<MTLBuffer>)mb).length - mo) / q[k].isz;   // indices the index buffer's storage holds from it
        uint32_t id = g_icl_id++; g_icl_info[id % ICL_INFO] = (icl_info){e->ind, q[k].ib, atomic_load(&g_cur_frame), g_stat_pass + 1};
        e->out = og + 32 * (uint64_t)k; e->id = id; j[k] = (mjob){rg, cg, e->out, st, q[k].i, q[k].words, id, 0, lim}; }
    id ce = enc_c_begin(NULL); enc_c_table(ce, at); tab_buf(at, ab, ao, 0); [ce setComputePipelineState:ps];
    enc_c_dispatch(ce, MTLSizeMake((NSUInteger)nj / 64, 1, 1), MTLSizeMake(64, 1, 1));
    enc_c_end(ce);
    args_dirty_all();
    g_mdx_draws += (uint64_t)nq;
    if (!g_mdx_runs++) MLOG("indirect-count multi-draw masking: first time, %d draws (their records are copied on the GPU, zeros past the count, before the render pass)", nq);
    else if (g_mdx_runs % 3600 == 0) MLOG("indirect-count multi-draw masking: %llu times, %llu draws (%llu encoded alone, mdx_next), render pass split %llu times; waits for the GPU-written count %llu",
                                          (unsigned long long)g_mdx_runs, (unsigned long long)g_mdx_draws, (unsigned long long)g_mdx_fast, (unsigned long long)g_mdx_splits, (unsigned long long)g_mdi_waits);
}
// ---- 间接计数多重绘制的 GPU 编码（间接命令缓冲）：OP_MULTI_DRAW 整段由一次计算派发编成命令，回放只记一条「执行」。----
//   原路（mdx_run 遮罩）每笔都要记一条间接绘制，上限几千笔、实际几百笔的场景里提交线程、编码线程和 GPU 都在走空绘制。
//   管线要带 supportIndirectCommandBuffers：另建一份、按精确管线的键单放（不改 pso_key，预热清单 / 种子 / 归档不变），后台编，编好前照旧遮罩。
//   走不了的一律退回遮罩：Metal 3、四边形 / 扇 / 8 位索引、按绘制各有驱动段的（binst_need）、拉取 / 合并 / 特化管线、延迟回放、放不下的。
//   DM_NVN_MDI_ICB=0 关（对照用）
enum { ICBX_MIN = 8, ICBX_CMDS = 16384, ICBX_SLOTS = 4, ICBX_RANGES = 128, ICBX_ENTS = 32, ICBX_PROGS = 64, ICBX_PSOS = 64 };
typedef struct { uint64_t icb, rec, cnt, range, st, ib, lim, stride; uint32_t loc, max_n, prim, itype, id, pad; } icbx_job;   // as k_icbx_msl's xjob
_Static_assert(sizeof(icbx_job) == 88, "icbx_job must match k_icbx_msl's xjob");
typedef struct { __strong id<MTLIndirectCommandBuffer> icb; __strong id<MTLBuffer> args; uint64_t sub; uint32_t cmds, ranges; _Atomic int busy; } icbx_slot;   // args: 128 bytes a range, its job then {start, count} at 112
typedef struct { const uint8_t *rec; uint64_t ep, sub, range; icbx_slot *s; } icbx_ent;
static icbx_slot g_icbx_slot[ICBX_SLOTS]; static icbx_slot *g_icbx_cur; static icbx_ent g_icbx_ent[ICBX_ENTS]; static uint32_t g_icbx_nent;
static const void *g_icbx_prog[ICBX_PROGS];   // programs whose pipeline of this kind is built (compared only, never followed)
static int g_icbx_try, g_icbx_rej, g_icbx_done, g_icbx_last; static const icbx_ent *g_icbx_now;   // draw_multi ↔ draw: this range is to be executed; it cannot be; it was; the last one was
static uint64_t g_icbx_runs, g_icbx_max;
static int icbx_on(void) { return s2a_port_sw(S2A_SW_MDI_ICB) && !g_m3; }
static int icbx_ok(const p_multi_draw *m) {
    if (!icbx_on() || !m->cnt || m->max < ICBX_MIN || m->max > ICBX_CMDS || m->itype == 0 || m->itype > 2 || m->stride < (m->itype < 0 ? 16 : 20) || (m->stride & 3) || passdump()) return 0;
    return m->prim == 0 || m->prim == 1 || m->prim == 3 || m->prim == 4 || m->prim == 5;
}
static const void **icbx_prog(const void *pr) { return &g_icbx_prog[((uintptr_t)pr >> 4) * 0x9E3779B97F4A7C15ull >> 58]; }
S2A_HELPER(h_icbx, "icbx", k_icbx_msl);
static icbx_slot *icbx_take(uint32_t n) {   // room for n commands in this submission's command buffer; NULL: masked instead
    if (g_icbx_cur && g_icbx_cur->sub == g_sub_serial) return g_icbx_cur->cmds + n <= ICBX_CMDS && g_icbx_cur->ranges < ICBX_RANGES ? g_icbx_cur : NULL;
    if (!g_commit_blocks) return NULL;
    icbx_slot *s = NULL;
    for (int i = 0; i < ICBX_SLOTS && !s; i++) if (!atomic_load_explicit(&g_icbx_slot[i].busy, memory_order_acquire)) s = &g_icbx_slot[i];
    if (!s) return NULL;   // every one still read by the GPU
    if (!s->icb) {
        MTLIndirectCommandBufferDescriptor *d = [MTLIndirectCommandBufferDescriptor new];
        d.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed; d.inheritPipelineState = YES; d.inheritBuffers = YES; d.maxVertexBufferBindCount = 0; d.maxFragmentBufferBindCount = 0;
        id<MTLIndirectCommandBuffer> c = [g_dev newIndirectCommandBufferWithDescriptor:d maxCommandCount:ICBX_CMDS options:MTLResourceStorageModePrivate];
        id<MTLBuffer> b = c ? [g_dev newBufferWithLength:ICBX_RANGES * 128 options:MTLResourceStorageModeShared] : nil;
        if (!b) { static int once; if (!once++) MLOG("【黄】 multi-draw command buffer: cannot allocate %d commands (those draws are masked one by one)", ICBX_CMDS); return NULL; }
        s->icb = c; s->args = b; res_add(c); res_add(b);
    }
    s->sub = g_sub_serial; s->cmds = s->ranges = 0; atomic_store_explicit(&s->busy, 1, memory_order_relaxed);
    [g_commit_blocks addObject:^{ atomic_store_explicit(&s->busy, 0, memory_order_release); }];   // this submission has completed
    return g_icbx_cur = s;
}
static const icbx_ent *icbx_find(const uint8_t *rec) {
    for (int i = 0; i < ICBX_ENTS; i++) { const icbx_ent *e = &g_icbx_ent[i]; if (e->rec == rec && e->ep == g_mdx_epoch && e->sub == g_sub_serial && e->range) return e; }
    return NULL;
}
static const icbx_ent *icbx_emit(const p_multi_draw *m, const uint8_t *rec, int prepass) {
    static id<MTLComputePipelineState> ps; static id at; static int failed;
    if (failed || !rec) return NULL;
    if (!at) { NSError *e = nil; id<MTLLibrary> lib = s2a_helper_lib(&h_icbx, g_dev, &e); id<MTLFunction> f = [lib newFunctionWithName:@"icbx_encode"];
        ps = f ? [g_dev newComputePipelineStateWithFunction:f error:&e] : nil; at = ps ? rec_table(tab_new(1, 0, 0, &e)) : nil;
        if (!at) { failed = 1; MLOG("【黄】 multi-draw command buffer: cannot create the compute pipeline %s (those draws are masked one by one)", e.localizedDescription.UTF8String); return NULL; } }
    uint32_t n = (uint32_t)m->max; uint64_t span = (uint64_t)(n - 1) * (uint64_t)m->stride + (m->itype < 0 ? 16 : 20);
    void *mb; uint64_t mo, rg, cg, ig = 0, lim = 0;
    if (!mtl_gpu_addr(m->ind, span, &mb, &mo, &rg) || !mtl_gpu_addr(m->cnt, 4, &mb, &mo, &cg)) return NULL;
    if (m->itype > 0) { if (!gpu_addr_want(m->ibuf, 1, 0, &mb, &mo, &ig, &(uint64_t){0})) return NULL; lim = (((__bridge id<MTLBuffer>)mb).length - mo) >> m->itype; }
    icbx_slot *s = icbx_take(n); if (!s) return NULL;
    if (g_enc) { g_mdx_splits++; PD("M %llu multi-draw command buffer: render pass split here", g_stat_pass); rp_end(); }
    if (prepass && g_nubd) ubd_land_compute();
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    size_t o = (size_t)s->ranges++ * 128; uint64_t range = s->args.gpuAddress + o + 112;
    uint32_t id_ = g_icl_id++; g_icl_info[id_ % ICL_INFO] = (icl_info){m->ind, m->itype > 0 ? m->ibuf : 0, atomic_load(&g_cur_frame), g_stat_pass + 1};
    *(icbx_job *)((uint8_t *)s->args.contents + o) = (icbx_job){s->icb.gpuResourceID._impl, rg, cg, range, icl_on() ? icl_st_gpu() : 0, ig, lim, (uint64_t)m->stride, s->cmds, n, (uint32_t)m->prim, m->itype > 0 ? (uint32_t)m->itype : 0, id_, 0};
    s->cmds += n;
    id ce = enc_c_begin(NULL); enc_c_table(ce, at); tab_buf(at, s->args, o, 0); [ce setComputePipelineState:ps];
    enc_c_dispatch(ce, MTLSizeMake((n + 63) / 64, 1, 1), MTLSizeMake(64, 1, 1));
    enc_c_end(ce);
    args_dirty_all();
    g_icbx_max += n;
    if (!g_icbx_runs++) MLOG("multi-draw command buffer: first time, up to %u draws encoded by the GPU and executed as one", n);
    else if (g_icbx_runs % 3600 == 0) MLOG("multi-draw command buffer: %llu ranges, up to %llu draws", (unsigned long long)g_icbx_runs, (unsigned long long)g_icbx_max);
    icbx_ent *e = &g_icbx_ent[g_icbx_nent++ % ICBX_ENTS]; *e = (icbx_ent){rec, g_mdx_epoch, g_sub_serial, range, s};
    return e;
}
// 带 supportIndirectCommandBuffers 的那份管线：第一次要时踢后台编（nil），编好后给出；建不出记下、不再试
static nvn_hmap g_icbx_pso = {.klen = sizeof(pso_key)}; static os_unfair_lock g_icbx_lock = OS_UNFAIR_LOCK_INIT; static int g_icbx_npso;
static id<MTLRenderPipelineState> icbx_pso(NvShader *vs, NvShader *fs) {
    if (!vs || !fs) return nil;
    pso_key k; pso_key_fill(&k, vs, fs, g_pass.cfmt, g_pass.dfmt, g_pass.sfmt, g_pass.samples, 0);
    hl_unfair_lock(&g_icbx_lock); id have = hm_get_id(&g_icbx_pso, &k); int full = !have && g_icbx_npso >= ICBX_PSOS;
    if (!have && !full) { g_icbx_npso++; hm_put_id(&g_icbx_pso, &k, @0); }   // @0: compiling
    os_unfair_lock_unlock(&g_icbx_lock);
    if (have) return have == NSNull.null || [have isKindOfClass:NSNumber.class] ? nil : have;
    if (full) return nil;
    FIRST_PEND_IN(); dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool { FIRST_PEND_SCOPE;
        MTLRenderPipelineDescriptor *d = pso_desc(&k, vs, fs, nil, 0); NSError *e = nil; id<MTLRenderPipelineState> ps = nil;
        if (d) { d.supportIndirectCommandBuffers = YES; ps = px_rps(d, &e); }
        if (!ps) MLOG("【黄】 multi-draw command buffer: no pipeline for vertex %s fragment %s (%s): its multi-draws are masked one by one", vs->key, fs->key, e ? e.localizedDescription.UTF8String : "no descriptor");
        hl_unfair_lock(&g_icbx_lock); hm_put_id(&g_icbx_pso, &k, ps ? (id)ps : NSNull.null); os_unfair_lock_unlock(&g_icbx_lock);
    } });
    return nil;
}
static void mdx_run(const p_draw *dw, const p_draw_idx *di) {
    g_indirect_seen |= NVN_INDIRECT_MASK;   // 直接回放的命令表可能没经过录制入口，首笔仍在此处做原有的遮罩与限幅
    id<MTLComputePipelineState> ps; id at;
    if (!mdx_pipe(&ps, &at)) return;
    if (g_mdx_ep != g_mdx_epoch || g_mdx_sub != g_arena_gen || g_mdx_n > MDX_SLOTS / 4) { g_mdx_tag++; g_mdx_n = 0; g_mdx_ep = g_mdx_epoch; g_mdx_sub = g_arena_gen; }
    enum { QMAX = MDX_SLOTS / 4 };
    static mdx_qent q[QMAX]; int nq = 0;
    uint64_t lo = ~0ull, hi = 0;   // the hull of the records and counts taken, for the uniform update check
    #define MDX_TAKE(IND, CNT, I, W, IB, IT) do { mdx_ent *e_ = mdx_slot((IND), (CNT)); if (e_->tag != g_mdx_tag && nq < QMAX) { *e_ = (mdx_ent){(IND), (CNT), 0, g_mdx_tag, 0}; g_mdx_n++; \
        q[nq].e = e_; q[nq].i = (uint32_t)(I); q[nq].ib = (IB); q[nq].isz = (IT) == 0 ? 1u : (IT) == 1 ? 2u : 4u; q[nq++].words = (W); lo = MIN(lo, MIN((IND), (CNT))); hi = MAX(hi, MAX((IND) + 4 * (W), (CNT) + 4)); } } while (0)
    if (dw) MDX_TAKE(dw->ind, dw->mdi_cnt, dw->mdi_i, 4, 0, 2); else MDX_TAKE(di->ind, di->mdi_cnt, di->mdi_i, 5, di->ibuf, di->itype);
    if (g_mdx_range) {   // the range's later draws, in batches of at most QMAX (the next batch starts at the first draw this one left out)
        const p_multi_draw *m = g_mdx_range;
        for (int i = (dw ? dw->mdi_i : di->mdi_i) + 1; i < m->max && nq < QMAX; i++) MDX_TAKE(m->ind + (uint64_t)i * (uint64_t)m->stride, m->cnt, i, dw ? 4u : 5u, dw ? 0 : m->ibuf, m->itype);
    } else if (g_exec_next && g_ret_n <= 8) {   // later draws in replay order (current list → callers → the rest of this submission)
        fz_cursor cur = fz_cursor_from_exec();
        const uint8_t *p; op_hdr h; const void *a;
        for (int guard = 0; guard < 200000 && nq < QMAX && fz_next(&cur, &p, &h, &a); guard++) {
            if (h.op == OP_DISPATCH || h.op == OP_COPY_B2B || h.op == OP_CLEAR_BUF || h.op == OP_COPY_T2B) break;
            if (h.op == OP_UPDATE_UB) { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8);
                int hit = 0; for (int k = 0; d < hi && lo < d + n && k < nq && !hit; k++) { const mdx_ent *e = q[k].e; hit = (d < e->ind + 4 * q[k].words && e->ind < d + n) || (d < e->cnt + 4 && e->cnt < d + n); }
                if (hit) { g_mdx_stop = p; break; } continue; }
            p_draw dt; p_draw_idx it; const p_draw *d = h.op == OP_DRAW ? draw_rec(a, h.size, &dt) : NULL; const p_draw_idx *x = h.op == OP_DRAW_IDX ? draw_idx_rec(a, h.size, &it) : NULL;
            if (d && mdx_wanted(d, NULL)) MDX_TAKE(d->ind, d->mdi_cnt, d->mdi_i, 4, 0, 2);
            else if (x && mdx_wanted(NULL, x)) MDX_TAKE(x->ind, x->mdi_cnt, x->mdi_i, 5, x->ibuf, x->itype);
        }
    }
    #undef MDX_TAKE
    mdx_emit_q(q, nq, 0);
}
// 返回非零表示在下一次换程序之前就有一笔需要遮罩的间接绘制，可按当前程序一起提前复制 baseInstance。
static int mdx_prepass(void) {
    g_mdx_pre_n = 0; g_mdx_pre_rem = 0;
    // 没录过也没执行过间接绘制：不开计算管线，不沿 CALL 把后续命令扫到下一遍。首次用到后恢复原前瞻。
    if (!indirect_seen(NVN_INDIRECT_MASK)) return 0;
    if (g_enc || g_defer_replaying || !g_exec_next || g_ret_n > 8) return 0;
    id<MTLComputePipelineState> ps; id at;
    if (!mdx_pipe(&ps, &at)) return 0;
    if (g_mdx_ep != g_mdx_epoch || g_mdx_sub != g_arena_gen || g_mdx_n > MDX_SLOTS / 4) { g_mdx_tag++; g_mdx_n = 0; g_mdx_ep = g_mdx_epoch; g_mdx_sub = g_arena_gen; }
    enum { QMAX = MDX_SLOTS / 4 };
    static mdx_qent q[QMAX]; int nq = 0, same_prog = 1;
    uint64_t xr[8][3]; int nx = 0;   // ranges encoded into the command buffer here: their records [0, 1) and count, for the uniform update check
    uint64_t lo = ~0ull, hi = 0;
    #define MDX_TAKE(IND, CNT, I, W, IB, IT) do { mdx_ent *e_ = mdx_slot((IND), (CNT)); if (e_->tag != g_mdx_tag && nq < QMAX) { *e_ = (mdx_ent){(IND), (CNT), 0, g_mdx_tag, 0}; g_mdx_n++; \
        q[nq].e = e_; q[nq].i = (uint32_t)(I); q[nq].ib = (IB); q[nq].isz = (IT) == 0 ? 1u : (IT) == 1 ? 2u : 4u; q[nq++].words = (W); lo = MIN(lo, MIN((IND), (CNT))); hi = MAX(hi, MAX((IND) + 4 * (W), (CNT) + 4)); } } while (0)
    fz_cursor cur = fz_cursor_from_exec();
    const uint8_t *p; op_hdr h; const void *a;
    for (int guard = 0; guard < 200000 && nq < QMAX && fz_next_md(&cur, &p, &h, &a); guard++) {
        if (h.op == OP_BIND_PROGRAM && !nq) same_prog = 0;
        if (h.op == OP_SET_RT || h.op == OP_DISPATCH || h.op == OP_COPY_B2B || h.op == OP_CLEAR_BUF || h.op == OP_COPY_T2B || h.op == OP_SIGNAL_EVENT) break;
        if (h.op == OP_BARRIER) { int32_t bits; memcpy(&bits, a, 4); if (bits & NVN_BARRIER_ORDER_INDIRECT_DATA_BIT) break; continue; }
        if (h.op == OP_UPDATE_UB) {
            uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8);
            int hit = 0; for (int k = 0; d < hi && lo < d + n && k < nq && !hit; k++) { const mdx_ent *e = q[k].e; hit = (d < e->ind + 4 * q[k].words && e->ind < d + n) || (d < e->cnt + 4 && e->cnt < d + n); }
            for (int k = 0; k < nx && !hit; k++) hit = (d < xr[k][1] && xr[k][0] < d + n) || (d < xr[k][2] + 4 && xr[k][2] < d + n);
            if (hit) { g_mdx_stop = p; break; }
            continue;
        }
        if (h.op == OP_MULTI_DRAW && h.size >= 8 + sizeof(p_multi_draw)) {
            const p_multi_draw *m = a;
            p_draw arr = {.prim = m->prim, .instances = 1, .ind = m->ind, .mdi_cnt = m->cnt};
            p_draw_idx idx = {.prim = m->prim, .itype = m->itype, .instances = 1, .ibuf = m->ibuf, .ind = m->ind, .mdi_cnt = m->cnt};
            int wanted = m->cnt && m->max > 0 && m->max <= MDX_SLOTS && m->stride && (m->itype < 0 ? mdx_wanted(&arr, NULL) : mdx_wanted(NULL, &idx));
            if (!wanted) continue;
            if (g_icbx_last && nx < 8 && icbx_ok(m) && icbx_emit(m, p, 1)) {   // 上一段走成了命令缓冲：这一段也在开遍前编好（没走成的话 draw 照旧遮罩、拆一次遍）
                xr[nx][0] = m->ind; xr[nx][1] = m->ind + (uint64_t)m->max * (uint64_t)m->stride; xr[nx][2] = m->cnt; nx++;
                if (g_mdx_pre_n < (int)(sizeof g_mdx_pre_recs / sizeof *g_mdx_pre_recs)) g_mdx_pre_recs[g_mdx_pre_n++] = p;
                continue; }
            if (m->max > QMAX - nq) break;
            if (g_mdx_pre_n < (int)(sizeof g_mdx_pre_recs / sizeof *g_mdx_pre_recs)) g_mdx_pre_recs[g_mdx_pre_n++] = p;
            uint32_t w = m->itype < 0 ? 4u : 5u;
            for (int i = 0; i < m->max && nq < QMAX; i++) MDX_TAKE(m->ind + (uint64_t)i * (uint64_t)m->stride, m->cnt, i, w, m->itype < 0 ? 0 : m->ibuf, m->itype);
            continue;
        }
        p_draw dt; p_draw_idx it; const p_draw *d = h.op == OP_DRAW ? draw_rec(a, h.size, &dt) : NULL; const p_draw_idx *x = h.op == OP_DRAW_IDX ? draw_idx_rec(a, h.size, &it) : NULL;
        if (d && mdx_wanted(d, NULL)) MDX_TAKE(d->ind, d->mdi_cnt, d->mdi_i, 4, 0, 2);
        else if (x && mdx_wanted(NULL, x)) MDX_TAKE(x->ind, x->mdi_cnt, x->mdi_i, 5, x->ibuf, x->itype);
    }
    #undef MDX_TAKE
    g_mdx_pre_rem = g_mdx_pre_n;
    g_mdx_pre_ep = g_mdx_epoch; g_mdx_pre_sub = g_arena_gen;
    if (nq) mdx_emit_q(q, nq, 1);
    return nq && same_prog;
}
// The draws of one multi-draw are recorded back to back with the same state, and only the first few are live: each one replayed right after the one before it (no op between them,
// the same open pass) is encoded alone, without the rest of draw's work, which cost a whole draw for each masked one (about 1.5 µs on an M4 Pro, 1,100 a frame in Kamura Village)
static struct { const uint8_t *next; const void *enc; uint64_t cnt, ig, il, pass; int i; MTLPrimitiveType mp; MTLIndexType it; } g_mdxc;
static void mdx_chain(uint64_t cnt, int i, MTLPrimitiveType mp, MTLIndexType it, uint64_t ig, uint64_t il) {
    const uint8_t *next = g_mdx_range ? g_exec_cur : g_exec_next;   // in a range every draw has the range's record as its place in the replay
    g_mdxc = g_defer_replaying || !next ? (typeof(g_mdxc)){0} : (typeof(g_mdxc)){next, (__bridge const void *)g_enc, cnt, ig, il, g_stat_pass, i, mp, it};
}
static int mdx_next(const p_draw *dw, const p_draw_idx *di) {
    uint64_t cnt = dw ? dw->mdi_cnt : di->mdi_cnt, out; int i = dw ? dw->mdi_i : di->mdi_i;
    if (!g_mdxc.next || g_mdxc.next != g_exec_cur || !g_enc || g_mdxc.enc != (__bridge const void *)g_enc || g_mdxc.pass != g_stat_pass || g_mdxc.cnt != cnt || g_mdxc.i + 1 != i
        || g_defer_replaying || passdump() || !mdx_find(dw ? dw->ind : di->ind, cnt, &out) || !out) return 0;
    // 同一笔多绘制的后续子绘制：上面的条件保证与前一条同编码器、同一遍、同计数、序号相连、中间没有别的指令——状态（程序、写掩码、深度模板）与第一条一样，
    //   第一条 udc_note_draw 的精确写入记账对它同样成立。原先这里的编码按「没有精确记账」处理、把本遍全部附件记成写过：免加载的附件（到遍结束不写、没读入）
    //   被当成写过、遍末写回没读入的片上内容，贴图成一块块的黑（#1468 Trine 5 标题页：G-buffer 一笔多绘制 5 张颜色附件，「lookahead wrong」wwhy=6）
    g_udc_precise = 1;
    if (dw) enc_r_draw_indirect(g_enc, g_mdxc.mp, out); else enc_r_draw_indexed_indirect(g_enc, g_mdxc.mp, g_mdxc.it, g_mdxc.ig, g_mdxc.il, out);
    g_stat_draw++; g_mdx_fast++; g_mdxc.next = g_mdx_range ? g_exec_cur : g_exec_next; g_mdxc.i = i;
    return 1;
}
// A large indirect-count multi-draw (OP_MULTI_DRAW; upstream reference implementation, MIT, c7ba23df): one record whatever the maximum. Through the GPU mask (mdx_run) in batches with a
//   table fresh for this range, no CPU wait. Coincident records (stride 0) need a different predicate at each index and the conversion paths (quads, fans, 8-bit indices) a resolved
//   count; beyond the mask table's capacity the count is read once too, so an INT_MAX maximum with a few live draws neither allocates nor encodes billions of masked draws
int nvn_be_multi_draw_range(void) { return 1; }   // hle_nvn.c records a large call as one OP_MULTI_DRAW (draw_multi replays it)
int nvn_be_buf_extent_consumer(void) { return 0; }   // Metal 回放不按地址查活缓冲长度：hle_nvn.c 不登记活缓冲（建删零开销）
static void draw_multi(const p_multi_draw *m) {
    if (!m->cnt || m->max <= 0) return;
    if (!g_mdx_pre_active) ubd_land();   // a deferred inline update can feed the count or any record in the range (already checked by mdx_prepass when pre-masked)
    p_draw arr = {.prim = m->prim, .instances = 1, .ind = m->ind, .mdi_cnt = m->cnt};
    p_draw_idx idx = {.prim = m->prim, .itype = m->itype, .instances = 1, .ibuf = m->ibuf, .ind = m->ind, .mdi_cnt = m->cnt};
    p_draw *dw = m->itype < 0 ? &arr : NULL; p_draw_idx *di = dw ? NULL : &idx;
    uint32_t n = (uint32_t)m->max;
    if (n <= MDX_SLOTS && m->stride && mdx_wanted(dw, di)) g_mdx_range = m;
    else { if (g_mdx_pre_active) ubd_land(); n = MIN(n, mdi_count(m->cnt)); arr.mdi_cnt = idx.mdi_cnt = 0; }   // the live draws only, as plain indirect draws
    { static int once; if (!once++) MLOG("indirect-count multi-draw of up to %d draws replayed as one range (%s)", m->max, g_mdx_range ? "masked on the GPU" : "the count read once"); }
    uint32_t i0 = 0;
    if (g_mdx_range && icbx_ok(m) && S.prog && !S.tf_on && !S.rast_discard && !g_defer.active && !g_defer_replaying && !g_fz.active && !g_fbt.on && !g_fbc.forcing && !g_rlane) {
        __unsafe_unretained NvProg *pr = prog_get(S.prog);
        if (pr && *icbx_prog((__bridge const void *)pr) == (__bridge const void *)pr) {   // the pipeline was there last time: the whole range as one execution
            g_icbx_try = 1; g_icbx_rej = g_icbx_done = 0; g_icbx_now = NULL;
            arr.mdi_i = idx.mdi_i = 0; draw(dw, di);
            g_icbx_try = 0; g_icbx_now = NULL; g_icbx_last = g_icbx_done;
            if (g_icbx_done) n = 0; else if (!g_icbx_rej) i0 = 1;   // refused: again from the first draw, masked; else draw 0 was dropped for its own reasons, as the rest will be
        }
    }
    for (uint32_t i = i0; i < n; i++) {
        arr.mdi_i = idx.mdi_i = (int32_t)i;
        arr.ind = idx.ind = m->ind + (uint64_t)i * (uint64_t)m->stride;
        draw(dw, di);
    }
    g_mdx_range = NULL; g_mdxc.next = NULL;
}
// ---------- Indirect draw GPU baseInstance -> c0 + 0x644 copy ----------
// Switch shaders translated with QueryHasConstantBufferDrawParameters() == false read gl_BaseInstance from DRV0 c0 + 0x644.
// Indirect draws (DrawArraysIndirect / DrawElementsIndirect / MultiDraw*) leave baseInstance in GPU memory (ind + 12 or ind + 16);
// a compute pass before the render pass copies each upcoming indirect draw's word into its own DRV0 slice (Vulkan parity: rp_draw.c).
#define BINST_MAX 2048
typedef struct {
    const uint8_t *rec; int32_t mdi_i; uint64_t ind; uint8_t indexed, mask, used;
    ind_drv0_ent sl[2];
} binst_ent;
static binst_ent g_binst[BINST_MAX];
static int g_binst_n, g_binst_cur, g_binst_full;
static uint64_t g_binst_ep = ~0ull, g_binst_sub, g_binst_runs, g_binst_draws, g_binst_splits;
static uint8_t g_binst_mask;
static const uint8_t *g_binst_stop;
static binst_ent *g_ind_binst_ent;
static const char k_binst_msl[] =
"#include <metal_stdlib>\nusing namespace metal;\n"
"struct bjob { device const uint *src; device uint *dst; };\n"
"kernel void binst_copy(device const bjob *j [[buffer(0)]], uint t [[thread_position_in_grid]]) {\n"
"  bjob b = j[t]; if (!b.dst) return; *b.dst = *b.src; }\n";
static int ind_binst_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_NVN_IND_BINST"); v = !(e && !strcmp(e, "0")); } return v; }
static uint8_t binst_need(NvProg *pr) {
    uint8_t need = 0;
    for (int st = 0; st < 2; st++) if (pr && pr->sh[st] && pr->sh[st]->rf.drv_read[0]) need |= (uint8_t)(1u << st);
    return need;
}
static binst_ent *binst_take(const p_draw *dw, const p_draw_idx *di, uint8_t need) {
    if (g_binst_ep != g_binst_epoch || g_binst_sub != g_arena_gen) return NULL;
    uint64_t ind = dw ? dw->ind : di->ind; int32_t mi = dw ? dw->mdi_i : di->mdi_i; uint8_t ix = di != NULL;
    for (int i = g_binst_cur; i < g_binst_n; i++) {
        binst_ent *e = &g_binst[i];
        if (e->used) continue;
        if (e->rec != g_exec_cur || e->mdi_i != mi) continue;
        if (e->ind != ind || e->indexed != ix || (e->mask & need) != need) return NULL;
        g_binst_cur = i;
        return e;
    }
    return NULL;
}
static void sub_cut_pass(int can_continue);
S2A_HELPER(h_binst, "binst", k_binst_msl);   // registered helper (nvn_helper.h)
static void binst_hoist(const p_draw *dw, const p_draw_idx *di, uint8_t need, int prepass) {
    static id<MTLComputePipelineState> ps; static id at; static int failed;
    if (failed) return;
    if (prepass) { if (g_enc || !g_binst_mask) return; }
    else { if (!need) return; g_binst_mask |= need; }
    if (!at) {
        NSError *e = nil; id<MTLLibrary> lib = s2a_helper_lib(&h_binst, g_dev, &e);
        id<MTLFunction> f = lib ? [lib newFunctionWithName:@"binst_copy"] : nil;
        ps = f ? [g_dev newComputePipelineStateWithFunction:f error:&e] : nil;
        at = ps ? rec_table(tab_new(1, 0, 0, &e)) : nil;
        if (!at) { failed = 1; MLOG("【红】 indirect draw baseInstance copy: cannot create compute pipeline %s", e.localizedDescription.UTF8String); return; }
    }
    if (!prepass && g_enc) {
        sub_cut_pass(0);
        if (g_enc) { g_binst_splits++; PD("M %llu indirect baseInstance copy: render pass split here", g_stat_pass); rp_end(); }
    }
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    g_binst_n = 0; g_binst_cur = 0; g_binst_full = 0; g_binst_ep = g_binst_epoch; g_binst_sub = g_arena_gen; g_binst_stop = NULL;
    uint64_t lo = ~0ull, hi = 0;
    #define BINST_TAKE(REC, MI, IND, IX) do { \
        if (g_binst_n < BINST_MAX) { \
            uint64_t sz_ = (IX) ? 20ull : 16ull; \
            binst_ent *e_ = &g_binst[g_binst_n++]; memset(e_, 0, sizeof *e_); \
            e_->rec = (REC); e_->mdi_i = (MI); e_->ind = (IND); e_->indexed = (IX); e_->mask = g_binst_mask; \
            if ((IND) < lo) lo = (IND); if ((IND) + sz_ > hi) hi = (IND) + sz_; \
        } \
    } while (0)
    if (!prepass && (dw || di)) BINST_TAKE(g_exec_cur, dw ? dw->mdi_i : di->mdi_i, dw ? dw->ind : di->ind, di != NULL);
    if (!prepass && g_mdx_range) {
        const p_multi_draw *m = g_mdx_range;
        for (int i = (dw ? dw->mdi_i : di->mdi_i) + 1; i < m->max && g_binst_n < BINST_MAX; i++)
            BINST_TAKE(g_exec_cur, i, m->ind + (uint64_t)i * (uint64_t)m->stride, di != NULL);
    } else if (!g_defer_replaying && g_exec_next && g_ret_n <= 8) {
        fz_cursor cur = fz_cursor_from_exec();
        const uint8_t *p; op_hdr h; const void *a;
        for (int guard = 0; guard < 200000 && g_binst_n < BINST_MAX && fz_next_md(&cur, &p, &h, &a); guard++) {
            if (h.op == OP_DISPATCH || h.op == OP_COPY_B2B || h.op == OP_CLEAR_BUF || h.op == OP_COPY_T2B || h.op == OP_SIGNAL_EVENT) break;
            if (h.op == OP_BARRIER) { int32_t bits; memcpy(&bits, a, 4); if (bits & NVN_BARRIER_ORDER_INDIRECT_DATA_BIT) break; continue; }
            if (h.op == OP_UPDATE_UB) {
                uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, (const uint8_t *)a + 8, 8);
                int hit = 0;
                if (d < hi && lo < d + n) {
                    for (int k = 0; k < g_binst_n; k++) {
                        uint64_t sz = g_binst[k].indexed ? 20ull : 16ull;
                        if (d < g_binst[k].ind + sz && g_binst[k].ind < d + n) { hit = 1; break; }
                    }
                }
                if (hit) { g_binst_stop = p; break; }
                continue;
            }
            if (h.op == OP_MULTI_DRAW && h.size >= 8 + sizeof(p_multi_draw)) {
                const p_multi_draw *m = a;
                if (m->cnt && m->max > 0 && m->max <= MDX_SLOTS && m->stride) {
                    uint8_t ix = m->itype >= 0;
                    for (int i = 0; i < m->max && g_binst_n < BINST_MAX; i++)
                        BINST_TAKE(p, i, m->ind + (uint64_t)i * (uint64_t)m->stride, ix);
                }
                continue;
            }
            p_draw dt; p_draw_idx it;
            const p_draw *d = h.op == OP_DRAW ? draw_rec(a, h.size, &dt) : NULL;
            const p_draw_idx *x = h.op == OP_DRAW_IDX ? draw_idx_rec(a, h.size, &it) : NULL;
            if (d && d->ind) BINST_TAKE(p, d->mdi_i, d->ind, 0);
            else if (x && x->ind) BINST_TAKE(p, x->mdi_i, x->ind, 1);
        }
    }
    #undef BINST_TAKE
    g_binst_full = (g_binst_n >= BINST_MAX);
    if (!g_binst_n) return;
    if (g_nubd) ubd_land_compute();
    typedef struct { uint64_t src, dst; } bjob;
    int max_jobs = g_binst_n * 2;
    int nj = (max_jobs + 63) & ~63;
    id<MTLBuffer> ab; size_t ao = arena_alloc((size_t)nj * sizeof(bjob), &ab);
    bjob *jobs = (bjob *)((uint8_t *)ab.contents + ao);
    memset(jobs, 0, (size_t)nj * sizeof(bjob));
    __unsafe_unretained id<MTLBuffer> rbufs[BINST_MAX], wbufs[BINST_MAX * 2];
    int nrb = 0, nwb = 0, job_n = 0;
    for (int k = 0; k < g_binst_n; k++) {
        binst_ent *e = &g_binst[k];
        void *mb; uint64_t mo, ig;
        if (!mtl_gpu_addr(e->ind, e->indexed ? 20 : 16, &mb, &mo, &ig) || (mo & 3)) continue;
        uint64_t src_gpu = ig + (e->indexed ? 16ull : 12ull);
        if (g_m3) {
            __unsafe_unretained id<MTLBuffer> sb = (__bridge id<MTLBuffer>)mb;
            int seen = 0; for (int i = 0; i < nrb; i++) if (rbufs[i] == sb) { seen = 1; break; }
            if (!seen && nrb < BINST_MAX) rbufs[nrb++] = sb;
        }
        for (int st = 0; st < 2; st++) {
            if (!(e->mask >> st & 1)) continue;
            __unsafe_unretained id<MTLBuffer> db; size_t doff = arena_alloc_u(DRV_SIZE, &db);
            uint8_t *cpu = g_cur_arena->cpu + doff; uint64_t gpu = g_cur_arena->gpu + doff;
            e->sl[st] = (ind_drv0_ent){db, doff, gpu, cpu};
            jobs[job_n++] = (bjob){src_gpu, gpu + 0x644};
            if (g_m3) {
                int seen = 0; for (int i = 0; i < nwb; i++) if (wbufs[i] == db) { seen = 1; break; }
                if (!seen && nwb < BINST_MAX * 2) wbufs[nwb++] = db;
            }
        }
    }
    if (!job_n) { g_binst_n = 0; g_binst_full = 0; return; }
    int disp_groups = (job_n + 63) / 64;
    id ce = enc_c_begin(NULL); enc_c_table(ce, at); tab_buf(at, ab, ao, 0); [ce setComputePipelineState:ps];
    if (g_m3) {
        for (int i = 0; i < nrb; i++) [(id<MTLComputeCommandEncoder>)ce useResource:rbufs[i] usage:MTLResourceUsageRead];
        for (int i = 0; i < nwb; i++) [(id<MTLComputeCommandEncoder>)ce useResource:wbufs[i] usage:MTLResourceUsageWrite];
    }
    enc_c_dispatch(ce, MTLSizeMake((NSUInteger)disp_groups, 1, 1), MTLSizeMake(64, 1, 1));
    enc_c_end(ce);
    args_dirty_all();
    g_binst_draws += (uint64_t)g_binst_n;
    if (!g_binst_runs++) MLOG("indirect draw baseInstance copy: first time, %d draws (%d copies queued before the render pass)", g_binst_n, job_n);
    else if (g_binst_runs % 3600 == 0) MLOG("indirect draw baseInstance copy: %llu times, %llu draws, render pass split %llu times",
                                           (unsigned long long)g_binst_runs, (unsigned long long)g_binst_draws, (unsigned long long)g_binst_splits);
}
static void binst_run(const p_draw *dw, const p_draw_idx *di, uint8_t need) { binst_hoist(dw, di, need, 0); }
static void binst_prepass(void) {
    if (!ind_binst_on() || !g_binst_mask || g_enc || g_defer_replaying || !g_exec_next || g_ret_n > 8) return;
    if (g_binst_ep == g_binst_epoch && g_binst_sub == g_arena_gen && !(g_binst_full && (g_binst_n == 0 || g_binst[g_binst_n - 1].used))) return;
    binst_hoist(NULL, NULL, g_binst_mask, 1);
}
