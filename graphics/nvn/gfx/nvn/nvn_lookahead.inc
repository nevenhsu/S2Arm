// Looking ahead in the submission: what the pass about to open uses, clears hoisted across passes, whether a store or a load is needed.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Pass lookahead: does this pass use depth / stencil ----------
// When opening a pass, scan forward from the op after the current draw, simulating the changes of depth-stencil state, up to where this pass must end (target reset, copy, compute dispatch -
// matching one-to-one the ops that end a pass in the replay). If no draw in between enables depth test / depth write / stencil test, this pass may leave the depth attachment unattached:
// not one byte of the depth content is touched, and on TBDR the load and store of the whole depth texture are saved (measured on a real device: a single-draw fullscreen pass takes half the GPU, with an extra D32S8 load and store attached).
// The scan follows real replay order across sub-list returns and across the remaining handles of this submission; end of submission = the pass must end. Undecidable cases such as a mid-pass clear or too-deep nesting always count as 'used'.
static const uint8_t *g_exec_next;   // The op following the current draw in the replay
static const uint8_t *g_exec_cur;    // The current draw's own op (set with g_exec_next)
static const uint8_t *g_ret[16]; static int g_ret_n;   // Call return stack of the replay (at OP_CALL the caller's next op is pushed)
static const uint64_t *g_rest; static int g_nrest;      // Handles in this submission still to be replayed after the current handle
void nvn_be_exec_rest(const uint64_t *h, int n) { g_rest = h; g_nrest = n; }
static uint64_t g_stat_ds_omit;      // Number of passes that attach less depth-stencil because the lookahead proved it unused (including stencil-only / depth-only)
static uint64_t g_stat_s_only, g_stat_d_only;   // Of those, the number of passes that attach only stencil / only depth
// Clear-only pass hoist (hoist_try): ops that were already executed early and must be skipped when replay reaches their original position (each group's SetRenderTargets and the clears in it).
// The exec loop, the store lookahead (sdx index) and the depth-stencil lookahead (ds_scan) all skip by it - otherwise the lookahead would take the clear at the original position as 'cleared again' and wrongly judge the early-cleared content redundant
#define HOIST_MAX 40   // At most 4 groups × (1 set-target op + 8 clears)
static const uint8_t *g_hoist_skip[HOIST_MAX]; static int g_hoist_n; static uint64_t g_hoist_groups;
static int hoist_skipped(const uint8_t *p) { for (int i = 0; i < g_hoist_n; i++) if (g_hoist_skip[i] == p) return 1; return 0; }
// A record header the recorder can have written (hle_nvn.c put_hdr: size counts the 8-byte header, a multiple of 8; OP_BEGIN is no longer recorded). Every cursor over the
//   command stream checks it before it uses the size: a size of 0 does not move the cursor, so a walk into memory that holds no records of ours used to spin in place
//   (Ring Fit Adventure, census 11-03, frame 454: the submit thread replayed {op 2, size 0} for 80 s, no crash and no red line)
// 上限是宿主录的最后一个操作码 OP_NVN2_END_（nvn2_cmd.h 的 OP_PUSH_CONST / OP_DLSS 接在 OP_COUNT_ 之后）：原判据 op ≥ OP_COUNT_ 把 NVN2 推常量当坏记录，
//   整条列表从那里截断（11-04 金刚：放大器的推常量 (1/宽, 1/高, 宽, 高) 之后的放大与合成全丢，画面只剩清屏紫色）
static inline int rec_bad(op_hdr h) { return h.size < 8 || (h.size & 7) || h.op >= OP_NVN2_END_ || h.op == OP_BEGIN; }
static const uint8_t *g_exec_top;   // The top-level handle being replayed (nvn_be_exec at return depth 0)
// One red line per bad header (the first 16 in a run): which cursor, where, the handle and list it was walking, the record before it; the cursor then ends that list
static void rec_bad_red(const char *who, const uint8_t *p, op_hdr h, const uint8_t *list, const uint8_t *prev) {
    static _Atomic unsigned n; if (atomic_fetch_add(&n, 1) >= 16) return;
    op_hdr ph = {0, 0}; if (prev) memcpy(&ph, prev, sizeof ph);
    char hx[3 * 32 + 1]; for (int k = 0; k < 32; k++) snprintf(hx + 3 * k, 4, "%02x ", p[k]);
    MLOG("【红】 command record at %p is not one of ours (%s): op %u size %u; handle %p, list %p + %#lx, previous record %p op %u size %u, call depth %d: that list ends here; bytes: %s",
         p, who, h.op, h.size, g_exec_top, list, list ? (unsigned long)(p - list) : 0ul, prev, ph.op, ph.size, g_ret_n, hx);
}
typedef struct { const uint8_t *p, *ret[sizeof g_ret / sizeof *g_ret]; int ret_n, rest_i, bad; } fz_cursor;   // ret: same capacity as the replay return stack it is copied from
// Lookahead starting from the op after the current draw, carrying the replay return stack so that sub-list boundaries are correctly crossed.
// Every lookahead that may run while inside a CALL sub-list must use this; a bare {.p = g_exec_next} with ret_n=0 would cross an OP_END by consuming g_rest instead of returning to the caller.
static inline fz_cursor fz_cursor_from_exec(void) {
    fz_cursor c = {.p = g_exec_next};
    // g_ret_n counts every CALL but g_ret keeps only the first entries: deeper than that the caller chain is lost, so the lookahead stops rather than guess (or copy past the array)
    if (g_ret_n < 0 || g_ret_n > (int)(sizeof c.ret / sizeof *c.ret)) { c.p = NULL; c.bad = 1; return c; }
    c.ret_n = g_ret_n; memcpy(c.ret, g_ret, sizeof(*g_ret) * (size_t)g_ret_n);
    return c;
}
static int fz_next(fz_cursor *c, const uint8_t **out, op_hdr *oh, const void **oa) {
    for (int guard = 0; guard < 1000000; guard++) {
        if (!c->p) return 0;
        op_hdr h; memcpy(&h, c->p, sizeof h); const void *a = c->p + 8;
        if (rec_bad(h)) { rec_bad_red("lookahead fz_next", c->p, h, NULL, NULL); c->p = NULL; c->bad = 1; return 0; }
        switch (h.op) {
            case OP_END:
                if (c->ret_n) c->p = c->ret[--c->ret_n];
                else if (c->rest_i < g_nrest) c->p = (const uint8_t *)g_rest[c->rest_i++];
                else { c->p = NULL; return 0; }
                continue;
            case OP_JUMP: memcpy(&c->p, a, 8); continue;
            case OP_MULTI_DRAW: c->bad = 1; return 0;   // its live draws and their argument addresses are resolved at replay (draw_multi): a lookahead cannot move work across the range (c7ba23df)
            case OP_CALL: { uint64_t t; if (nvn_cmd_call_resolve_rec(a, h.size, &t) < 0) break; if (c->ret_n >= (int)(sizeof c->ret / sizeof *c->ret)) { c->bad = 1; return 0; }
                c->ret[c->ret_n++] = c->p + h.size; c->p = (const uint8_t *)t; continue; }
            default: break;
        }
        const uint8_t *p = c->p; c->p += h.size;
        if (g_hoist_n && hoist_skipped(p)) continue;
        if (out) *out = p; if (oh) *oh = h; if (oa) *oa = a; return 1;
    }
    c->bad = 1; return 0;
}
// Variant of fz_next for pre-pass argument hoisting: crosses OP_MULTI_DRAW so indirect/multi-draw state inside the range is hoisted before rp_begin_ex.
static int fz_next_md(fz_cursor *c, const uint8_t **out, op_hdr *oh, const void **oa) {
    if (fz_next(c, out, oh, oa)) return 1;
    if (!c->bad || !c->p) return 0;
    op_hdr h; memcpy(&h, c->p, sizeof h);
    if (h.op != OP_MULTI_DRAW || rec_bad(h)) return 0;
    const uint8_t *p = c->p; c->p += h.size; c->bad = 0;
    if (out) *out = p; if (oh) *oh = h; if (oa) *oa = p + 8;
    return 1;
}
// State of the readable-tile pass merge (merge B step 2): the earlier pass (phase 1) and the later pass (phase 2) share one render pass, and the attachments are the union
typedef struct {
    int active, phase, n1, nskip;
    int nreuse;
    const uint8_t *rt2_op, *reuse[8], *skip[12];
    p_set_rt rt1, rt2;                 // Logical targets of each of the two passes (R.rt is the union during the merge)
    int8_t p2map[8];                   // Logical color number of the later pass → physical attachment
    uint8_t lmap1[8], lmap2[8];        // Physical attachment → logical color number of this phase's draws (0xff = not written)
    uint8_t clr2[8], cd2f, cs2f; MTLClearColor cc2[8]; double cd2; uint32_t cs2;   // Clears at the start of the later pass (used as-is when the in-run dual render redraws)
    uint8_t wrote[8];                   // Physical attachments written by the later pass
    uint8_t cov2[8];                     // Physical attachments covered by the first draw of the later pass
} fuse_t;
static fuse_t g_fz; static uint64_t g_fz_n, g_fz_draws, g_fz_fallback;
static int fz_active(void) { return g_fz.active; }
typedef struct { int idx; p_draw dw; p_draw_idx di; p_scissor sc; int has_sc; void *S_; uint8_t pm[8]; } defer_snap;   // pm: group P target index → logical color number of this draw (identity for its own draws; a composed mapping for absorbed upstream groups)
typedef struct {
    int active, at_q, in_p, n, reason, reason_op, logged, reset_between; uint64_t born;   // born: creation serial (replay is ordered by it, not by slot)
    p_set_rt p_rt, q_rt;
    const uint8_t *p_end_op, *q_op;
    uint8_t clear_c[8], lmap[8];
    MTLClearColor cc[8];
    uint8_t clear_d, clear_s;
    double cd; uint32_t cs;
    uint64_t p_reads[512]; int nreads, p_dw, p_st;
    defer_snap snap[64];
} defer_t;
static defer_t g_defer_slots[4];
static defer_t *g_defer_cur = &g_defer_slots[0];
#define g_defer (*g_defer_cur)
static int sub_eq(const p_set_rt *a, int ka, const p_set_rt *b, int kb);
static uint64_t g_defer_n, g_defer_draws, g_defer_fallbacks;
static const uint8_t *g_defer_pend;   // The P-range end op of the group that is in its P range (NULL if none): the exec loop compares each op against just this one pointer
static int g_defer_nact, g_defer_natq;   // Number of active groups, number of groups that reached Q and await replay (the hot path only looks at the counts, no per-slot scan)
static int g_defer_ab = -1, g_defer_ab_on;
// One buffer texture (texture ID tid, read as 2D rows; exact: the wrapped 1D fetch's exact form) at an offset the linear-texture alignment refuses and with no GPU copy yet: ends
//   the open render pass and has the GPU copy the bytes the 2D-row view reads into the frame arena now (see tba_ent). Returns 1 when it made a copy. Leaves the copy encoder open
//   (the caller ends it once, after all of a draw's copies)
static int tba_copy(int tid, int exact) {   // exact < 0: read as a texture buffer (1D), the copy is its elements (#798)
    if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok || g_tba_n >= TBA_MAX) return 0;
    void *tv = NULL; (void)tex_fast_rid(tid, &tv); __unsafe_unretained id<MTLTexture> t = (__bridge id<MTLTexture>)tv;
    if (tv && tv == g_treg[tid].view && !g_treg[tid].view_tbu) return 0;   // the cached view, aligned or not a texture buffer (read when it was set): no message sends
    if (!t || t.textureType != MTLTextureTypeTextureBuffer || !t.buffer) return 0;
    NSUInteger sourceOff = tbuf_origin(t);
    if (!(sourceOff % tbuf_alignment(t.pixelFormat))) return 0;
    const tex_t *tt = &g_treg[tid].t; uint32_t w, h, row; int bw, bh, bpb = nvn_fmt_bpb(tt->d.format, &bw, &bh);
    if ((exact < 0 ? !bpb : !tbuf_geom(tt, t, exact, &w, &h, &row)) || tba_find(tt->serial, t, sourceOff)) return 0;
    uint64_t avail = t.buffer.length > sourceOff ? t.buffer.length - sourceOff : 0, want = exact < 0 ? (uint64_t)t.width * (uint64_t)bpb : (uint64_t)row * h;
    size_t len = (size_t)(want < avail ? want : avail);
    if (!len) return 0;
    if (g_enc) { g_tba_splits++; PD("M %llu texture buffer aligned copy on the GPU: render pass split here", g_stat_pass); rp_end(); }
    id<MTLBuffer> ab = nil; size_t off = arena_alloc(len, &ab); if (!ab) return 0;
    enc_b_copy_buffer(blit(), t.buffer, sourceOff, ab, off, len);
    g_tba[g_tba_n++] = (tba_ent){tt->serial, sourceOff, t.pixelFormat, t.buffer, ab, off, len, nil, 0};
    g_tba_copies++; g_tba_bytes += len;
    if (g_tba_copies == 1 || g_tba_copies == 100 || g_tba_copies % 100000 == 0) MLOG("texture buffer at an unaligned pool offset (%lu, texture ID %d): copied on the GPU into the frame arena before use (%lu bytes; %llu copies so far)",
        (unsigned long)sourceOff, tid, (unsigned long)len, (unsigned long long)g_tba_copies);
    return 1;
}
// 前导项 b 所属纹素缓冲此刻的前导数：照绑定那一支同样取纹理、同样经 tbl_view（缓存同一个视图），两边算出的必定一致。超出常量表（≥ 256 个元素的前导，对齐不会这么大）按 0
static uint32_t tbl_lead_of(NvShader *sh, int stage, const nvn_rbind *b) {
    if (!b->tbl || b->tbl > sh->rf.nb || stage < 0 || stage > 5) return 0;
    const nvn_rbind *tb = &sh->rf.b[b->tbl - 1];
    int tid = tb->kind == NVN_RB_TBUFU ? ubo_tex_id(ubo_packed(stage, tb)) : (int)(tex_slot_h(S.tex[stage], S.img[stage], tb->reg) & 0xfffff);
    void *tv = NULL; uint64_t r = tex_fast_rid(tid, &tv); (void)r; __unsafe_unretained id<MTLTexture> t = (__bridge id<MTLTexture>)tv;
    if (!t || t.textureType != MTLTextureTypeTextureBuffer) return 0;
    uint32_t ld = 0; uint64_t vr = 0; (void)tbl_view(tid, t, &ld, &vr);
    return ld < 256 ? ld : 0;
}
// Before a draw / dispatch: every buffer texture the stages read as 2D rows (wrapped 1D fetch) gets its GPU copy if it needs one (tba_copy). sh / stage: the program's stages (draw)
//   or the compute shader (dispatch, stage 5)
// Whether tba_prepare has anything to look at in x: a binding read as a texture buffer or as 2D rows of one, the cases its loop handles (the reflection is fixed: decided once)
static void tba_prepare(NvShader *x0, NvShader *x1, NvShader *x2, NvShader *x3, NvShader *x4, int compute, uint8_t prep) {
    NvShader *sh[5] = {x0, x1, x2, x3, x4};
    int made = (prep & PREP_POOL_TBUF) ? ptba_prepare(sh) : 0;
    for (int k = 0; k < 5; k++) { NvShader *x = sh[k]; if (!x || !(x->prep & PREP_TBUF)) continue; int stage = compute ? 5 : k;
        for (int i = 0; i < x->rf.nb; i++) { const nvn_rbind *b = &x->rf.b[i];
            if (b->tbl && b->kind != NVN_RB_TBLEAD) continue;   // #798 read through the lead view (tbl_view): no copy
            if (b->kind == NVN_RB_TBUF || b->kind == NVN_RB_TBUFU || (b->kind == NVN_RB_TEX && (MTLTextureType)b->dtt == MTLTextureTypeTextureBuffer)) {   // read as a texture buffer (#798)
                made |= tba_copy(b->kind == NVN_RB_TBUFU ? ubo_tex_id(ubo_packed(stage, b)) : (int)(tex_slot_h(S.tex[stage], S.img[stage], b->reg) & 0xfffff), -1); continue; }
            if (b->kind == NVN_RB_TEXD && (MTLTextureType)b->dtt == MTLTextureTypeTextureBuffer) {   // a dynamic handle array of texture buffers: each element as the binding resolves it
                for (int k = 0; k < b->n && k < 128; k++) { uint64_t hk = S.tex[stage][k] ? S.tex[stage][k] : S.tex[stage][NVN_SEPTEX_SLOT0 + k]; made |= tba_copy((int)(hk & 0xfffff), -1); }
                continue; }
            if (b->kind != NVN_RB_TEX || !b->f1d || (MTLTextureType)b->dtt != MTLTextureType2D) continue;
            made |= tba_copy((int)(tex_slot_h(S.tex[stage], S.img[stage], b->reg) & 0xfffff), b->f1d == 2); } }
    if (made && g_blit) { enc_b_end(g_blit); g_blit = nil; }   // the copies end their encoder: the next pass / dispatch begins with its barrier after them
}
static void draw(const p_draw *dw, const p_draw_idx *di);
static int defer_has_in_p(void) { return g_defer_pend != NULL; }
static int defer_has_active(void) { return g_defer_nact > 0; }
static int defer_slot_free(void) { for (int i = 0; i < 4; i++) if (!g_defer_slots[i].active) return i; return -1; }
static int defer_same_q_depth(const defer_t *a, const p_set_rt *q) {
    if (!a->q_rt.depth || !q->depth) return 1;
    return sub_eq(&a->q_rt, 8, q, 8);
}
static int defer_next(int at_q_only, uint64_t after) {   // Slot number of the next active group (smallest creation serial that is > after); returns −1 if none
    int best = -1; for (int i = 0; i < 4; i++) { const defer_t *d = &g_defer_slots[i]; if (!d->active || (at_q_only && !d->at_q) || d->born <= after) continue; if (best < 0 || d->born < g_defer_slots[best].born) best = i; }
    return best;
}
static void defer_release_one(defer_t *d) { if (d->active) { g_defer_nact--; if (d->at_q) g_defer_natq--; if (d->in_p) g_defer_pend = NULL; } for (int i = 0; i < d->n; i++) free(d->snap[i].S_); memset(d, 0, sizeof *d); }
static void defer_clear_all(void) { for (int i = 0; i < 4; i++) defer_release_one(&g_defer_slots[i]); g_defer_nact = g_defer_natq = 0; g_defer_pend = NULL; }
static int hoist_take(const uint8_t *p) { for (int i = 0; i < g_hoist_n; i++) if (g_hoist_skip[i] == p) { g_hoist_skip[i] = g_hoist_skip[--g_hoist_n]; return 1; } return 0; }
enum { DS_FREE = 0, DS_USED = 1, DS_RET = 2 };
static int g_ds_why; static int g_ds_scanned; static int g_ds_need;   // g_ds_need: need accumulated during the scan, 1 depth 2 stencil   // Diagnostics: the opcode that triggered the 'used' verdict (for a draw, records 1000 + dt*100 + dw*10 + st), and the number of ops scanned
// 前瞻裡跟著走的裁剪和條件繪製：判斷掃到的深度清除會不會結束這一遍（DM_NVN_NOLOAD_DS，Mac 缺省開；參考 nxnative 5a2455986，MIT）
static int noload_ds_on(void) { return s2a_port_sw(S2A_SW_NOLOAD_DS); }
typedef struct { p_scissor sc; int has_sc, run; } clr_trk;   // run：清除一定會執行（條件繪製沒開、或明確設成一定畫）
static clr_trk g_ds_clr;   // ds_scan 用
static clr_trk clr_trk_now(void) { return (clr_trk){R.sc, R.has_sc, !g_rc_skip}; }
static void clr_track(clr_trk *t, uint32_t op, const void *a) {
    if (op == OP_SCISSOR) { t->sc = *(const p_scissor *)a; t->has_sc = 1; }
    else if (op == OP_RENDER_COND) t->run = ((const p_render_cond *)a)->mode == 2;   // 3 = 跳過；0 / 1 看 GPU 寫的值，前瞻不知道
}
static int ds_clear_ends(const clr_trk *t, const p_clear_ds *c) {
    if (!noload_ds_on()) return 0;
    const tex_t *d = R.rt.depth; NSUInteger lv = d && R.rt.has_dview && R.rt.dview.set_levels ? R.rt.dview.base_level : 0;
    const int sc[4] = {t->sc.x, t->sc.y, t->sc.w, t->sc.h};
    return nvn_ds_clear_ends(t->run, d != NULL, (unsigned)c->stencil_mask, t->has_sc, sc, d ? (long)mip_extent(d->d.width, lv) : 0,
                             d ? (long)mip_extent(d->d.target == 0 || d->d.target == 3 ? 1 : d->d.height, lv) : 0);   // 大小的算法同 scissor_full
}
static int ds_scan(const uint8_t *p, ds_st *ds, int depth) {
    for (int guard = 0; guard < 1000000; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h);
        if (rec_bad(h)) { rec_bad_red("depth-stencil lookahead", p, h, NULL, NULL); return DS_USED; }
        const void *a = p + 8; g_ds_scanned++;
        if (g_hoist_n && hoist_skipped(p)) { p += h.size; continue; }   // Clear pass already executed early
        switch (h.op) {
            case OP_END: return DS_RET;
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_CALL: { uint64_t t; if (nvn_cmd_call_resolve_rec(a, h.size, &t) < 0) break; if (depth >= 8) return DS_USED;
                int r = ds_scan((const uint8_t *)t, ds, depth + 1); if (r != DS_RET) return r; break; }
            case OP_UPDATE_UB: if (ubd_on()) break; return DS_FREE;   // deferred in-pass updates (ubd_on) no longer end the pass: keep scanning, or a later draw in this pass that needs depth would find it unattached
            case OP_SET_RT: case OP_COPY_B2B: case OP_CLEAR_BUF: case OP_COPY_B2T: case OP_COPY_T2B: case OP_COPY_T2T: case OP_CLEAR_TEX: case OP_DISPATCH: case OP_DLSS: return DS_FREE;
            case OP_SCISSOR: case OP_RENDER_COND: clr_track(&g_ds_clr, h.op, a); break;
            case OP_CLEAR_DS: if (ds_clear_ends(&g_ds_clr, a)) return DS_FREE; g_ds_why = h.op; return DS_USED;   // 整張清：這一遍到此為止，之前累計的需要就是全部
            case OP_CLEAR_COLOR: case OP_DRAW_TEX: g_ds_why = h.op; return DS_USED;   // DrawTexture: not analysed, the pass keeps its depth / stencil
            case OP_BIND_STATE: { const p_bind_state *b = a; if (b->kind == 5) memcpy(ds, b->bytes, sizeof *ds); break; }
            case OP_DRAW: case OP_DRAW_IDX: case OP_MULTI_DRAW:   // Depth test / write → depth needed; stencil test → stencil needed; can stop once both are needed
                g_ds_need |= (ds->dt || ds->dw ? 1 : 0) | (ds->st ? 2 : 0);
                if (g_ds_need == 3) { g_ds_why = 1000 + ds->dt * 100 + ds->dw * 10 + ds->st; return DS_USED; } break;
            default: break;
        }
        p += h.size;
    }
    return DS_USED;
}
// Store lookahead decision (command by command, in real replay order):
//   Redundant: after being set as an attachment again and before any draw, it is cleared in full (color: all four channels of that index written; depth: depth clear; stencil: all 8 stencil bits cleared. Depth and stencil are decided separately and their write-back is set separately)
//   Needed: at a draw / dispatch it is bound to a texture or image slot of any stage (including ones already bound when the scan starts); used as copy source / copy destination / texture-clear target; drawn before cleared after becoming an attachment again (load)
// Different levels / layers of the same texture are decided separately (a downsample chain writes level k and reads level k−1); a sampler binding counts as a read of the whole texture (conservative)
static const uint8_t *g_exec_cur;   // The op currently being replayed (inclusive)
static void sd_need(sd_att *t, int why) { if (!t->state) { t->state = 1; t->why = (uint8_t)why; } }   // why: 1 a draw reads it as a texture 2 as an attachment, drawn before cleared 3 copy 4 texture clear 5 scanned to the end undecided 6 no start point / index unavailable
static int sdx_decide(uint8_t st[SD_MAX]);   // Store lookahead decision (for the index see nvn_be_sub_index)
static void sd_finish(void) {
    if (!g_nsd) return;
    if (!tbdr_on()) {   // TBDR set off: write back everything except an attachment loaded and not written in this pass (udc_on, needs no reader inference)
        for (int i = 0; i < g_nsd; i++) { sd_att *t = &g_sd[i]; int dead = (udc_on() && t->load && !t->wrote) || (t->lskip && !t->wrote); MTLStoreAction sa = dead ? MTLStoreActionDontCare : MTLStoreActionStore;
            // not loaded (g_noload_mask) and still unwritten: nothing to write back, memory is the content. Written after all = the lookahead's proof was wrong (red; written back so the draws stay)
            if (t->lskip && t->wrote) { const nl_wit *w = &g_nlw[i]; g_noload_wrong++;   // the first 8 with where the first write came from (g_nlw), then counts at powers of two
                if (g_noload_wrong <= 8) MLOG("【红】 color attachment ser=%llu was not loaded (proven unwritten to the pass end) but a draw wrote it: lookahead wrong (pass %llu, #%llu); first write: wwhy=%d (1 image 2 color mask 4 depth 5 stencil 6 imprecise encode) precise=%d (1 draw 0 encode 2 clear) pass %llu draw %llu vs=%s fs=%s gs=%s geo_program=%d geo_run=%d widen=%d wmode=%d; geometry draws in this pass %u",
                    (unsigned long long)t->ser, (unsigned long long)g_stat_pass, (unsigned long long)g_noload_wrong, w->wwhy, w->prec, (unsigned long long)w->pass, (unsigned long long)w->draw, w->vs, w->fs, w->gs, w->geo, w->run, w->wd, w->wdm, g_pass_geo);
                else if (!(g_noload_wrong & (g_noload_wrong - 1))) MLOG("【红】 color attachments not loaded but written (lookahead wrong): %llu so far", (unsigned long long)g_noload_wrong); }
            if (t->depth == 1) [g_enc setDepthStoreAction:sa]; else if (t->depth == 2) [g_enc setStencilStoreAction:sa]; else [g_enc setColorStoreAction:sa atIndex:(NSUInteger)t->idx];
            nst_del(t->ser);   // readout ③: memory holds this pass's content (stored, or never changed)
            g_sd_n_all++; if (dead) { g_sd_n_dead++; g_sd_dead_bytes += t->bytes; g_bw_store -= t->bytes; g_udc_saved_bytes += t->bytes; }
            PD("Z %llu %s ser=%llu lv%u sl%u %s load=%d wrote=%d wwhy=%d (TBDR set off)", g_stat_pass, t->depth == 1 ? "d" : t->depth == 2 ? "s" : "c", (unsigned long long)t->ser, t->lv, t->sl, dead ? "dontcare" : "store", t->load, t->wrote, t->wwhy); }
        g_nsd = 0; return; }
    uint8_t nst[SD_MAX];
    if (sdx_decide(nst)) { for (int i = 0; i < g_nsd; i++) if (nst[i] == 2) g_sd[i].state = 2; else sd_need(&g_sd[i], nst[i] >> 2); }
    else for (int i = 0; i < g_nsd; i++) sd_need(&g_sd[i], 6);   // Pass ended outside the list / index unavailable: always write back
    for (int i = 0; i < g_nsd; i++) {
        sd_att *t = &g_sd[i]; int udc_dead = udc_on() && t->load && !t->wrote;
        // A color attachment written in the same pass as the window texture does not enter the ledger: it is a link in the present chain, not a transient attachment that is 'reset every frame before use'.
        // The in-run 'upscale' pass writes two textures at once - scene texture + window texture - and the UI composite was merged into the same pass, so in-run nobody reads back the scene texture; as soon as the game stops drawing 3D (loading screen)
        // a separate composite pass samples it afterwards instead. 'About to enter the loading screen' is only known after the previous frame was submitted, so prediction cannot stop it: on iPad true fullscreen every install hits it once on the first act change
        // (the 2732×2048 attachment of frame N was not written back and is sampled for 4 consecutive frames starting at frame N+1; the key is permanently disabled). At the iPhone aspect ratio the same-size key already sees a reader during the trial period and is silently disabled.
        int xv_win = 0; for (int k = 0; k < R.rt.n && k < 8; k++) if (R.rt.color[k] && xv_present(R.rt.color[k]->serial)) xv_win = 1;
        uint64_t xtag = 0; int xvcand = xv_on() && !xv_win && t->depth == 0 && t->state != 2 && t->why == 5 && xv_first_good(t->ser, t->lv, t->sl) && !xv_present(t->ser)
                                        && !xv_disabled(xtag = xv_tag_pass(R.rt.color[t->idx], t->lv, t->idx, &R.rt));
        int xvdead = xvcand && xv_trial_get(xtag, 0) >= XV_TRIAL;   // Only after the trial period is the write-back really skipped
        if (xvcand && !xvdead) xv_set(t->ser, t->lv, t->sl, XV_PROBE, xtag);   // Trial period: write back as usual, only track the next touch
        int dead = t->state == 2 || udc_dead || xvdead; MTLStoreAction sa = dead ? MTLStoreActionDontCare : MTLStoreActionStore;
        if (xvdead) { xv_set(t->ser, t->lv, t->sl, XV_INVALID, xtag); g_xv_dc++; }
        if ((t->state == 2 && !udc_dead) || xvdead) nst_put(t->ser); else nst_del(t->ser);   // readout ③ (see nst_note)
        if (t->depth == 1) [g_enc setDepthStoreAction:sa]; else if (t->depth == 2) [g_enc setStencilStoreAction:sa]; else [g_enc setColorStoreAction:sa atIndex:(NSUInteger)t->idx];
        g_sd_n_all++; if (dead) { g_sd_n_dead++; g_sd_dead_bytes += t->bytes; g_bw_store -= t->bytes; if (udc_dead) g_udc_saved_bytes += t->bytes; }
        if (!t->state) t->why = 5;
        PD("Z %llu %s ser=%llu lv%u sl%u %s why=%d by=%s slot=%d", g_stat_pass, t->depth == 1 ? "d" : t->depth == 2 ? "s" : "c", (unsigned long long)t->ser, t->lv, t->sl, xvdead ? "dontcare-xv" : dead ? "dontcare" : "store", dead ? 0 : t->why, t->why == 1 && t->wkey ? t->wkey : "-", t->wslot);
        if (udc_on()) PD("U %llu %s ser=%llu lv%u sl%u runtime=%s reason=%s state=%d load=%d", g_stat_pass, t->depth == 1 ? "d" : t->depth == 2 ? "s" : "c", (unsigned long long)t->ser, t->lv, t->sl, t->wrote ? "written" : "unwritten", t->wwhy == 1 ? "image_write" : t->wwhy == 2 ? "color_write_mask" : t->wwhy == 3 ? "fragment_output" : t->wwhy == 4 ? "depth_write" : t->wwhy == 5 ? "stencil_write" : "none", t->state, t->load);
    }
    g_nsd = 0;
}
// Continue scanning in real replay order: current list -> callers at each level (return stack from the top down) -> remaining handles of this submit; the render pass necessarily ends when the submit ends (rp_flush before commit)
// Coverage proof (holds only if all are satisfied; anything unrecognized is treated as not holding):
//   Shader: the vertex position xyz is taken as-is from one vertex attribute, w is 1 or the same attribute's .w (dmsh_build raster_facts); the fragment does not discard, does not write sample_mask, and writes this color index
//   State: this attachment has no blending, a full write mask, no alpha-to-coverage, fill mode, no depth test (or ALWAYS), no stencil test, single sample, not 3D
//   Vertices: non-indexed or 16 / 32-bit indexed draws, with indices and positions both read from CPU-visible pool memory; the scissor / viewport / geometry / winding / depth clipping decisions are in nvn_cover.h (pure functions, with unit tests)
// Read out attribute a of all vertices of this draw (non-indexed or 16 / 32-bit indexed; vertex number = first + k or index value + base_vertex), with missing components filled with 0 / 1 per the fetch rules.
// Returns 0 on success, a reason code on failure (6 vertex count / index type, 7 attribute index, 8 format / stream, 9 out of bounds, 10 address)
static int attr_read(int a, const p_draw *dw, const p_draw_idx *di, float P[64][4]) {
    int n = dw ? dw->count : di->count;
    if (n < 1 || n > 64 || (dw && dw->first < 0) || (di && (di->itype < 1 || di->itype > 2))) return 6;
    if (a < 0 || a >= S.nattr || S.attr[a].stream >= 16) return 7;
    va_st at = S.attr[a]; vs_st sm = S.stream[at.stream]; NVNbufferRange vb = S.vbuf[at.stream];
    MTLVertexFormat vf = vfmt(at.fmt); int nc = vf == MTLVertexFormatFloat2 ? 2 : vf == MTLVertexFormatFloat3 ? 3 : vf == MTLVertexFormatFloat4 ? 4 : 0;
    if (!nc || !sm.stride || sm.divisor || !vb.address) return 8;
    const uint8_t *ib = NULL; int isz = di ? (di->itype == 1 ? 2 : 4) : 0;
    if (di && pend_hits(di->ibuf, (uint64_t)n * isz)) return 10;   // indices written by a copy / update earlier in this submission: the CPU still sees the old ones
    if (di) { void *m; uint64_t o; if (!nvn_be_addr(di->ibuf, (uint64_t)n * isz, &m, &o) || !(ib = [(__bridge id<MTLBuffer>)m contents])) return 10; ib += o; }
    for (int k = 0; k < n; k++) {
        int64_t vid = dw ? (int64_t)dw->first + k : (isz == 2 ? (int64_t)((const uint16_t *)ib)[k] : (int64_t)((const uint32_t *)ib)[k]) + di->base_vertex;
        uint64_t off = (uint64_t)vid * sm.stride + at.offset;
        if (vid < 0 || off + 4 * nc > vb.size) return 9;
        if (pend_hits(vb.address + off, 4 * nc)) return 10;   // position written on the GPU earlier in this submission
        void *mb; uint64_t mo; const uint8_t *base;
        if (!nvn_be_addr(vb.address + off, 4 * nc, &mb, &mo) || !(base = [(__bridge id<MTLBuffer>)mb contents])) return 10;
        float v[4] = {0, 0, 0, 1}; memcpy(v, base + mo, 4 * nc); memcpy(P[k], v, sizeof v);
    }
    return 0;
}
// S2Arm widen geometry (11-06, the direct path's port of the generic mode's WidenRenderer.GeomCoversNow): the widen core calls wd_geom_cb on a draw that is a
//   candidate for "shrink + push" (a native-size layer whose canvas-edge vertices go to the screen edge); it only holds for a layer that covers the whole canvas.
//   The vertex shader's position slice (json pos_slice) is interpreted on the CPU per vertex of this draw (s2a_widen_geom): attributes through attr_read (indices,
//   pools, GPU writes queued in this submission all refused the same way), uniforms from guest memory (the game's own values, not the widen-rewritten copy).
//   Returns 1 covers (NDC x reaches -1 and +1), 0 part of the canvas, -1 cannot tell, -2 no slice (libraries built before 11-06: unchanged behaviour)
static const p_draw *g_wdg_dw; static const p_draw_idx *g_wdg_di; static __unsafe_unretained NvProg *g_wdg_pr;
typedef struct { const p_draw *dw; const p_draw_idx *di; NvShader *vs; int n; uint32_t vid[2048]; int prev_binding, prev_reg; } wdg_ctx;
// Vertex attribute formats the geometry check decodes (what the shader sees after the fetch: normalized -> float, integer -> integer bits); packed / RG11B10 are refused
static int wdg_fmt(MTLVertexFormat f, int *kind, int *comps, int *csz) {   // kind: 0 f32, 1 f16, 2 unorm, 3 snorm, 4 uint, 5 sint
    switch (f) {
#define WF(F, K, N, Z) case F: *kind = K; *comps = N; *csz = Z; return 1;
        WF(MTLVertexFormatFloat, 0, 1, 4) WF(MTLVertexFormatFloat2, 0, 2, 4) WF(MTLVertexFormatFloat3, 0, 3, 4) WF(MTLVertexFormatFloat4, 0, 4, 4)
        WF(MTLVertexFormatHalf, 1, 1, 2) WF(MTLVertexFormatHalf2, 1, 2, 2) WF(MTLVertexFormatHalf3, 1, 3, 2) WF(MTLVertexFormatHalf4, 1, 4, 2)
        WF(MTLVertexFormatUCharNormalized, 2, 1, 1) WF(MTLVertexFormatUChar2Normalized, 2, 2, 1) WF(MTLVertexFormatUChar3Normalized, 2, 3, 1) WF(MTLVertexFormatUChar4Normalized, 2, 4, 1)
        WF(MTLVertexFormatCharNormalized, 3, 1, 1) WF(MTLVertexFormatChar2Normalized, 3, 2, 1) WF(MTLVertexFormatChar3Normalized, 3, 3, 1) WF(MTLVertexFormatChar4Normalized, 3, 4, 1)
        WF(MTLVertexFormatUShortNormalized, 2, 1, 2) WF(MTLVertexFormatUShort2Normalized, 2, 2, 2) WF(MTLVertexFormatUShort3Normalized, 2, 3, 2) WF(MTLVertexFormatUShort4Normalized, 2, 4, 2)
        WF(MTLVertexFormatShortNormalized, 3, 1, 2) WF(MTLVertexFormatShort2Normalized, 3, 2, 2) WF(MTLVertexFormatShort3Normalized, 3, 3, 2) WF(MTLVertexFormatShort4Normalized, 3, 4, 2)
        WF(MTLVertexFormatUChar, 4, 1, 1) WF(MTLVertexFormatUChar2, 4, 2, 1) WF(MTLVertexFormatUChar3, 4, 3, 1) WF(MTLVertexFormatUChar4, 4, 4, 1)
        WF(MTLVertexFormatChar, 5, 1, 1) WF(MTLVertexFormatChar2, 5, 2, 1) WF(MTLVertexFormatChar3, 5, 3, 1) WF(MTLVertexFormatChar4, 5, 4, 1)
        WF(MTLVertexFormatUShort, 4, 1, 2) WF(MTLVertexFormatUShort2, 4, 2, 2) WF(MTLVertexFormatUShort3, 4, 3, 2) WF(MTLVertexFormatUShort4, 4, 4, 2)
        WF(MTLVertexFormatShort, 5, 1, 2) WF(MTLVertexFormatShort2, 5, 2, 2) WF(MTLVertexFormatShort3, 5, 3, 2) WF(MTLVertexFormatShort4, 5, 4, 2)
        WF(MTLVertexFormatUInt, 4, 1, 4) WF(MTLVertexFormatUInt2, 4, 2, 4) WF(MTLVertexFormatUInt3, 4, 3, 4) WF(MTLVertexFormatUInt4, 4, 4, 4)
        WF(MTLVertexFormatInt, 5, 1, 4) WF(MTLVertexFormatInt2, 5, 2, 4) WF(MTLVertexFormatInt3, 5, 3, 4) WF(MTLVertexFormatInt4, 5, 4, 4)
#undef WF
        default: return 0;
    }
}
static int wdg_attr(void *u, int loc, int lane, uint32_t vid, uint32_t iid, uint32_t *bits) {
    (void)u;
    if (loc < 0 || loc >= S.nattr || lane < 0 || lane > 3 || S.attr[loc].stream >= 16) return 0;
    va_st at = S.attr[loc]; vs_st sm = S.stream[at.stream]; NVNbufferRange vb = S.vbuf[at.stream];
    int kind, comps, csz; MTLVertexFormat vf = vfmt(at.fmt);
    if (!wdg_fmt(vf, &kind, &comps, &csz) || !vb.address) { static uint64_t nl; if (nl++ < 12) MLOG("S2Arm widen geometry: attribute %d format not decodable (nvn fmt %#x, mtl %lu)", loc, at.fmt, (unsigned long)vf); return 0; }
    if (lane >= comps) { *bits = lane == 3 ? (kind >= 4 ? 1u : 0x3f800000u) : 0; return 1; }   // fetch rule: missing components 0, w 1
    uint64_t idx = sm.divisor ? iid / sm.divisor : vid;
    uint64_t off = idx * sm.stride + at.offset + (uint64_t)lane * csz;
    if (off + csz > vb.size || pend_hits(vb.address + off, csz)) return 0;   // out of the buffer / written on the GPU earlier in this submission
    void *mb; uint64_t mo; const uint8_t *p;
    if (!nvn_be_addr(vb.address + off, csz, &mb, &mo) || !(p = [(__bridge id<MTLBuffer>)mb contents])) return 0;
    p += mo; float f; uint32_t r;
    switch (kind) {
        case 0: memcpy(&r, p, 4); *bits = r; return 1;
        case 1: { __fp16 h; memcpy(&h, p, 2); f = (float)h; break; }
        case 2: f = csz == 1 ? p[0] / 255.0f : (float)(*(const uint16_t *)p) / 65535.0f; break;
        case 3: f = csz == 1 ? fmaxf((int8_t)p[0] / 127.0f, -1.0f) : fmaxf(*(const int16_t *)p / 32767.0f, -1.0f); break;
        case 4: *bits = csz == 1 ? p[0] : csz == 2 ? *(const uint16_t *)p : *(const uint32_t *)p; return 1;
        default: { int32_t v = csz == 1 ? (int8_t)p[0] : csz == 2 ? *(const int16_t *)p : *(const int32_t *)p; memcpy(bits, &v, 4); return 1; }
    }
    memcpy(bits, &f, 4); return 1;
}
static int wdg_ubo(void *u, int binding, int off, uint32_t *bits) {
    // One position evaluation may fetch many words from the same
    // binding. Cache only its register, never a value or an address.
    wdg_ctx *c = u;
    int reg = c->prev_reg;
    if (reg == -2 || binding != c->prev_binding) {
        reg = -2;
        for (NSArray *e in c->vs->posu) if ([e isKindOfClass:[NSArray class]] && e.count == 2 && [e[0] intValue] == binding) { reg = [e[1] intValue]; break; }
        c->prev_binding = binding;
        c->prev_reg = reg;
    }
    if (reg == -1) {   // the shader's own constant segment c1 (json c1, as loaded into rf.c1)
        if (off < 0 || !c->vs->rf.c1 || (uint32_t)off + 4 > c->vs->rf.c1_len) return 0;
        memcpy(bits, c->vs->rf.c1 + off, 4); return 1; }
    if (reg < 0 || reg >= 16 || off < 0) { static uint64_t nl; if (nl++ < 12) MLOG("S2Arm widen geometry: uniform binding %d has no register in pos_ubo (driver slot)", binding); return 0; }
    const p_bind_buf *b = &S.ubo[0][reg];
    if (!b->addr || (uint64_t)off + 4 > b->size) return 0;
    uint64_t a = b->addr + (uint64_t)off;
    if (g_nubd && ubd_hits(a, a + 4)) {
        if (!ubd_covers(a, a + 4)) return 0;
        ubd_read(a, 4, bits); return 1;
    }
    if (pend_hits(a, 4)) {
        uint64_t g; const uint8_t *cp;
        if (ubp_get(a, a + 4, &g, &cp)) { ubq_cpu(g_ubp_q); memcpy(bits, cp, 4); return 1; }
        int kind; if (pend_read(a, 4, bits, &kind)) return 1;
        return 0;
    }
    const uint8_t *hp = nvn_host_ptr(a, 4);
    if (!hp) return 0;
    memcpy(bits, hp, 4); return 1;
}
static int wd_geom_why(int r, const char *why, const char *key) { static uint64_t n; if (n++ < 24) MLOG("S2Arm widen geometry: vs %s cannot tell (%s)", key ? key : "-", why); return r; }
static int wd_geom_data(float *positions) {
    const p_draw *dw = g_wdg_dw; const p_draw_idx *di = g_wdg_di; NvProg *pr = g_wdg_pr;
    NvShader *vs = pr ? pr->sh[0] : NULL;
    if (!vs || !vs->posb) return -2;
    if (vs->pos_st == 0) { NSData *d = [[NSData alloc] initWithBase64EncodedString:vs->posb options:0]; vs->pos = d; vs->pos_st = d.length ? 1 : -1; }
    if (vs->pos_st < 0) return wd_geom_why(-1, "bad slice", vs->key);
    if ((dw && dw->ind) || (di && di->ind) || (!dw && !di)) return wd_geom_why(-1, "indirect / no draw", vs->key);   // indirect: the vertex count is on the GPU
    int n = dw ? dw->count : di->count, inst = dw ? dw->instances : di->instances;
    if (n < 1 || n > 2048) return wd_geom_why(-1, "vertex count not 1..2048", vs->key);
    // The panel path writes at most six XY pairs. The coverage query
    // below still accepts the full position range, including masked layers.
    if (positions && (n > 6 || inst != 1 || (dw ? dw->base_instance : di->base_instance))) return -1;
    if (inst > 4) return 0;   // instanced scatter (more than 4 instances) is not a canvas-covering quad (same as GeomCoversNow)
    static wdg_ctx c; c.dw = dw; c.di = di; c.vs = vs; c.n = n; c.prev_reg = -2;
    if (dw) { for (int k = 0; k < n; k++) c.vid[k] = (uint32_t)(dw->first + k); }
    else {
        int isz = di->itype == 1 ? 2 : di->itype == 2 ? 4 : 0; if (!isz || pend_hits(di->ibuf, (uint64_t)n * isz)) return wd_geom_why(-1, "index type / GPU-written indices", vs->key);
        void *m; uint64_t o; const uint8_t *ib; if (!nvn_be_addr(di->ibuf, (uint64_t)n * isz, &m, &o) || !(ib = [(__bridge id<MTLBuffer>)m contents])) return wd_geom_why(-1, "index buffer not CPU-visible", vs->key); ib += o;
        for (int k = 0; k < n; k++) c.vid[k] = (uint32_t)((isz == 2 ? ((const uint16_t *)ib)[k] : ((const uint32_t *)ib)[k]) + di->base_vertex);
    }
    s2a_widen_geom_env env = {wdg_attr, wdg_ubo, &c};
    if (positions) {
        if (di && S.restart.on) {
            uint32_t cut = S.restart.index & (di->itype == 1 ? 0xffffu : UINT32_MAX);
            for (int k = 0; k < n; k++) if (c.vid[k] - (uint32_t)di->base_vertex == cut) return -1;
        }
        return s2a_widen_positions(strtoull(vs->key,NULL,16),vs->pos.bytes,(int)vs->pos.length,c.vid,n,0,&env,positions);
    }
    float lox = 1e30f, hix = -1e30f, loy = 1e30f, hiy = -1e30f;
    for (int i = 0; i < (inst < 1 ? 1 : inst); i++) {
        float mm[4]; int r = s2a_widen_geom_xy(strtoull(vs->key, NULL, 16), vs->pos.bytes, (int)vs->pos.length, c.vid, n, (uint32_t)i, &env, mm);
        if (r < 0) return wd_geom_why(-1, s2a_widen_geom_why(), vs->key);
        if (mm[0] < lox) lox = mm[0]; if (mm[1] > hix) hix = mm[1];
        if (mm[2] < loy) loy = mm[2]; if (mm[3] > hiy) hiy = mm[3];
    }
    int rx = lox <= -1.0f + 1e-3f && hix >= 1.0f - 1e-3f;
    int ry = loy <= -1.0f + 1e-3f && hiy >= 1.0f - 1e-3f;
    int r = (rx ? 1 : 0) | (ry ? 2 : 0);
    static uint64_t nlog; if (nlog++ < 32) MLOG("S2Arm widen geometry: vs %s draw %d vertices x%d instances: NDC x [%.3f, %.3f] y [%.3f, %.3f] -> mask %d", vs->key, n, inst < 1 ? 1 : inst, lox, hix, loy, hiy, r);
    return r;
}
static int wd_geom_cb(void) { return wd_geom_data(NULL); }
// Positions of a pass-opening draw whose vertex shader computes them (full-screen triangles made from the vertex number, quads scaled by a uniform block): the CPU interpreter
//   behind wd_geom_data runs the position slice. Its inputs are the game's bytes, so every read refuses memory the GPU still writes (this submission's storage writes and copies,
//   earlier submissions still running). At most 6 vertices, instance 0; DM_NVN_FDPOS=0 turns it off.
// The inputs read and the result are kept per shader: the same inputs give the same positions, so a repeat only reads them again. A shader that keeps evaluating without covering stops being tried.
enum { FDP_N = 256, FDP_V = 6, FDP_RD = 96, FDP_GIVE_UP = 32 };
typedef struct { uint8_t ubo, lane; int slot, off; uint32_t vid, bits; } fdp_rd;
typedef struct { uint64_t key; uint8_t n, valid, misses, never; int nrd; uint32_t vid[FDP_V]; float P[FDP_V][4]; fdp_rd rd[FDP_RD]; } fdp_ent;
static fdp_ent *g_fdp_rec;   // the entry the callbacks record into; NULL when its list is full
static uint64_t g_fdp_eval, g_fdp_same, g_fdp_cover;
static int fdp_busy(uint64_t a, uint64_t n) { return g_sbw_over || sbw_hits(a, a + n) || gw_live(a, a + n); }
static int fdp_attr_raw(wdg_ctx *c, int loc, int lane, uint32_t vid, uint32_t iid, uint32_t *bits) {
    if (loc < 0 || loc >= S.nattr || S.attr[loc].stream >= 16) return 0;
    vs_st sm = S.stream[S.attr[loc].stream]; NVNbufferRange vb = S.vbuf[S.attr[loc].stream];
    uint64_t off = (uint64_t)(sm.divisor ? iid / sm.divisor : vid) * sm.stride + S.attr[loc].offset;
    if (!vb.address || off + 16 < off || off >= vb.size || fdp_busy(vb.address + off, MIN(16ull, vb.size - off))) return 0;   // no format is wider than 16 bytes
    return wdg_attr(c, loc, lane, vid, iid, bits);
}
static int fdp_ubo_raw(wdg_ctx *c, int binding, int off, uint32_t *bits) {
    int reg = -2;
    for (NSArray *e in c->vs->posu) if ([e isKindOfClass:[NSArray class]] && e.count == 2 && [e[0] intValue] == binding) { reg = [e[1] intValue]; break; }
    if (reg >= 0 && reg < 16 && off >= 0) { const p_bind_buf *b = &S.ubo[0][reg]; if (!b->addr || (uint64_t)off + 4 > b->size || fdp_busy(b->addr + (uint64_t)off, 4)) return 0; }
    return wdg_ubo(c, binding, off, bits);
}
static void fdp_note(fdp_rd r) { fdp_ent *e = g_fdp_rec; if (!e) return; if (e->nrd == FDP_RD) { g_fdp_rec = NULL; return; } e->rd[e->nrd++] = r; }
static int fdp_attr(void *u, int loc, int lane, uint32_t vid, uint32_t iid, uint32_t *bits) {
    if (!fdp_attr_raw(u, loc, lane, vid, iid, bits)) return 0;
    fdp_note((fdp_rd){0, (uint8_t)lane, loc, 0, vid, *bits}); return 1;
}
static int fdp_ubo(void *u, int binding, int off, uint32_t *bits) {
    if (!fdp_ubo_raw(u, binding, off, bits)) return 0;
    fdp_note((fdp_rd){1, 0, binding, off, 0, *bits}); return 1;
}
static int fdp_on(void) { return s2a_port_sw(S2A_SW_FDPOS); }
// 0 with P filled, or the reason (g_fd_why)
static int fdp_positions(__unsafe_unretained NvProg *pr, const p_draw *dw, const p_draw_idx *di, float P[64][4], fdp_ent **ent) {
    __unsafe_unretained NvShader *vs = pr->sh[0]; *ent = NULL;
    int n = dw ? dw->count : di->count, inst = dw ? dw->instances : di->instances;
    if (!fdp_on() || !vs->posb || vs->layer_out || pr->sh[2] || pr->sh[3] || pr->sh[4] || wd_on() > 0) return 2;   // widening moves positions and rewrites uniform blocks after this point
    if (n > FDP_V || inst < 1 || (dw ? dw->ind || dw->first < 0 || dw->base_instance : di->ind || di->base_instance)) return 6;
    static fdp_ent tab[FDP_N]; static wdg_ctx c;
    uint64_t key = strtoull(vs->key, NULL, 16); fdp_ent *e = &tab[(key * 0x9E3779B97F4A7C15ull) >> 56];
    if (e->key != key) { memset(e, 0, offsetof(fdp_ent, rd)); e->key = key; }
    if (e->never) return 2;
    uint32_t vid[FDP_V];
    if (dw) for (int k = 0; k < n; k++) vid[k] = (uint32_t)(dw->first + k);
    else {
        int isz = di->itype == 1 ? 2 : di->itype == 2 ? 4 : 0; uint64_t len = (uint64_t)n * isz; void *m; uint64_t o; const uint8_t *ib;
        if (!isz || pend_hits(di->ibuf, len) || fdp_busy(di->ibuf, len) || !nvn_be_addr(di->ibuf, len, &m, &o) || !(ib = [(__bridge id<MTLBuffer>)m contents])) return 10;
        ib += o;
        for (int k = 0; k < n; k++) {
            uint32_t x = isz == 2 ? ((const uint16_t *)ib)[k] : ((const uint32_t *)ib)[k];
            if (S.restart.on && x == (S.restart.index & (isz == 2 ? 0xffffu : UINT32_MAX))) return 10;
            vid[k] = x + (uint32_t)di->base_vertex;
        }
    }
    if (vs->pos_st == 0) { NSData *d = [[NSData alloc] initWithBase64EncodedString:vs->posb options:0]; vs->pos = d; vs->pos_st = d.length ? 1 : -1; }
    if (vs->pos_st < 0) return 2;
    c.dw = dw; c.di = di; c.vs = vs; c.n = n; c.prev_reg = -2; c.prev_binding = -1;
    int same = e->valid && e->n == n && !memcmp(e->vid, vid, 4 * (size_t)n);
    for (int k = 0; same && k < e->nrd; k++) {
        const fdp_rd *r = &e->rd[k]; uint32_t b = 0;
        same = (r->ubo ? fdp_ubo_raw(&c, r->slot, r->off, &b) : fdp_attr_raw(&c, r->slot, r->lane, r->vid, 0, &b)) && b == r->bits;
    }
    if (same) g_fdp_same++;
    else {
        e->valid = 0; e->nrd = 0; e->n = (uint8_t)n; memcpy(e->vid, vid, 4 * (size_t)n); g_fdp_rec = e; g_fdp_eval++;
        s2a_widen_geom_env env = {fdp_attr, fdp_ubo, &c};
        int r = s2a_widen_clip(key, vs->pos.bytes, (int)vs->pos.length, vid, n, &env, &e->P[0][0]);
        int kept = g_fdp_rec != NULL; g_fdp_rec = NULL;
        if (++e->misses >= FDP_GIVE_UP || r == -2) e->never = 1;   // first_draw_covers clears both when the draw covers
        if (r < 1) return 10;
        e->valid = (uint8_t)kept;
    }
    memcpy(P, e->P, sizeof e->P[0] * (size_t)n); *ent = e;
    return 0;
}
static int first_draw_covers(int i, id<MTLTexture> t, NSUInteger level) {
    const p_draw *dw = g_fd_dw; const p_draw_idx *di = g_fd_di;
    int n = dw ? dw->count : di->count, prim = dw ? dw->prim : di->prim;
    __unsafe_unretained NvProg *pr = S.prog ? prog_get(S.prog) : nil; if (!pr) return g_fd_why = 1, 0;
    NvShader *vs = pr->sh[0], *fs = pr->sh[1];
    if (!vs || !fs || fs->rf.may_discard || fs->rf.writes_smask || !(fs->rf.color_mask >> i & 1)) return g_fd_why = 2, 0;
    if (!t || t.sampleCount != 1 || t.textureType == MTLTextureType3D) return g_fd_why = 3, 0;
    if ((S.color.blend_en >> i & 1) || ((S.chmask.mask >> (4 * i)) & 0xf) != 0xf || S.ms.a2c || S.poly.mode != NVN_POLYGON_MODE_FILL) return g_fd_why = 4, 0;
    if (R.rt.depth && ((S.ds.dt && S.ds.df != NVN_DEPTH_FUNC_ALWAYS) || S.ds.st)) return g_fd_why = 5, 0;
    if (n < 3 || n > 64) return g_fd_why = 6, 0;
    int sc[4] = {R.sc.x, R.sc.y, R.sc.w, R.sc.h}; float vp[4] = {S.vp[0][0], S.vp[0][1], S.vp[0][2], S.vp[0][3]};
    NSUInteger cw, ch; rs_canvas(t, level, &cw, &ch);   // S2Arm internal resolution: the viewport / scissor are canvas units, so is the target here (= the storage when not scaled)
    if (!nvn_cover_area(S.has_vp, vp, R.has_sc, sc, (long)cw, (long)ch)) return g_fd_why = 11, 0;
    float P[64][4]; fdp_ent *fe = NULL; int why = vs->rf.pos_attr >= 0 ? attr_read(vs->rf.pos_attr, dw, di, P) : fdp_positions(pr, dw, di, P, &fe);
    if (why) return g_fd_why = why, 0;
    if (vs->rf.pos_attr >= 0 && vs->rf.pos_w1) for (int k = 0; k < n; k++) P[k][3] = 1.0f;   // Position w is the constant 1 (the attribute's .w is not taken)
    g_fd_why = 11;
    int cov = nvn_cover((const float (*)[4])P, n, prim, (int)S.poly.cull, ((S.poly.front == NVN_FRONT_FACE_CCW) != (s2a_nvn_rast_flip != 0)) != atomic_load_explicit(&g_origin_ll, memory_order_relaxed),   // NDC counter-clockwise is front: Metal's winding (see the draw), mirrored by the lower-left viewport flip
                     S.has_vp, vp, R.has_sc, sc, (long)cw, (long)ch);
    if (cov && fe) {
        fe->misses = 0; fe->never = 0;
        if (!(++g_fdp_cover & (g_fdp_cover - 1))) MLOG("full-coverage first draws proven from computed positions: %llu so far (positions evaluated %llu times, same inputs %llu times)",
            (unsigned long long)g_fdp_cover, (unsigned long long)g_fdp_eval, (unsigned long long)g_fdp_same);
    }
    return cov;
}

int nvn_dpool_base(const void *pool, int tex);   // hle_nvn.c: where a descriptor pool's IDs start in the host table
static int state_op_other(uint32_t op, const void *a, uint32_t size) {
    switch (op) {
        case OP_SCISSOR: R.sc = *(const p_scissor *)a; R.has_sc = 1; break;
        // The pool bound when the draw runs, as on the GPU (a command buffer that binds none keeps the queue's): handles a shader reads from a uniform buffer are resolved only here,
        // so they take this base. Dark Souls Remastered keeps 12 sampler pools with different samplers under the same IDs and its map materials read their handles from uniform
        // memory; resolved in the first pool, the walls' tiling textures took a clamp-to-edge sampler and smeared sideways
        // NVN2 push constants: the bytes land in the slot now; the stages reading it re-encode their arguments (encode_args NVN_RB_PUSH)
        // OP_PUSH_CONST_PTR (Push*ConstantsDeferred): same, but the bytes are read from the game's pointer now, at replay (= submit), as the driver reads them when the queue processes the command buffer
        case OP_PUSH_CONST: case OP_PUSH_CONST_PTR: { const p_push_const *pc = a; int c = pc->compute ? 1 : 0;
            const void *src = op == OP_PUSH_CONST ? (const void *)(pc + 1) : (const void *)(uintptr_t)((const p_push_const_ptr *)a)->data;
            if (pc->offset + pc->size > NVN2_PUSH_BYTES || !src) break;
            uint8_t *dst = S.push[c][pc->slot & (NVN2_PUSH_SLOTS - 1)] + pc->offset;
            if (memcmp(dst, src, pc->size)) {
                memcpy(dst, src, pc->size); S.push_ver[c][pc->slot & (NVN2_PUSH_SLOTS - 1)] = ++g_push_seq;
                if (c) g_args_dirty[5] = 1; else memset(g_args_dirty, 1, 5);
            }
            break; }
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: { int tex = op == OP_SET_TEX_POOL, b = nvn_dpool_base(((const p_set_pool *)a)->pool, tex);
            if (b != (tex ? S.tex_base : S.samp_base)) { if (tex) S.tex_base = b; else S.samp_base = b; args_dirty_all(); }
            break; }
        // The compute stage has a binding of its own: a compute bind used to replace the one bound program, so a draw after a dispatch found the compute program (or none) and was
        // dropped, and a dispatch after a graphics bind found no compute shader. Hyrule Warriors: Age of Calamity interleaves them; its movie's NV12 → RGB draw was dropped and the intro played black
        case OP_BIND_PROGRAM: { p_bind_program bpt_; const p_bind_program *bp_ = bind_program_rec(a, size, &bpt_); const prog_t *bpp = prog_live(bp_);
            g_bind_last_mask = bp_->stages; g_bind_last_null = !bpp; g_bind_n++;   // 「绘制前没绑程序」那行红的现场（#1948）
            if ((bp_->stages & 0x20) && bpp != S.cprog) { S.cprog = bpp; args_dirty_all(); }
            if (bp_->stages & 0x1f) { const prog_t *np = bind_stages(bpp, bp_->stages & 0x1f); if (np != S.prog) { S.prog = np; g_pso_dirty = 1; args_dirty_all(); } }
            break; }
        case OP_BIND_VATTR: {   // formats as the vertex fetch reads them (nvn_vattr_fmt_canon: RGBX → RGB), compared after that so a rebind of the same state stays clean
            const p_bind_vattr *b = a; va_st at[16];
            const int n = b->n > 16 ? 16 : b->n;   // 本文件的状态表（S.attr / PSO 键）只收 16 条：Metal 顶点属性号 16–30 给影子整数输入（DshVin SLOT0）
            g_vattr_bound = b->n;   // 游戏绑了几条：16 号起只有顶点着色器读到才缺，读到的那支在 pso_key_fill 报红（D-P3D5）
            if (b->n > 16) { static int once; if (!once++) MLOG("BindVertexAttribState n=%d：状态表收前 16 条；第 16 号起的属性只有顶点着色器读到才缺（读到时建管线处报红、带着色器名）", b->n); }
            memcpy(at, b->st, 4 * n); for (int i = 0; i < n; i++) at[i].fmt = nvn_vattr_fmt_canon(at[i].fmt);
            if (S.nattr != n || memcmp(S.attr, at, 4 * n)) { memcpy(S.attr, at, 4 * n); S.nattr = n; g_pso_dirty = 1; } break; }
        case OP_BIND_TEX: case OP_BIND_TEX1: { p_bind_handles t1; const p_bind_handles *b = bind_rec(op, a, &t1);
            if (b->n < 0 || b->n > 32) {   // the recorder never writes more than 32 (bind_handles): the record was overwritten after it was recorded
                static int once; if (!once++) { const uint8_t *q = (const uint8_t *)a; char hx[3 * 96 + 1]; for (int k = 0; k < 96; k++) snprintf(hx + 3 * k, 4, "%02x ", q[k - 32]);
                    MLOG("【红】 bind record at %p (pass %llu) holds count %d: overwritten after recording; bytes from -0x20: %s", a, g_stat_pass + 1, b->n, hx); }
                break; }
            bh_fresh(b);
            if (passdump()) for (int k = 0; k < b->n; k++) { int tid = (int)(b->h[k] & 0xfffff); if (tid) PD("T %llu bind st%d slot%d tid=%d sid=%d ser=%llu%s", g_stat_pass + 1, b->stage, b->first + k, tid, (int)(b->h[k] >> 20),
                tid < g_ntreg ? g_treg[tid].t.serial : 0ull, b->defer ? " deferred" : ""); }
            if (b->stage < 6 && b->first + b->n <= NTEX && memcmp(&S.tex[b->stage][b->first], b->h, 8 * b->n)) { memcpy(&S.tex[b->stage][b->first], b->h, 8 * b->n); g_args_dirty[b->stage] = 1; } break; }
        case OP_BIND_SAMP: { const p_bind_handles *b = a; bh_fresh(b); if (b->stage < 6 && b->first + b->n <= 128 && memcmp(&S.samp[b->stage][b->first], b->h, 8 * b->n)) { memcpy(&S.samp[b->stage][b->first], b->h, 8 * b->n); g_args_dirty[b->stage] = 1; } break; }
        case OP_BIND_IMG: { const p_bind_handles *b = a; bh_fresh(b); if (b->stage < 6 && b->first >= 0 && b->first + b->n <= 32) { if (memcmp(&S.img[b->stage][b->first], b->h, 8 * b->n)) { memcpy(&S.img[b->stage][b->first], b->h, 8 * b->n); g_args_dirty[b->stage] = 1; } } else RED_ONCE(31, "image slots out of range stage %d first %d count %d", b->stage, b->first, b->n); break; }
        case OP_STENCIL: {
            const p_stencil *b = a;
            if (b->which != 2) g_dss_dirty = 1;
            for (int f = 0; f < 2; f++) if (b->face & (1 << f)) { if (b->which == 0) S.st_vmask[f] = b->value_mask; else if (b->which == 1) S.st_wmask[f] = b->mask; else S.st_ref[f] = b->ref; }
            break;
        }
        case OP_POLY_OFFSET: S.po = *(const p_poly_offset *)a; break;
        case OP_VIEWPORTS: { const p_viewports *b = a; for (int i = 0; i < b->n; i++) memcpy(S.vp[b->first + i], b->v[i], 16); S.has_vp = 1; break; }
        case OP_DEPTH_RANGE: { const p_depth_range *b = a; S.dr[0] = b->n; S.dr[1] = b->f; break; }
        case OP_DEPTH_CLAMP: S.depth_clamp = ((const p_depth_clamp *)a)->on; break;
        case OP_VP_SWIZZLE: { const p_vp_swizzle *b = a; memcpy(S.vp_sw[b->first], b->sw, 4 * (size_t)b->n); break; }
        case OP_BLEND_COLOR: memcpy(S.blend_color, ((const p_blend_color *)a)->rgba, 16); break;
        case OP_TF_BIND: { const p_tf_bind *b = a; if (b->index >= 0 && b->index < 4) S.tf[b->index] = *b; break; }
        case OP_TF_STATE: { const p_tf_state *b = a;   // Begin writes from the start of each buffer; Pause / Resume keep the offsets (the host keeps them itself, the game's control buffer is not used)
            if (b->what == 0) { S.tf_on = 1; S.tf_gpu = 0; S.tf_ctl = b->ctl; memset(S.tf_off, 0, sizeof S.tf_off); } else S.tf_on = b->what == 3;
            { static _Atomic int seen[4]; if (b->what >= 0 && b->what < 4 && !atomic_exchange(&seen[b->what], 1)) MLOG("transform feedback: first state change %d seen (0 Begin, 3 Resume, else End / Pause)", b->what); }   // #2264：游戏发没发过变换反馈命令
            break; }
        case OP_PRIM_RESTART: S.restart = *(const p_prim_restart *)a; break;
        case OP_ALPHA_REF: S.alpha_ref = ((const p_alpha_ref *)a)->ref; break;
        case OP_SET_PATCH_SIZE: { int sz = ((const p_set_patch_size *)a)->size; if (sz > 0 && sz <= 32) S.patch_size = sz; break; }   // S2Arm tessellation: control points per patch (tess_draw P)
        case OP_RAST_DISCARD: S.rast_discard = ((const p_rast_discard *)a)->on;
            { static _Atomic int seen[2]; int on = S.rast_discard ? 1 : 0; if (!atomic_exchange(&seen[on], 1)) MLOG("rasterizer discard: first set %s", on ? "on" : "off"); }   // #2264：同上
            break;
        default: return 0;
    }
    return 1;
}
// Fixed-size state records and single bindings dominate the command
// stream. Keep their sizes visible to the compiler. The less frequent
// records and diagnostic printing stay in state_op_other.
static inline int state_replace(void *dst, const void *src, size_t n) {
    if (!memcmp(dst, src, n)) return 0;
    memcpy(dst, src, n);
    return 1;
}
static inline __attribute__((always_inline)) int state_op(uint32_t op, const void *a, uint32_t size) {
    switch (op) {
        case OP_BIND_STATE: {
            const p_bind_state *b = a;
            int changed;
            switch (b->kind) {
                case 0: {
                    blend_st bs; memcpy(&bs, b->bytes, sizeof bs);
                    changed = state_replace(&S.blend[bs.target], &bs, sizeof bs);
                    break;
                }
                case 1: changed = state_replace(&S.color, b->bytes, sizeof S.color); break;
                case 2: changed = state_replace(&S.chmask, b->bytes, sizeof S.chmask); break;
                case 3: changed = state_replace(&S.ms, b->bytes, sizeof S.ms); break;
                case 4: changed = state_replace(&S.poly, b->bytes, sizeof S.poly); break;
                case 5:
                    if (state_replace(&S.ds, b->bytes, sizeof S.ds)) g_dss_dirty = 1;
                    return 1;
                case 6: { float w; memcpy(&w, b->bytes, sizeof w); if (w > 0 && isfinite(w)) S.line_width = w; return 1; }   // #3192 线宽：只进本笔状态，不进管线键
                default: return 1;
            }
            if (changed) g_pso_dirty = 1;
            return 1;
        }
        case OP_BIND_VBUF: {
            p_bind_vbuf t; const p_bind_vbuf *b = bind_vbuf_rec(a, size, &t);
            if (b->n == 1) S.vbuf[b->first] = b->r[0];
            else memcpy(&S.vbuf[b->first], b->r, sizeof *b->r * b->n);
            return 1;
        }
        case OP_BIND_VSTREAM: {
            const p_bind_vstream *b = a;
            if (b->n == 1) {
                if (state_replace(S.stream, b->st, sizeof S.stream[0]) || S.nstream != 1) {
                    S.nstream = 1; g_pso_dirty = 1;
                }
            } else if (S.nstream != b->n || memcmp(S.stream, b->st, sizeof *b->st * b->n)) {
                memcpy(S.stream, b->st, sizeof *b->st * b->n);
                S.nstream = b->n; g_pso_dirty = 1;
            }
            return 1;
        }
        case OP_BIND_UBO: case OP_BIND_SSBO: {
            p_bind_buf tmp; const p_bind_buf *b = bb_fresh(a, &tmp);
            if ((unsigned)b->stage < 6 && (unsigned)b->index < 16) {
                if (op == OP_BIND_UBO) {
                    if (state_replace(&S.ubo[b->stage][b->index], b, sizeof *b)) g_args_ubo[b->stage] |= (uint16_t)(1u << b->index);
                } else if (state_replace(&S.ssbo[b->stage][b->index], b, sizeof *b)) g_args_dirty[b->stage] = 1;
            }
            return 1;
        }
        case OP_BIND_TEX: case OP_BIND_TEX1: {
            // bind_rec re-reads the guest's patchable command word and
            // applies the descriptor pool bases even for a zero texture ID.
            if (op == OP_BIND_TEX) {
                const p_bind_handles *h = a;
                if (h->defer || h->n != 1) break;
            }
            if (passdump()) break;
            p_bind_handles tmp; const p_bind_handles *h = bind_rec(op, a, &tmp);
            if ((unsigned)h->stage < 6 && (unsigned)h->first < NTEX &&
                S.tex[h->stage][h->first] != h->h[0]) {
                S.tex[h->stage][h->first] = h->h[0];
                g_args_dirty[h->stage] = 1;
            }
            return 1;
        }
        case OP_BIND_SAMP: case OP_BIND_IMG: {
            const p_bind_handles *b = a;
            int limit = op == OP_BIND_IMG ? 32 : 128;
            if (b->defer || (unsigned)b->stage >= 6 || (unsigned)b->n > 32 ||
                (unsigned)b->first > (unsigned)(limit - b->n)) break;
            uint64_t *dst = (op == OP_BIND_IMG ? S.img[b->stage] : S.samp[b->stage]) + b->first;
            int changed = b->n == 1 ? state_replace(dst, b->h, 8) :
                          b->n == 4 ? state_replace(dst, b->h, 32) : state_replace(dst, b->h, 8 * b->n);
            if (changed) g_args_dirty[b->stage] = 1;
            return 1;
        }
        default: break;
    }
    return state_op_other(op, a, size);
}

static void rt_sub(const p_set_rt *r, int k, uint64_t *ser, int *lv, int *sl);

// The lookahead's program lookup: the resolved program when every stage's shader is already loaded, nil otherwise. It never loads, waits for a prefetch or compiles: prog_get would
//   (shader_get), and on the submit thread at that. Super Mario Party (11-02, pso_1102, frame 953): a lookahead through prog_get loaded the libraries of the rest of the submission
//   first, the first draw's wait came to 8.5 s and the frame to 38 s (68 libraries)
static void *prog_peek_ptr(const prog_t *p);   // borrowed, as prog_get_ptr
#define prog_peek(p) ((__bridge NvProg *)prog_peek_ptr(p))
static void *prog_peek_ptr(const prog_t *p) {
    if (!p) return NULL;
    int dz = atomic_load(&g_depth_zero);
    __unsafe_unretained NvProg *have = p->serial ? serial_get(p->serial) : nil;
    if (have && !prog_depth_stale(have, dz) && !have->pend) return (__bridge void *)have;   // resolved under the other depth mode: as not resolved (prog_get resolves it again)
    int ok = p->nstage > 0, nm = 0; NSString *mk[6]; int ms[6];
    hl_unfair_lock(&g_shader_lock);
    for (unsigned i = 0; i < p->nstage && i < 6; i++) {
        uint8_t md[8]; char hx[17]; prog_key(p, i, md);
        for (int b = 0; b < 8; b++) snprintf(hx + 2 * b, 3, "%02x", md[b]);
        NSString *k = @(hx), *stage = shmap_stage(k); int st = stage ? stage_of(stage) : -1;
        if (st < 0) ok = 0;
        else if (!g_shcache[shader_identity([k stringByAppendingString:@"_b"], st, 0, dz)]) { ok = 0; mk[nm] = k; ms[nm++] = st; }
    }
    os_unfair_lock_unlock(&g_shader_lock);
    for (int i = 0; i < nm; i++) shader_urgent(mk[i], ms[i]);   // not loaded: loaded beside the submit thread for when its draw comes (this lookahead skips the draw)
    __unsafe_unretained NvProg *r = ok ? prog_get(p) : nil;
    return r && !r->pend ? (__bridge void *)r : NULL;   // pending (a shader still loading in the background): as not loaded
}
// Prediction for parallel precompilation (see the note before pso_get): scan from after the current operation to the end of this submit, replaying only state; at a draw, compute the pipeline key from "the state at that time + that render pass's attachment formats" and dispatch those not yet built to the background.
// Only draws whose shaders are loaded (prog_peek) and only the key with the pass's attachments as recorded: the same run's lookahead that also guessed the other depth / stencil
//   attach modes and loaded the shaders kicked 362 pipelines of which its draws took 97, and they all queued at the one compiler service with the pipeline the frame waited for.
//   12-12 起每个预测到的都踢（原先后台在编满 8 条就不再踢）：首遇一律等之后，一次提交里几十条首遇若只并行 8 条，剩下的要等到画到才踢、一条接一条等，
//   最坏是各条相加；全踢出去并行编，整次提交只等最慢的那条（手头这条先于它们踢，排在前面）
// 前瞻自己的账（审计 P1-91：首遇密集时它在提交线程上多花多少、其中多少张目标还没有宿主贴图、按描述给格式）：次数 / 纳秒 / 张数，跟「parallel precompile」那行一起打
static uint64_t g_ppr_n, g_ppr_ns, g_ppr_tex;
// 前瞻解析后面换画布的贴图：只要像素格式、采样数、类型。有宿主贴图的照用；没有的按描述给一张同格式、同采样数、同类型的小替身（按这三样缓存，从不画、不绑）。
//   不建真贴图、不填初始内容、不登记、不升级：手头这笔绘制的渲染遍（或几何分道）还开着，而且后面那一遍要的是画到它时的存储内容，不是现在的。
//   原先调 tex_mtl：目标的存储被 GPU 画过、还没落回游戏内存时，填初始内容要先落回 → 提交 → 几何分道里提交，自检中止整局（010074F013262000，v0.8.3 第 8263 帧）
static id<MTLTexture> tex_peek(const tex_t *t) {
    if (!t || !t->serial || t->magic != MAGIC('T', 'E', 'X', 0) || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return nil;
    id o = tex_get(t->serial); if ([o isKindOfClass:[NvPkg class]]) o = ((NvPkg *)o)->tex;
    if (!o) { alias_key ak; alias_key_of(&ak, t); hl_mutex_lock(&g_smu); o = hm_get_id(&g_alias, &ak); pthread_mutex_unlock(&g_smu); }
    if ([o conformsToProtocol:@protocol(MTLTexture)]) return o;
    MTLTextureDescriptor *d = tex_desc_fit(t, 0, rs_fit_tex(t)); if (!d) return nil;
    g_ppr_tex++;
    static NSMutableDictionary<NSNumber *, id<MTLTexture>> *st; if (!st) st = [NSMutableDictionary new];
    NSNumber *k = @((uint64_t)d.pixelFormat << 16 | (uint64_t)d.sampleCount << 8 | (uint64_t)d.textureType); id<MTLTexture> m = st[k];
    if (!m) { int bk = mtl_fmt_block(d.pixelFormat); d.width = d.height = bk ? 12 : 1; d.depth = d.arrayLength = d.mipmapLevelCount = 1; if ((m = [g_dev newTextureWithDescriptor:d])) st[k] = m; }
    return m;
}
static void pso_predict_rest_(void);
typedef struct { pso_key k; const void *ts; uint32_t pad, emu; } mtk_key;   // pso_key with the mesh shader in its vertex place, the task shader (the pipeline's third function), and the user(locn) mask of the padded mesh variant used (0 = none)
typedef struct { mtk_key mk; void *ts, *ms, *fs; } mtk_want;   // a mesh pipeline a later draw will ask for (mtk_ahead_key), with its shaders
static int mtk_ahead_key(NvProg *pr, const uint32_t cf[8], uint32_t df, uint32_t sf, uint32_t samples, mtk_want *w);   // nvn_geometry.inc
static void mtk_ahead_kick(const mtk_want *w);
static uint64_t g_mtk_ahead;   // mesh pipelines the lookahead handed to the background
static void pso_predict_rest(void) {
    if (!g_exec_next) return;
    uint64_t t0 = bp_now();
    pso_predict_rest_();
    g_ppr_n++; g_ppr_ns += bp_now() - t0;
}
static void pso_predict_rest_(void) {
    // state_op also writes the pass state R (OP_SCISSOR: R.sc / R.has_sc), not only S: restored with S below, as fz_probe_cov2 does. Before firstuse-pso the lookahead almost never ran
    //   (93dc5957e) and nothing noticed; running at every first miss it left a later draw's scissor on the draw at hand (t_nvn_size_abi :106, t_nvn_ubd_index ④, train 11-02 21:48)
    static typeof(S) Ssave; memcpy(&Ssave, &S, sizeof S); typeof(R) Rsave = R;
    int pso_dirty = g_pso_dirty, dss_dirty = g_dss_dirty;
    uint32_t cf[8]; memcpy(cf, g_pass.cfmt, sizeof cf); uint32_t df = g_pass.dfmt, sf = g_pass.sfmt, samples = g_pass.samples, dfull = df, sfull = sf; int kicked0 = (int)g_pp_kicked, draws = 0;
    fz_cursor cur = fz_cursor_from_exec(); g_la_bind = 1;
    // Collect them all first, then dispatch: keys for "attachments attached as-is" go first (most likely to be used), the other attach modes after -- background concurrency is limited, and what is dispatched first is compiled first
    enum { QN = 160, QM = 64 }; static struct { pso_key k; void *vs, *fs; } qa[QN]; int na = 0; static mtk_want qm[QM]; int nm = 0;
    for (int guard = 0; guard < 200000 && na < QN; guard++) {
        const uint8_t *q; op_hdr hq; const void *aq;
        if (!fz_next(&cur, &q, &hq, &aq)) break;
        if (hq.op == OP_SET_RT) {
            p_set_rt rb; const p_set_rt *r = set_rt_rec(aq, hq.size, &rb); memset(cf, 0, sizeof cf); dfull = sfull = 0; samples = 1;
            for (int i = 0; i < r->n && i < 8; i++) { id<MTLTexture> t = r->color[i] ? tex_peek(r->color[i]) : nil; if (t && rt_dup_slot(r, i)) { MTLPixelFormat spf; if (!rtdup_no(r, i, t, &spf)) { cf[i] = (uint32_t)spf; samples = (uint32_t)t.sampleCount; } continue; }   /* a slot attached twice: its shadow's format, or not attached (rtdup_attach) */ if (t && nvn_fmt_bc(r->color[i]->d.format) && mtl_fmt_block(t.pixelFormat)) t = nil; if (t) { MTLPixelFormat dpf; cf[i] = bcdec_view(r->color[i], t, &r->cview[i], r->has_cview[i], &dpf) ? (uint32_t)dpf : (uint32_t)rt_view_fmt(t, &r->cview[i], r->has_cview[i]); samples = (uint32_t)t.sampleCount; } }   // 无 BC 的块影子按视图格式（bcdec_attach）   // compressed BC targets are never attached (see attach); on a GPU without BC the storage is decoded and IS attached, so predict its real format
            id<MTLTexture> dt = r->depth ? tex_peek(r->depth) : nil;
            if (dt) { MTLPixelFormat f = dt.pixelFormat; samples = (uint32_t)dt.sampleCount;
                dfull = f != MTLPixelFormatStencil8 ? (uint32_t)f : 0; sfull = (f == MTLPixelFormatStencil8 || f == MTLPixelFormatDepth32Float_Stencil8) ? (uint32_t)f : 0; }
            df = dfull; sf = sfull; continue;
        }
        if (hq.op == OP_DRAW || hq.op == OP_DRAW_IDX) {
            if (S.rast_discard) continue;   // rasterizes nothing: transform feedback capture or nothing (tf_draw)
            if (hq.op == OP_DRAW) { p_draw mt; if (draw_rec(aq, hq.size, &mt)->prim == DM_PRIM_MESH_TASKS) {   // a task / mesh draw: its own pipeline kind (mtk_pso). Left out, every one a scene starts with was built only when its draw came, one after another: 1.7 s of waits in a run
                    __unsafe_unretained NvProg *mp = nm < QM ? prog_peek(S.prog) : nil; mtk_want w; draws++;
                    if (mp && mtk_ahead_key(mp, cf, dfull, sfull, samples, &w)) { int dup = 0; for (int i = 0; i < nm && !dup; i++) dup = !memcmp(&qm[i].mk, &w.mk, sizeof w.mk); if (!dup) qm[nm++] = w; }
                    continue; } }
            draws++;
            __unsafe_unretained NvProg *pr = prog_peek(S.prog); if (!pr || !pr->sh[0] || !pr->sh[0]->fn || (pr->sh[1] && !pr->sh[1]->fn)) continue;
            __unsafe_unretained NvShader *vs = pr->sh[0], *fs = pr->sh[1];
            const uint32_t dv[4] = {dfull, 0, 0, dfull}, sv[4] = {sfull, 0, sfull, 0};
            for (int v = 0; v < 1; v++) {   // the attachments as recorded only (dv / sv [1..3]: the other attach modes, not guessed any more)
                if (v && dv[v] == dv[0] && sv[v] == sv[0]) continue;
                if (v == 2 && !sfull) continue; if (v == 3 && (!dfull || !sfull)) continue;
                pso_key k; pso_key_fill(&k, vs, fs, cf, dv[v], sv[v], samples, 0);
                if (hm_get_id(&g_pso, &k)) continue;
                int dup = 0; for (int i = 0; i < na && !dup; i++) dup = !memcmp(&qa[i].k, &k, sizeof k);
                if (dup) continue;
                if (na < QN) { qa[na].k = k; qa[na].vs = (__bridge void *)vs; qa[na].fs = (__bridge void *)fs; na++; }   // 只预测原样附件（v 恒 0）；原先另填一份不派发的 qb[160]，审计 P2-160 删
            }
            continue;
        }
        if (hq.op == OP_CLEAR_COLOR || hq.op == OP_CLEAR_DS) continue;
        state_op(hq.op, aq, hq.size);
    }
    (void)df; (void)sf; g_la_bind = 0;
    g_pp_kick_by = PP_BY_AHEAD; for (int i = 0; i < na; i++) pso_pend_kick(&qa[i].k, (__bridge NvShader *)qa[i].vs, (__bridge NvShader *)qa[i].fs); g_pp_kick_by = PP_BY_FIRST;
    for (int i = 0; i < nm; i++) mtk_ahead_kick(&qm[i]);
    memcpy(&S, &Ssave, sizeof S); R = Rsave; args_dirty_all(); g_pso_dirty = pso_dirty; g_dss_dirty = dss_dirty; prog_resolve();
    static uint64_t logged; if (g_pp_kicked > (uint64_t)kicked0 && (++logged <= 20 || !(logged & (logged - 1))))   // the first 20, then every power of two
        MLOG("parallel precompile #%llu: %d draws left in this submission, %d pipelines handed to the background (so far kicked %llu, taken by their draw %llu, dropped untaken %llu); "
             "before this one %llu lookaheads, %.1f ms on the submit thread, %llu targets not made yet (format from the description); mesh pipelines ahead so far %llu", (unsigned long long)logged,
             draws, (int)g_pp_kicked - kicked0, (unsigned long long)g_pp_kicked, (unsigned long long)g_pp_taken, (unsigned long long)g_pp_dropped,
             (unsigned long long)g_ppr_n, g_ppr_ns / 1e6, (unsigned long long)g_ppr_tex, (unsigned long long)g_mtk_ahead);
}

static void fz_probe_cov2(const p_set_rt *r2, const uint8_t *first, const int8_t *p2map, const uint8_t *clr, int n1, int n) {
    static typeof(S) Ssave; memcpy(&Ssave, &S, sizeof S); typeof(R) Rsave = R;
    const p_draw *fdw = g_fd_dw; const p_draw_idx *fdi = g_fd_di; int fdwhy = g_fd_why;
    int pso_dirty = g_pso_dirty, dss_dirty = g_dss_dirty;
    op_hdr fh; memcpy(&fh, first, sizeof fh); p_draw fdw_t; p_draw_idx fdi_t;
    g_fd_dw = fh.op == OP_DRAW ? draw_rec(first + 8, fh.size, &fdw_t) : NULL;
    g_fd_di = fh.op == OP_DRAW_IDX ? draw_idx_rec(first + 8, fh.size, &fdi_t) : NULL;
    R.rt = *r2; R.has_rt = 1;
    fz_cursor cur = fz_cursor_from_exec();
    for (;;) {
        const uint8_t *q; op_hdr hq; const void *aq;
        if (!fz_next(&cur, &q, &hq, &aq)) break;
        if (q == first) break;
        if (hq.op == OP_DRAW || hq.op == OP_DRAW_IDX || hq.op == OP_SET_RT || hq.op == OP_CLEAR_COLOR || hq.op == OP_CLEAR_DS) continue;
        state_op(hq.op, aq, hq.size);
    }
    for (int j = n1; j < n && j < 8; j++) {
        int k = -1;
        for (int q = 0; q < 8; q++) if (p2map[q] == j) { k = q; break; }
        if (k < 0 || clr[k] || !r2->color[k]) continue;
        uint64_t ser; int level, slice;
        rt_sub(r2, k, &ser, &level, &slice);
        (void)ser; (void)slice;
        g_fz.cov2[j] = (uint8_t)first_draw_covers(k, tex_mtl(r2->color[k]), (NSUInteger)level);
    }
    memcpy(&S, &Ssave, sizeof S); args_dirty_all(); R = Rsave;
    g_fd_dw = fdw; g_fd_di = fdi; g_fd_why = fdwhy;
    g_pso_dirty = pso_dirty; g_dss_dirty = dss_dirty; prog_resolve();
}

static int fz_load_covers(int i, id<MTLTexture> t, NSUInteger level) {
    if (g_fz.active && g_fz.phase == 1 && i >= g_fz.n1) return g_fz.cov2[i];
    return first_draw_covers(i, t, level);
}

// Probe wrap-up: for every attachment changed to clear to the sentinel color, read back that level / layer, compare pixel by pixel with a same-format 1x1 sentinel pixel, and count what remains (> 0 means the coverage proof is wrong, report a failure)
static void lp_finish(void) {
    id<MTLCommandBuffer> dcb = q_cb();
    NSArray *ps = g_lp; g_lp = nil;
    for (NSArray *e in ps) {
        id<MTLTexture> t = e[0]; NSUInteger lv = [e[1] unsignedIntegerValue], sl = [e[2] unsignedIntegerValue];
        NSUInteger W = MAX(t.width >> lv, 1), H = MAX(t.height >> lv, 1), bpp = (NSUInteger)(att_bytes(t, lv) / (W * H));
        MTLTextureDescriptor *rd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:1 height:1 mipmapped:NO];
        rd.usage = MTLTextureUsageRenderTarget; rd.storageMode = MTLStorageModePrivate;
        id<MTLTexture> ref = [g_dev newTextureWithDescriptor:rd];
        MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor renderPassDescriptor];
        pd.colorAttachments[0].texture = ref; pd.colorAttachments[0].loadAction = MTLLoadActionClear; pd.colorAttachments[0].storeAction = MTLStoreActionStore;
        pd.colorAttachments[0].clearColor = [e[6] intValue] == 3 ? MTLClearColorMake(NAN, NAN, NAN, NAN) : [e[6] intValue] == 2 ? MTLClearColorMake(0.777, 0.222, 0.555, 0.888) : MTLClearColorMake(0.123, 0.456, 0.789, 0.321);
        [[dcb renderCommandEncoderWithDescriptor:pd] endEncoding];
        id<MTLBuffer> bt = [g_dev newBufferWithLength:W * H * bpp options:MTLResourceStorageModeShared], br = [g_dev newBufferWithLength:bpp options:MTLResourceStorageModeShared];
        id<MTLBlitCommandEncoder> b = [dcb blitCommandEncoder];
        [b copyFromTexture:t sourceSlice:sl sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, H, 1) toBuffer:bt destinationOffset:0 destinationBytesPerRow:W * bpp destinationBytesPerImage:W * H * bpp];
        [b copyFromTexture:ref sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(1, 1, 1) toBuffer:br destinationOffset:0 destinationBytesPerRow:bpp destinationBytesPerImage:bpp];
    [b endEncoding];   // the old queue: no fence (m4_end)
        unsigned long long pass = [e[3] unsignedLongLongValue], ser = [e[5] unsignedLongLongValue]; int idx = [e[4] intValue];
        [dcb addCompletedHandler:^(id<MTLCommandBuffer> c) { (void)c;
            const uint8_t *p = bt.contents, *r = br.contents; uint64_t left = 0; char at[96] = ""; size_t ao = 0;
            for (NSUInteger k = 0; k < W * H; k++) if (!memcmp(p + k * bpp, r, bpp)) { if (left++ < 4) ao += snprintf(at + ao, sizeof at - ao, " (%lu,%lu)", (unsigned long)(k % W), (unsigned long)(k / W)); }
            if (left) MLOG("【红】 load-skip probe: pass %llu c%d ser=%llu lv%lu sl%lu %lux%lu sentinel pixels left %llu, first positions%s", pass, idx, ser, (unsigned long)lv, (unsigned long)sl, (unsigned long)W, (unsigned long)H, (unsigned long long)left, at);
            else MLOG("load-skip probe: pass %llu c%d ser=%llu lv%lu sl%lu %lux%lu fully covered (0 sentinel pixels left)", pass, idx, ser, (unsigned long)lv, (unsigned long)sl, (unsigned long)W, (unsigned long)H);
        }];
    }
    cb_put(dcb);
}
static const p_set_rt *set_rt_op(const uint8_t *op, p_set_rt *t) { op_hdr h; memcpy(&h, op, sizeof h); return set_rt_rec(op + 8, h.size, t); }   // a SET_RT record from its header (nvn_obj.h)
// Pass continuity across redundant unbinds (DM_NVN_UNBIND_DEFER=1, off by default; nxnative d6b5fc1b / 87422462, MIT, from issue 2806): Unreal-engine titles set no targets
//   before each draw and then the same targets again; the empty binding ended the pass, so every draw opened one that loaded and stored its targets (upstream report: about 550
//   passes a frame, 424 of them load-all store-all, on a split-screen title). With the switch: ① an empty binding while a pass is open is held (g_unb) and the open pass stays,
//   so the next SET_RT can take the same-target continuation; any op that is not pure state (unb_keeps) lands it first, and a pass ending for any other reason applies it (rp_end);
//   ② rt_same compares views by the fields their flags set (the rest and _rsv hold whatever the game left in its stack slot) and ignores trailing empty colour slots.
//   Off: exactly as before (memcmp of whole views, slot counts compared as recorded)
static int unb_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_NVN_UNBIND_DEFER"); v = e && atoi(e) > 0; MLOG("pass continuity across redundant unbinds: %s (DM_NVN_UNBIND_DEFER)", v ? "on" : "off"); } return v; }
// 延後換目標（DM_NVN_RT_DEFER，Mac 缺省開；參考 nxnative 02ecfc7be，MIT）：同一套扣住的做法也用在非空的目標。遍開著時設了別的目標，先扣住（g_unb），
//   中間只有狀態和不需要斷遍的屏障就設回原目標 → 同一遍接著畫，省一次全部附件的寫回加載入；真的要畫、清、拷貝之前先結束舊的遍再換過去。
//   只在 TBDR 組關著（缺省）時用：那一組的寫回前瞻按目標序號推理，不認得扣住的切換
static int rtd_on(void) { return s2a_port_sw(S2A_SW_RT_DEFER) && !tbdr_on(); }
static int unb_holds(const p_set_rt *r) {   // 遍開著時遇到這次設目標會不會扣住。回放和前瞻用同一條
    if (rtd_on()) return 1;
    if (r->depth || !unb_on()) return 0;
    for (int k = 0; k < r->n && k < 8; k++) if (r->color[k]) return 0;
    return 1;
}
static int unb_keeps(uint32_t op);
static int unb_keeps_op(uint32_t op, const void *a) {   // 扣住期間可以跨過的操作：純狀態；延後換目標開著時再加上只管片元順序、貼圖、描述符、ZCULL 的屏障（遍裡有著色器寫入時回放不跨，見 nvn_be_exec）
    if (op != OP_BARRIER) return unb_keeps(op);
    int32_t bits; memcpy(&bits, a, 4);
    return rtd_on() && !(bits & ~(NVN_BARRIER_ORDER_FRAGMENTS_BIT | NVN_BARRIER_ORDER_FRAGMENTS_TILED_BIT | NVN_BARRIER_INVALIDATE_TEXTURE_BIT |
                                  NVN_BARRIER_INVALIDATE_TEXTURE_DESCRIPTOR_BIT | NVN_BARRIER_INVALIDATE_ZCULL_BIT));
}
static int view_same(const view_t *x, const view_t *y) {
    if (x->set_levels != y->set_levels || x->set_layers != y->set_layers || x->set_format != y->set_format || x->set_target != y->set_target || x->set_swizzle != y->set_swizzle || x->set_dsmode != y->set_dsmode) return 0;
    if (x->set_levels && (x->base_level != y->base_level || x->nlevels != y->nlevels)) return 0;
    if (x->set_layers && (x->min_layer != y->min_layer || x->nlayers != y->nlayers)) return 0;
    if (x->set_format && x->format != y->format) return 0;
    if (x->set_target && x->target != y->target) return 0;
    if (x->set_swizzle && memcmp(x->swz, y->swz, 4)) return 0;
    if (x->set_dsmode && x->dsmode != y->dsmode) return 0;
    return 1;
}
static int rt_same_loose(const p_set_rt *a, const p_set_rt *b) {
    int na = a->n < 8 ? a->n : 8, nb = b->n < 8 ? b->n : 8;   // trailing empty colour slots do not change the set
    while (na > 0 && !a->color[na - 1]) na--;
    while (nb > 0 && !b->color[nb - 1]) nb--;
    if (na != nb || !a->depth != !b->depth || (a->depth && a->depth->serial != b->depth->serial)) return 0;
    static const view_t z;
    if (a->depth && !view_same(a->has_dview ? &a->dview : &z, b->has_dview ? &b->dview : &z)) return 0;
    for (int k = 0; k < na; k++) {
        if (!a->color[k] != !b->color[k] || (a->color[k] && a->color[k]->serial != b->color[k]->serial)) return 0;
        if (a->color[k] && !view_same(a->has_cview[k] ? &a->cview[k] : &z, b->has_cview[k] ? &b->cview[k] : &z)) return 0;
    }
    return 1;
}
static int rt_same(const p_set_rt *a, const p_set_rt *b) {   // Same set of targets: compare by texture serial and view (not by object pointer: the game may copy texture objects by value)
    if (unb_on()) return rt_same_loose(a, b);
    if (a->n != b->n || !a->depth != !b->depth || (a->depth && a->depth->serial != b->depth->serial) || a->has_dview != b->has_dview) return 0;
    if (a->has_dview && memcmp(&a->dview, &b->dview, sizeof a->dview)) return 0;
    for (int k = 0; k < a->n && k < 8; k++) {
        if (!a->color[k] != !b->color[k] || (a->color[k] && a->color[k]->serial != b->color[k]->serial) || a->has_cview[k] != b->has_cview[k]) return 0;
        if (a->has_cview[k] && memcmp(&a->cview[k], &b->cview[k], sizeof a->cview[k])) return 0;
    }
    return 1;
}
// Experimental RT range candidate: only ignore positive nlevels differences not used by the actual render attachments; other fields stay word-for-word identical.
#define NVN_RT_RANGE_IMPL 1
static int rt_range_shape(const p_set_rt *a, const p_set_rt *b) {
    if (a->n != 1 || b->n != 1 || !a->color[0] || !b->color[0] || !a->has_cview[0] || !b->has_cview[0] ||
        !a->depth != !b->depth || a->has_dview != b->has_dview ||
        (a->has_dview && memcmp(&a->dview,&b->dview,sizeof a->dview))) return 0;
    const tex_t *x=a->color[0], *y=b->color[0];
    if (!x->serial || x->serial != y->serial || x->d.target != NVN_TEXTURE_TARGET_2D || y->d.target != NVN_TEXTURE_TARGET_2D ||
        x->d.samples > 1 || y->d.samples > 1 || (x->has_layout && x->mem) || (y->has_layout && y->mem) ||
        memcmp(&x->d,&y->d,sizeof x->d) || x->mem != y->mem || x->pool != y->pool || x->off != y->off) return 0;
    const view_t *v=&a->cview[0], *w=&b->cview[0]; int levels=x->d.levels;
    if (!v->set_levels || !w->set_levels || v->base_level < 0 || v->base_level >= levels ||
        v->nlevels <= 0 || v->nlevels > levels-v->base_level || w->nlevels <= 0 || w->nlevels > levels-v->base_level ||
        (v->set_layers && (v->min_layer || v->nlayers != 1)) || (v->set_format && v->format != x->d.format) ||
        (v->set_target && v->target != NVN_TEXTURE_TARGET_2D)) return 0;
    view_t cv=*w; cv.nlevels=v->nlevels;
    if (memcmp(v,&cv,sizeof cv)) return 0;
    if (a->depth) { const tex_t *d=a->depth,*e=b->depth;
        if (!d->serial || d->serial != e->serial || d->d.target != NVN_TEXTURE_TARGET_2D || e->d.target != NVN_TEXTURE_TARGET_2D ||
            d->d.samples > 1 || e->d.samples > 1 || (d->has_layout && d->mem) || (e->has_layout && e->mem) ||
            memcmp(&d->d,&e->d,sizeof d->d) || d->mem != e->mem || d->pool != e->pool || d->off != e->off) return 0;
        int dl=a->has_dview && a->dview.set_levels ? a->dview.base_level : 0;
        if (dl < 0 || dl >= d->d.levels || mip_extent(d->d.width,dl) < mip_extent(x->d.width,v->base_level) ||
            mip_extent(d->d.height,dl) < mip_extent(x->d.height,v->base_level)) return 0; }

    return v->nlevels != w->nlevels;
}
#define NVN_RT_RANGE_DEPTH_IMPL 1
static void rt_range_note_depth(void) { if (rt_range_on() && S.ds.dw) g_pass.range_depth_nonro=1; }
static int rt_range_same(const p_set_rt *a, const p_set_rt *b) {
    if (!rt_range_on() || !g_enc || g_fz.active || g_pass.range_external || g_pass.range_depth_nonro || !S.ds.dt || S.ds.dw || S.ds.st || g_enc_mode != 4 || !g_pass.hd || g_pass.hs ||
        (g_vis_on && !g_enc_has_vis) || g_pass.reg_gen != g_reg_gen || g_pass.ser_gen != g_ser_gen || g_pass.range_dirty != nvn_dirty_now() || !rt_range_shape(a,b) || !b->depth) return 0;
    id<MTLTexture> color=tex_mtl(b->color[0]), depth=tex_mtl(b->depth);
    int lv=b->cview[0].base_level;
    return mip_extent(color.width,lv) == g_pass.tw && mip_extent(color.height,lv) == g_pass.th &&
        color == g_pass.range_color && depth == g_pass.range_depth && color.textureType == MTLTextureType2D &&
        depth.textureType == MTLTextureType2D && color.sampleCount == 1 && depth.sampleCount == 1 &&
        g_pass.reg_gen == g_reg_gen && g_pass.ser_gen == g_ser_gen && g_pass.range_dirty == nvn_dirty_now();
}
static inline int binding_tex_id(__unsafe_unretained NvShader *sh, int i, rt_id *o) {   // the texture in the plain slot of binding i; 0: none
    const nvn_rbind *b = &sh->rf.b[i];
    uint64_t h;
    if (b->kind == NVN_RB_IMG) h = b->reg < 32 && sh->stage < 6 ? S.img[sh->stage][b->reg] : 0;
    else if (b->kind == NVN_RB_TEX || b->kind == NVN_RB_TBUF)
        h = sh->stage < 6 ? tex_slot_h(S.tex[sh->stage], S.img[sh->stage], b->reg) : 0;
    else return 0;
    int tid = (int)(h & 0xfffff);
    rmu_lock();
    *o = tid < g_ntreg && g_treg[tid].ok ? rt_id_of(&g_treg[tid].t) : (rt_id){0};
    rmu_unlock();
    return o->ser != 0;
}
static inline int binding_samples_rt(__unsafe_unretained NvShader *sh, int i, const uint64_t *rs, int nr) {
    rt_id t;
    if (binding_tex_id(sh, i, &t)) for (int j = 0; j < nr; j++) if (t.ser == rs[j]) return 1;
    return 0;
}
static int draw_samples_rt(NvProg *pr, int open) {   // Sampled attachments keep the original conservative ser-level guard, not split by level/layer
    uint64_t rs[9]; int nr = 0;
    for (int k = 0; k < R.rt.n && k < 8; k++) if (R.rt.color[k] && (!open || g_fb_dirty[k])) rs[nr++] = R.rt.color[k]->serial;   // open: in the open pass a color slot nothing wrote holds what memory holds (② of the same-pass sampling)
    if (R.rt.depth) rs[nr++] = R.rt.depth->serial;
    if (!pr) return 1;
    if (!nr) return 0;
    for (int st = 0; st < 5; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh || sh->rf.nb <= 0) continue;
        if (!sh->fb_tex) shader_bind_index(sh);
        uint64_t bits = sh->rt_slots;
        if (!bits && sh->rf.nb <= 64) continue;
        // 前缀全部参与时直接顺序查。存在空档时才按位选，剩余声明仍逐项判断。
        int i = 0;
        if (bits != (UINT64_MAX >> (64 - MIN(sh->rf.nb, 64)))) {
            for (; bits; bits &= bits - 1)
                if (binding_samples_rt(sh, __builtin_ctzll(bits), rs, nr)) return 1;
            i = 64;
        }
        for (; i < sh->rf.nb; i++) if (binding_samples_rt(sh, i, rs, nr)) return 1;
    }
    return 0;
}
// S2Arm 11-05 能耗线（金刚）：开遍那一笔（pr0）起，按真实回放顺序扫到本遍结束，证明哪几张颜色附件到遍结束都没有绘制写（g_noload_mask，rp_begin_ex 不读入、sd_finish 不写回）。
//   写的判定与遍里的写入记录同一个（udc_slot_writes；带图像写的绘制当全写）。只前瞻会影响写入判定的状态，按改动过的阶段还原贴图和图像绑定。只在 TBDR 关时用。设同一组目标不结束本遍（同目标续接，#41），扫描接着走；设别的目标才结束。
//   遍结束 = 设别的目标 / 拷贝 / 填充 / 贴图清除 / 派发 / DLSS / 不延后的常量更新 / 带几何阶段且过得了 geo_draw 早退检查的绘制（geo_draw 先结束当前遍；早退的不画也不结束遍，当不写接着扫）/ 提交末尾。
//   证明不了（清除、DrawTexture、读附件当贴图、程序还没载入、扫描超预算、游标出错）就返回 0：照常读入
//   S2Arm 11-07 金刚（真机 GPU hang + 地面成块黑洞；诊断局同帧「color attachment ser=4619 was not loaded … but a draw wrote it: lookahead wrong」，写它的是直通快路几何绘制
//   gs dda4fd846f421f3b_bgs3）：几何绘制「先结束本遍」有两处不成立，判不准就照常读入——
//   ① 几何连段（nvn_geometry.inc geo_run_*）进行中开的遍（段里几何绘制的主遍绘制开出来的）：段里后面的几何绘制不结束主遍（geo_draw 的 `run && g_gr.active`），
//      主遍绘制接着画进同一个遍，前瞻判不了它们写不写 → 开遍时段开着就返回 0；
//   ② 几何路径（同 draw() 进 geo_draw 的条件：sh[2] && geo_vertices）的间接计数多绘制（mdi_cnt）：过了计数的在 draw() 里直接返回，不画、也不结束遍（计数缓存着时
//      连 mdi_wait 的 rp_end 都不走），前瞻读不到 GPU 写的计数 → 停扫返回 0
static int geo_run_active(void);   // nvn_geometry.inc: a geometry run is open (g_gr.active)
static int noload_writes(NvProg *pr, uint32_t want, uint32_t *need) {   // → 1 = cannot prove (stop, load all)
    if (!pr) return 1;
    // A draw writing all remaining candidates already rules out every saving.
    // No need to inspect its image bindings or resolve all its sampled textures.
    *need |= want & ((S.ds.dt ? NL_DEPTH : 0) | (S.ds.st ? NL_STENCIL : 0));   // 測試關著就不讀也不寫（pso / 深度狀態都只在 dt 時設）；缺省狀態是 dt=0、dw=1，看 dw 會把沒用到深度的遍都算成要用
    uint32_t left = want & ~*need & 0xff;
    for (uint32_t bits = left; bits; bits &= bits - 1) {
        int i = __builtin_ctz(bits);
        if (udc_slot_writes(i, pr->sh[1])) *need |= 1u << i;
    }
    if ((*need & want) == want) return 1;
    for (int st = 0; st < 6; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh) continue;
        if (!sh->fb_tex) shader_bind_index(sh);
        if (sh->image_write) return 1;
    }
    if (draw_samples_rt(pr, 0)) {
        // A sampled attachment needs its real contents. Its duplicate's
        // private shadow is not addressable by the guest. Only retain
        // masked shadows as candidates; later draws must still prove
        // they never write them, using the normal pass lookahead.
        uint32_t keep = 0;
        for (uint32_t m = want & ~*need & ~g_fb_want_load & 0xfe; m; m &= m - 1) {
            int i = __builtin_ctz(m);
            if (!((S.chmask.mask >> (4 * i)) & 15) && rt_dup_slot(&R.rt, i)) keep |= 1u << i;
        }
        if (!keep) return 1;
        *need |= want & ~keep;
    }
    return (*need & want) == want;
}
// DM_NVN_NOLOAD=0：关免加载（恒返回 0，照常读入），真机 A/B 判因果用（11-07 金刚 hang、鬼灭黑地面）；缺省开。第一次开遍时打一行当前状态
static int g_noload_on = -1;
static int noload_on(void) {
    if (g_noload_on < 0) { const char *e = getenv("DM_NVN_NOLOAD"); g_noload_on = !(e && !strcmp(e, "0"));
        MLOG("color attachments proven unwritten to the pass end not loaded: %s (DM_NVN_NOLOAD%s)", g_noload_on ? "on" : "off, every attachment loaded", g_noload_on ? "=0 turns it off" : "=0"); }
    return g_noload_on;
}
static uint32_t pass_color_unwritten(NvProg *pr0) {
    if (!noload_on() || tbdr_on() || !R.has_rt || !g_exec_next) return 0;
    if (geo_run_active()) return 0;   // ① opened by a geometry run's main-pass draw: the run's later geometry draws keep drawing into this pass (see above)
    uint32_t want = 0; for (int i = 0; i < R.rt.n && i < 8; i++) if (R.rt.color[i] && !R.clear_c[i]) want |= 1u << i;
    if (noload_ds_on() && R.rt.depth && !g_fb_want_load) want |= (R.clear_d ? 0 : NL_DEPTH) | (R.clear_s ? 0 : NL_STENCIL);
    if (!want) return 0;
    clr_trk clr = clr_trk_now();
    uint32_t need = 0;
    if (!S.rast_discard && noload_writes(pr0, want, &need)) return 0;   // the opening draw itself
    // This proof observes only program bindings, channel mask, rasterizer discard
    // and texture / image identifiers. Keep the normal decoders for partial stage
    // binds and deferred handles. Save just the stages the lookahead overwrites.
    static typeof(S) saved;
    saved.prog = S.prog; saved.cprog = S.cprog;
    memcpy(saved.bst, S.bst, sizeof S.bst); memcpy(saved.bser, S.bser, sizeof S.bser);
    saved.chmask = S.chmask; saved.ds = S.ds; saved.rast_discard = S.rast_discard;
    int pso_dirty = g_pso_dirty;
    unsigned touched = 0;
    fz_cursor cur = fz_cursor_from_exec(); int proven = 0;
    // 开遍程序相同时，连续三次扫过 256 条仍没省下一张附件，之后优先做短前瞻。
    // 仅长遍推进计数，每 32 次再做一次完整检查。只记预算，绝不沿用上次的写入判断。
    // 三处实景采样每帧扫 1.27 万至 1.80 万条，其中走到 256 条以上的遍均未省读。
    enum { SHORT_SCAN = 256, FULL_SCAN = 4096, MISSES = 3, RECHECK = MISSES + 31 };
    unsigned misses = pr0 ? pr0->noload_misses : 0;
    int limit = misses >= MISSES && misses < RECHECK ? SHORT_SCAN : FULL_SCAN;
    int n = 0, held = 0;
    for (; n < limit; n++) {
        const uint8_t *q; op_hdr hq; const void *aq;
        if (!fz_next(&cur, &q, &hq, &aq)) { proven = !cur.bad; break; }   // the submission ends: the pass ends with it (rp_flush before commit)
        int stop = 0;
        if (held && !unb_keeps_op(hq.op, aq)) { proven = 1; break; }   // 扣住的目標在這裡生效，這一遍到此為止
        switch (hq.op) {
            case OP_SET_RT: { p_set_rt rb; const p_set_rt *r = set_rt_rec(aq, hq.size, &rb); held = 0; if (rt_same(&R.rt, r)) break;
                if (unb_holds(r)) { held = 1; break; }   // 先扣住：之後設回同一組目標，這一遍就接著畫，還不能下結論
                proven = 1; stop = 1; break; }   // the same targets continue the pass (OP_SET_RT in nvn_be_exec)
            case OP_COPY_B2B: case OP_CLEAR_BUF: case OP_COPY_B2T: case OP_COPY_T2B: case OP_COPY_T2T: case OP_CLEAR_TEX: case OP_DISPATCH: case OP_DLSS: proven = 1; stop = 1; break;
            case OP_UPDATE_UB: if (!ubd_on()) { proven = 1; stop = 1; } break;   // an inline update ends the pass; a deferred one (ubd_on) does not and changes no attachment
            case OP_CLEAR_DS: proven = ds_clear_ends(&clr, aq); stop = 1; break;   // 整張清結束這一遍（清除由下一遍做），其餘畫在遍裡
            case OP_SCISSOR: case OP_RENDER_COND: clr_track(&clr, hq.op, aq); break;
            case OP_CLEAR_COLOR: case OP_DRAW_TEX: stop = 1; break;
            case OP_DRAW: case OP_DRAW_IDX: {
                __unsafe_unretained NvProg *pr = prog_peek(S.prog);
                if (!pr) { stop = 1; break; }
                if (pr->sh[2] && pr->sh[2]->geo_vertices) {   // a geometry draw (draw()'s test for geo_draw): geo_draw ends this pass (rp_end) once past its early returns (the same tests); an early return draws nothing and keeps the pass
                    //   ③ 11-07：原先只看 sh[2]；geo_vertices 为 0 的几何阶段程序在 draw() 里走普通路径照常画，这里却当「早退不画」接着扫 → 判不写。现同 draw() 的条件，其余落到下面普通绘制的判写
                    __unsafe_unretained NvShader *gv = pr->sh[0];
                    {   // ② draw()'s geometry path returns past an indirect-count multi-draw's count without ending the pass: the count is the GPU's, not provable here
                        p_draw tq; p_draw_idx tiq;
                        uint64_t mc = hq.op == OP_DRAW ? draw_rec(aq, hq.size, &tq)->mdi_cnt : draw_idx_rec(aq, hq.size, &tiq)->mdi_cnt;
                        if (mc) { stop = 1; break; } }
                    int itype_ok = hq.op != OP_DRAW_IDX || (((const p_draw_idx *)aq)->itype >= 0 && ((const p_draw_idx *)aq)->itype <= 2);
                    if (gv && gv->geo_fn && !pr->sh[3] && !pr->sh[4] && itype_ok) { proven = 1; stop = 1; }
                    break; }
                if (S.rast_discard) break;   // rasterizes nothing: no attachment written
                if (noload_writes(pr, want, &need)) stop = 1;
                break; }
            case OP_BIND_PROGRAM: state_op(hq.op, aq, hq.size); break;
            case OP_BIND_STATE: {
                const p_bind_state *b = aq;
                if (b->kind == 2) memcpy(&S.chmask, b->bytes, sizeof S.chmask);
                else if (b->kind == 5) memcpy(&S.ds, b->bytes, sizeof S.ds);
                break;
            }
            case OP_RAST_DISCARD: S.rast_discard = ((const p_rast_discard *)aq)->on; break;
            case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_IMG: {
                unsigned st = hq.op == OP_BIND_TEX1 ? ((const p_bind_tex1 *)aq)->stage : ((const p_bind_handles *)aq)->stage;
                if (st >= 6) { stop = 1; break; }
                if (!(touched & (1u << st))) {
                    memcpy(saved.tex[st], S.tex[st], sizeof S.tex[st]);
                    memcpy(saved.img[st], S.img[st], sizeof S.img[st]);
                    touched |= 1u << st;
                }
                state_op(hq.op, aq, hq.size);
                break;
            }
            default: break;
        }
        if (stop) break;
    }
    for (; touched; touched &= touched - 1) {
        int st = __builtin_ctz(touched);
        memcpy(S.tex[st], saved.tex[st], sizeof S.tex[st]);
        memcpy(S.img[st], saved.img[st], sizeof S.img[st]);
    }
    S.prog = saved.prog; S.cprog = saved.cprog;
    memcpy(S.bst, saved.bst, sizeof S.bst); memcpy(S.bser, saved.bser, sizeof S.bser);
    S.chmask = saved.chmask; S.ds = saved.ds; S.rast_discard = saved.rast_discard;
    args_dirty_all(); g_pso_dirty = pso_dirty; prog_resolve();
    uint32_t skip = proven ? want & ~need : 0;
    if (pr0 && n >= SHORT_SCAN)
        pr0->noload_misses = skip ? 0 : misses >= RECHECK ? MISSES : (uint8_t)(misses + 1);
    return skip;
}
// The whole render pass's need for depth / stencil (bits: 1 depth 2 stencil; 3 = both needed or cannot be proven). Starting from the draw that opens the render pass, scan in real replay order to the end of the render pass:
// the attached clears and this draw's state are counted first; later draws accumulate by their depth-stencil state; anything unprovable such as a mid-pass clear or nesting too deep is treated as both needed
static int pass_ds_need(void) {
    int need = (R.clear_d || S.ds.dt || S.ds.dw ? 1 : 0) | (R.clear_s || S.ds.st ? 2 : 0);
    if (!R.rt.depth || need == 3 || !g_exec_next || g_ret_n > 16) {
        PD("S %llu no lookahead depth=%d clear_d=%d clear_s=%d dt=%d dw=%d st=%d next=%d ret=%d", g_stat_pass + 1, R.rt.depth != NULL, R.clear_d, R.clear_s, (int)S.ds.dt, (int)S.ds.dw, (int)S.ds.st, g_exec_next != NULL, g_ret_n);
        return 3;
    }
    ds_st ds = S.ds; g_ds_why = -1; g_ds_scanned = 0; g_ds_need = need; g_ds_clr = clr_trk_now();
    int r = ds_scan(g_exec_next, &ds, 0);
    for (int k = g_ret_n - 1; r == DS_RET && k >= 0; k--) r = ds_scan(g_ret[k], &ds, 0);
    for (int k = 0; r == DS_RET && k < g_nrest; k++) r = ds_scan((const uint8_t *)g_rest[k], &ds, 0);
    int out = r == DS_USED ? 3 : g_ds_need;
    PD("S %llu lookahead result=%d need=%d (1 depth 2 stencil) reason=%d scanned %d return_stack %d handles_left %d", g_stat_pass + 1, r, out, g_ds_why, g_ds_scanned, g_ret_n, g_nrest);
    return out;
}
// Pure-clear render pass hoisting: when a render pass is opened, scan forward, and if the shape is "several draws of this render pass -> several groups (SetRenderTargets + only clears) -> back to the same targets as this render pass",
// then hoist those groups of clears to execute before this render pass and skip them at their original positions, and on returning to the same targets the same-target continuation picks up -- this render pass's attachments are no longer stored whole and loaded again for the clears sandwiched in between
// (character select page: grunge and particles both draw 28 / 27 level 0 + depth, with only levels 1 and 2 cleared in between).
// Equivalence conditions (hoist only if all hold, otherwise leave as-is): the scan range has only draws, state and these clears, no copies / dispatches / texture clears / sub-lists; the cleared subresources (texture + level + layer)
// are disjoint from this render pass's attachments; the cleared textures are neither on any current texture / image slot nor bound within the scan range (conservative: regardless of whether the program samples them); the scissor at the time of the clear covers the whole block (same requirement as executing at the original position)
static uint64_t h_ser(uint64_t h) { int tid = (int)(h & 0xfffff); return atomic_load_explicit(&g_tser[tid], memory_order_relaxed); }
// ---------- Store lookahead index: at the start of a submit do one linear scan in replay order and record events per texture; when a render pass ends, binary-search each attachment for "the first valid event afterwards" to decide ----------
// Replaces the original "scan the whole remainder forward at every render pass end" (pass count x command count, 49 render passes per frame in camp). Cross-checked per attachment against the original scan: after 0 mismatches over the 17 pages of the screenshot gate + a camp run with about 340,000 attachment decisions (about 46,000 redundant), the original scan was removed.
// Events (seq = replay sequence number): READ a draw / dispatch reads this texture per program reflection; ATT it is a current attachment at a draw; CLEAR cleared as a whole block while an attachment; COPY / CLRTEX either end of a copy / the cleared texture.
// Decision (the first valid event decides): READ / COPY / CLRTEX -> needed; ATT whose SetRenderTargets is after the render pass end -> needed (load); CLEAR with the same -> redundant; no event -> needed.
// On any uncertainty (replay sequence number does not match the index, nesting too deep) the index is invalidated and all remaining render passes of this submit store (storing is always correct, it just saves less bandwidth).
typedef struct { uint32_t seq, rtseq; uint64_t ser; const uint8_t *op; uint16_t lv, sl; uint8_t kind, plane, anyls, why; } sdx_ev;   // plane 0 color 8 depth-stencil (ATT) 1 depth 2 stencil (CLEAR)
enum { SDX_READ = 1, SDX_NEED, SDX_ATT, SDX_CLEAR };
#define SDX_NONE 0xffffffffu
static sdx_ev *g_sdx, *g_sdx_tmp; static uint32_t g_sdx_n, g_sdx_cap; static int g_sdx_ok;   // Index valid
// Candidate textures (those that have been attachments) -> buckets: open addressing; a texture that has not yet been an attachment when an event occurs is irrelevant to any render pass that ended before then, so it is not recorded
#define SDX_HB 2048
static uint64_t g_sdx_hk[SDX_HB]; static uint16_t g_sdx_hb[SDX_HB]; static uint32_t g_sdx_nb, g_sdx_bcnt[SDX_HB + 1], g_sdx_bst[SDX_HB + 1];
static int sdx_bucket(uint64_t ser, int add) {   // Returns the bucket number; returns -1 if not in the set (and not adding); invalidates the index when full
    if (!ser) return -1;
    for (uint32_t i = (uint32_t)(ser * 0x9E3779B97F4A7C15ull >> 53), n = 0; n < SDX_HB; i = (i + 1) & (SDX_HB - 1), n++) {
        if (g_sdx_hk[i] == ser) return g_sdx_hb[i];
        if (!g_sdx_hk[i]) { if (!add) return -1; if (g_sdx_nb >= SDX_HB / 2) { g_sdx_ok = 0; return -1; } g_sdx_hk[i] = ser; g_sdx_hb[i] = (uint16_t)g_sdx_nb; return (int)g_sdx_nb++; }
    }
    return -1;
}
static const uint8_t **g_sdx_op; static uint32_t g_sdx_nop, g_sdx_opcap;
static uint32_t g_exec_seq;   // Sequence number of the current operation during replay
static uint64_t g_pp_slot[6][NTEX + 32]; static const prog_t *g_pp_prog, *g_pp_cprog; static const p_set_rt *g_pp_rt; static p_set_rt g_pp_rt_buf; static uint32_t g_pp_rtseq;   // g_pp_slot: textures, then images; g_pp_rt: NULL or &g_pp_rt_buf (the last SET_RT decoded, valid until the next one)
static uint32_t *g_rtx_seq, *g_drx_seq; static uint32_t g_rtx_n, g_rtx_cap, g_drx_n, g_drx_cap;   // This submit's SET_RT / draw sequence number tables (used by the pre-screen of the readable tile merge)
static void seq_push(uint32_t **v, uint32_t *n, uint32_t *cap, uint32_t x) { if (*n == *cap) { uint32_t c = *cap ? *cap * 2 : 1024; if (!grow_((void **)v, (size_t)c * sizeof **v, "sdx sequence")) return; *cap = c; } (*v)[(*n)++] = x; }
static void sdx_ev_add(sdx_ev e) { if (sdx_bucket(e.ser, 0) < 0) return; if (g_sdx_n == g_sdx_cap) { size_t c = g_sdx_cap ? g_sdx_cap * 2 : 4096; if (!GROW(g_sdx, c * sizeof *g_sdx, "sdx events") || !GROW(g_sdx_tmp, c * sizeof *g_sdx, "sdx events")) return; g_sdx_cap = c; } g_sdx[g_sdx_n++] = e; }
static void sdx_lvsl(const view_t *v, int hv, uint16_t *lv, uint16_t *sl) { *lv = (uint16_t)(hv && v->set_levels ? v->base_level : 0); *sl = (uint16_t)(hv && v->set_layers ? v->min_layer : 0); }
static void sdx_walk(const uint8_t *p, int depth) {
    if (depth > 64) { g_sdx_ok = 0; return; }
    for (uint32_t guard = 0; guard < 4000000 && p && g_sdx_ok; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (rec_bad(h)) { rec_bad_red("store lookahead index", p, h, NULL, NULL); g_sdx_ok = 0; return; }   // index invalid: every pass stores
        if (g_sdx_nop == g_sdx_opcap) { size_t c = g_sdx_opcap ? g_sdx_opcap * 2 : 16384; if (!GROW(g_sdx_op, c * sizeof *g_sdx_op, "sdx op table")) { g_sdx_ok = 0; return; } g_sdx_opcap = c; }
        uint32_t seq = g_sdx_nop; g_sdx_op[g_sdx_nop++] = p;
        switch (h.op) {
            case OP_END: return;
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_CALL: { uint64_t t; if (nvn_cmd_call_resolve_rec(a, h.size, &t) >= 0) sdx_walk((const uint8_t *)t, depth + 1); break; }
            case OP_SET_RT: { const p_set_rt *r = set_rt_rec(a, h.size, &g_pp_rt_buf); g_pp_rt = r; g_pp_rtseq = seq; seq_push(&g_rtx_seq, &g_rtx_n, &g_rtx_cap, seq);
                for (int k = 0; k < r->n && k < 8; k++) if (r->color[k]) sdx_bucket(r->color[k]->serial, 1);
                if (r->depth) sdx_bucket(r->depth->serial, 1);
                break; }
            case OP_CLEAR_COLOR: { const p_clear_color *c = a; const p_set_rt *r = g_pp_rt;
                if (!r || (c->mask & 0xf) != 0xf || c->index < 0 || c->index >= r->n || c->index >= 8 || !r->color[c->index]) break;
                uint16_t lv, sl; sdx_lvsl(&r->cview[c->index], r->has_cview[c->index], &lv, &sl); int last = -1;   // When the same subresource is attached at several indices, the last one counts
                for (int k = 0; k < r->n && k < 8; k++) { uint16_t l2, s2; if (!r->color[k] || r->color[k]->serial != r->color[c->index]->serial) continue; sdx_lvsl(&r->cview[k], r->has_cview[k], &l2, &s2); if (l2 == lv && s2 == sl) last = k; }
                if (last == c->index) sdx_ev_add((sdx_ev){seq, g_pp_rtseq, r->color[c->index]->serial, p, lv, sl, SDX_CLEAR, 0, 0, 0});
                break; }
            case OP_CLEAR_DS: { const p_clear_ds *c = a; const p_set_rt *r = g_pp_rt; if (!r || !r->depth) break;
                uint16_t lv, sl; sdx_lvsl(&r->dview, r->has_dview, &lv, &sl);
                if (c->depth_mask) sdx_ev_add((sdx_ev){seq, g_pp_rtseq, r->depth->serial, p, lv, sl, SDX_CLEAR, 1, !r->has_dview, 0});
                if ((c->stencil_mask & 0xff) == 0xff) sdx_ev_add((sdx_ev){seq, g_pp_rtseq, r->depth->serial, p, lv, sl, SDX_CLEAR, 2, !r->has_dview, 0});
                break; }
            case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_IMG: { p_bind_handles t1; const p_bind_handles *b = bind_rec(h.op, a, &t1); bh_fresh(b); int base = h.op == OP_BIND_IMG ? NTEX : 0, lim = h.op == OP_BIND_IMG ? 32 : NTEX;
                if (b->stage < 6 && b->first >= 0 && b->first + b->n <= lim) for (int k = 0; k < b->n; k++) g_pp_slot[b->stage][base + b->first + k] = h_ser(b->h[k]);
                break; }
            case OP_BIND_PROGRAM: { p_bind_program bpt_; const p_bind_program *bp_ = bind_program_rec(a, h.size, &bpt_); if (bp_->stages & 0x20) g_pp_cprog = prog_live(bp_); if (bp_->stages & 0x1f) g_pp_prog = prog_live(bp_); break; }
            case OP_DRAW: case OP_DRAW_IDX: case OP_MULTI_DRAW: case OP_DISPATCH: {
                if (h.op != OP_DISPATCH) seq_push(&g_drx_seq, &g_drx_n, &g_drx_cap, seq);
                // 审计 #1534 P1-111：只用已经装好的程序（prog_peek：不装库、不等预取、不现编，没装的交给旁边的加载车道）。原先 prog_get 在提交开头、第一段交给 GPU 之前
                //   把冷键同步现编完。没装好的走下面已有的保守分支（绑定的槽都记成被读，存储不省），冷键留到它真正绘制时再编：正确性不变，只可能多写回附件
                const prog_t *pp = h.op == OP_DISPATCH ? g_pp_cprog : g_pp_prog; __unsafe_unretained NvProg *pr = pp ? prog_peek(pp) : nil;
                if (!pr) { for (int st = 0; st < 6; st++) for (int k = 0; k < NTEX + 32; k++) if (g_pp_slot[st][k]) sdx_ev_add((sdx_ev){seq, 0, g_pp_slot[st][k], p, 0, 0, SDX_READ, 0, 0, 1}); }
                else for (int st = 0; st < 6; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh || (h.op == OP_DISPATCH) != (st == 5)) continue;
                    for (int i = 0; i < sh->rf.nb; i++) { const nvn_rbind *b = &sh->rf.b[i]; int k = b->kind == NVN_RB_IMG ? NTEX + b->reg : (b->kind == NVN_RB_TEX || b->kind == NVN_RB_TBUF) ? b->reg : -1;
                        if (k < 0 || k >= NTEX + 32 || sh->stage < 0 || sh->stage >= 6) continue; uint64_t ser = g_pp_slot[sh->stage][k];
                        if (ser) sdx_ev_add((sdx_ev){seq, 0, ser, p, 0, 0, SDX_READ, 0, 0, 1}); } }
                const p_set_rt *r = g_pp_rt;
                if (h.op != OP_DISPATCH && r) {
                    for (int k = 0; k < r->n && k < 8; k++) if (r->color[k]) { uint16_t lv, sl; sdx_lvsl(&r->cview[k], r->has_cview[k], &lv, &sl); sdx_ev_add((sdx_ev){seq, g_pp_rtseq, r->color[k]->serial, p, lv, sl, SDX_ATT, 0, 0, 2}); }
                    if (r->depth) { uint16_t lv, sl; sdx_lvsl(&r->dview, r->has_dview, &lv, &sl); sdx_ev_add((sdx_ev){seq, g_pp_rtseq, r->depth->serial, p, lv, sl, SDX_ATT, 8, !r->has_dview, 2}); }
                }
                break; }
            case OP_DRAW_TEX: {   // a draw (draw_tex): the bound targets as attachments, its texture read
                const p_draw_tex *t = a; seq_push(&g_drx_seq, &g_drx_n, &g_drx_cap, seq);
                uint64_t ser = h_ser(t->handle); if (ser) sdx_ev_add((sdx_ev){seq, 0, ser, p, 0, 0, SDX_READ, 0, 0, 1});
                const p_set_rt *r = g_pp_rt;
                if (r) { for (int k = 0; k < r->n && k < 8; k++) if (r->color[k]) { uint16_t lv, sl; sdx_lvsl(&r->cview[k], r->has_cview[k], &lv, &sl); sdx_ev_add((sdx_ev){seq, g_pp_rtseq, r->color[k]->serial, p, lv, sl, SDX_ATT, 0, 0, 0}); }
                    if (r->depth) { uint16_t lv, sl; sdx_lvsl(&r->dview, r->has_dview, &lv, &sl); sdx_ev_add((sdx_ev){seq, g_pp_rtseq, r->depth->serial, p, lv, sl, SDX_ATT, 8, !r->has_dview, 2}); } }
                break; }
            case OP_COPY_T2T: { const p_copy_t2t *c = a; if (c->src) sdx_ev_add((sdx_ev){seq, 0, c->src->serial, p, 0, 0, SDX_NEED, 0, 0, 3}); if (c->dst) sdx_ev_add((sdx_ev){seq, 0, c->dst->serial, p, 0, 0, SDX_NEED, 0, 0, 3}); break; }
            case OP_COPY_T2B: case OP_COPY_B2T: { const p_copy_b2t *c = a; if (c->tex) sdx_ev_add((sdx_ev){seq, 0, c->tex->serial, p, 0, 0, SDX_NEED, 0, 0, 3}); break; }
            case OP_CLEAR_TEX: { const p_clear_tex *c = a; if (c->tex) sdx_ev_add((sdx_ev){seq, 0, c->tex->serial, p, 0, 0, SDX_NEED, 0, 0, 4}); break; }
            case OP_DLSS: { const p_dlss *d = a; for (int k = 0; k < DLT_N; k++) if (d->tex[k]) sdx_ev_add((sdx_ev){seq, 0, d->tex[k]->serial, p, 0, 0, SDX_NEED, 0, 0, 3}); break; }   // reads color / depth / motion, writes output: as a copy's two ends
            default: break;
        }
        p += h.size;
    }
}
// 通过公开句柄单独做前瞻或回放时，也在第一次访问命令记录前取宿主目标。队列入口已经解析过。
static inline const uint8_t *command_start(uint64_t h) {
    if (!(h & 1)) return (const uint8_t *)(uintptr_t)h;
    uint64_t target;
    return nvn_cmd_call_resolve_rec(&h, 16, &target) < 0 ? NULL : (const uint8_t *)(uintptr_t)target;
}
void nvn_be_sub_index(const uint64_t *h, int n) {   // Start of submit (hle_nvn.c QueueSubmitCommands): build this submit's store lookahead index
    g_xv_ntouch = 0; g_sdx_n = g_sdx_nop = 0; g_rtx_n = g_drx_n = 0; g_exec_seq = 0; g_sdx_ok = tbdr_on();
    if (!g_sdx_ok) { g_xv_n = 0; g_xv_block = 1; return; }   // Index unavailable: clear the ledger and add nothing in this submit (the next touch cannot be verified)
    g_xv_block = 0;
    memset(g_sdx_hk, 0, sizeof g_sdx_hk); g_sdx_nb = 0;
    for (int i = 0; i < g_xv_n; i++) sdx_bucket(g_xv[i].ser, 1);   // Textures in the ledger enter the candidate set: otherwise, when one is only sampled and not used as an attachment in this submit, its read events are not indexed and the fallback cannot see them
    if (R.has_rt) { for (int k = 0; k < R.rt.n && k < 8; k++) if (R.rt.color[k]) sdx_bucket(R.rt.color[k]->serial, 1); if (R.rt.depth) sdx_bucket(R.rt.depth->serial, 1); }   // The targets at the start of the submit (the first draw may reopen the render pass without going through SetRenderTargets)
    g_pp_prog = S.prog; g_pp_cprog = S.cprog; g_pp_rt = NULL; g_pp_rtseq = SDX_NONE;
    for (int st = 0; st < 6; st++) { for (int k = 0; k < NTEX; k++) g_pp_slot[st][k] = S.tex[st][k] ? h_ser(S.tex[st][k]) : 0;
                                     for (int k = 0; k < 32; k++) g_pp_slot[st][NTEX + k] = S.img[st][k] ? h_ser(S.img[st][k]) : 0; }
    for (int i = 0; i < n && g_sdx_ok; i++) {
        const uint8_t *start = command_start(h[i]);
        if (start) sdx_walk(start, 0); else g_sdx_ok = 0;
    }
    if (!g_sdx_ok) return;
    // Counting sort into buckets: events are appended in sequence-number order, and within the same sequence number READ precedes ATT (the same draw is judged for reads first, then attachments), so after a stable scatter each bucket is ordered
    memset(g_sdx_bcnt, 0, (g_sdx_nb + 1) * sizeof *g_sdx_bcnt);
    for (uint32_t i = 0; i < g_sdx_n; i++) g_sdx_bcnt[sdx_bucket(g_sdx[i].ser, 0)]++;
    for (uint32_t b = 0, acc = 0; b <= g_sdx_nb; b++) { g_sdx_bst[b] = acc; acc += b < g_sdx_nb ? g_sdx_bcnt[b] : 0; }
    for (uint32_t b = 0; b < g_sdx_nb; b++) g_sdx_bcnt[b] = g_sdx_bst[b];
    for (uint32_t i = 0; i < g_sdx_n; i++) g_sdx_tmp[g_sdx_bcnt[sdx_bucket(g_sdx[i].ser, 0)]++] = g_sdx[i];
    sdx_ev *t = g_sdx; g_sdx = g_sdx_tmp; g_sdx_tmp = t;
    xv_forward();
}
static void sdx_seq(const uint8_t *p) {   // Every operation in nvn_be_exec: check the sequence number against the index (on mismatch invalidate, and store everything for the rest)
    if (!g_sdx_ok) return;
    if (g_exec_seq >= g_sdx_nop || g_sdx_op[g_exec_seq] != p) { RED_ONCE(40, "store lookahead index does not match the replay order (index %u / %u); the remaining passes of this submission all store", g_exec_seq, g_sdx_nop); g_sdx_ok = 0; return; }
    g_exec_seq++;
}
static int sdx_decide(uint8_t st[SD_MAX]) {   // st[i]: 2 redundant; otherwise why << 2 (the reason it is needed, same as sd_need). Returns 0 = index unavailable
    if (!g_sdx_ok || !g_exec_cur || !g_exec_seq || g_sdx_op[g_exec_seq - 1] != g_exec_cur) return 0;
    uint32_t P = g_exec_seq - 1;
    for (int i = 0; i < g_nsd; i++) { const sd_att *t = &g_sd[i]; st[i] = 5 << 2;
        int b = sdx_bucket(t->ser, 0); if (b < 0) continue;   // Not in the candidate set: no related event at all in this submit -> undecided after scanning to the end, needed
        uint32_t lo = g_sdx_bst[b], end = g_sdx_bst[b + 1], hi = end;   // First seq >= P in the bucket
        while (lo < hi) { uint32_t m = (lo + hi) / 2; if (g_sdx[m].seq < P) lo = m + 1; else hi = m; }
        for (uint32_t j = lo; j < end; j++) { const sdx_ev *e = &g_sdx[j];
            if (g_hoist_n && hoist_skipped(e->op)) continue;
            if (e->kind == SDX_READ || e->kind == SDX_NEED) { st[i] = (uint8_t)(e->why << 2); break; }
            if (e->rtseq == SDX_NONE || e->rtseq < P || (g_hoist_n && hoist_skipped(g_sdx_op[e->rtseq]))) continue;   // This target was set before the render pass ended: not re-set as an attachment after the render pass ended, so it does not count
            int hit = t->depth ? (e->kind == SDX_ATT ? e->plane == 8 : e->plane == t->depth) && (e->anyls || (e->lv == t->lv && e->sl == t->sl))
                               : e->plane == 0 && e->lv == t->lv && e->sl == t->sl;
            if (!hit) continue;
            st[i] = e->kind == SDX_CLEAR ? 2 : (uint8_t)(2 << 2); break; }
    }
    return 1;
}
static void xv_forward(void) {
    if (!g_xv_n) return;
    if (!g_sdx_ok) { g_xv_n = 0; g_xv_block = 1; return; }
    for (int i = 0; i < g_xv_n;) {
        xv_ent *e = &g_xv[i]; int b = sdx_bucket(e->ser, 0), action = 0;
        if (b >= 0) for (uint32_t j = g_sdx_bst[b]; j < g_sdx_bst[b + 1]; j++) { sdx_ev *v = &g_sdx[j];
            if (v->kind == SDX_READ || v->kind == SDX_NEED) { xv_ent copy = *e; xv_violation(&copy, "submission lookahead read/need"); action = 2; break; }
            if (v->lv != e->lv || v->sl != e->sl) continue;
            if (v->kind == SDX_CLEAR) { xv_good(e); action = 1; break; }
            if (v->kind == SDX_ATT) break;
        }
        if (!action) i++;
    }
}
static void rt_sub(const p_set_rt *r, int k, uint64_t *ser, int *lv, int *sl) {   // Subresource of attachment k (0–7 color, 8 depth)
    const tex_t *t = k == 8 ? r->depth : r->color[k]; const view_t *v = k == 8 ? &r->dview : &r->cview[k]; int hv = k == 8 ? r->has_dview : r->has_cview[k];
    *ser = t ? t->serial : 0; *lv = hv && v->set_levels ? v->base_level : 0; *sl = hv && v->set_layers ? v->min_layer : 0;
}
static void hoist_try(void) {
    if (g_hoist_n || !g_exec_next) return;
    typedef struct { const uint8_t *rt_op; p_set_rt rt; uint8_t clear_c[8]; MTLClearColor cc[8]; uint8_t clear_d, clear_s; double cd; uint32_t cs;
                     p_scissor sc; int has_sc; const uint8_t *ops[8]; int nops; } grp;
    grp G[4]; int ng = 0, in_grp = 0; p_scissor sc = R.sc; int has_sc = R.has_sc;
    // The binding set needed for "the cleared texture is not on any slot": the table is looked up only when a hoistable clear group is really found and we are back to this render pass's targets (the vast majority of render passes never get that far).
    // Handles bound within the scan range are noted first and converted to texture serials together with the current slots at lookup time; the scan only reads commands and the current slots S do not change meanwhile, so the result is the same as checking at the start
    uint64_t bh[512]; int nbh = 0;
    const uint8_t *p = g_exec_next;
    for (int guard = 0; guard < 200000; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (rec_bad(h)) { rec_bad_red("clear hoist lookahead", p, h, NULL, NULL); return; }
        switch (h.op) {
            case OP_END: case OP_CALL: case OP_COPY_T2T: case OP_COPY_B2T: case OP_COPY_T2B: case OP_CLEAR_TEX: case OP_DISPATCH: case OP_DLSS: case OP_RENDER_COND: case OP_DRAW_TEX: case OP_MULTI_DRAW: return;
            case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            case OP_DRAW: case OP_DRAW_IDX: if (in_grp) return; break;
            case OP_SCISSOR: sc = *(const p_scissor *)a; has_sc = 1; break;
            case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_IMG: { p_bind_handles t1; const p_bind_handles *b = bind_rec(h.op, a, &t1); bh_fresh(b); for (int k = 0; k < b->n && k < 32 && nbh < 512; k++) if (b->h[k]) bh[nbh++] = b->h[k]; break; }
            case OP_CLEAR_COLOR: case OP_CLEAR_DS: {
                if (!in_grp || G[ng - 1].nops >= 8) return;
                grp *g = &G[ng - 1];
                if (h.op == OP_CLEAR_COLOR) { const p_clear_color *c = a;
                    if (c->index < 0 || c->index >= g->rt.n || !g->rt.color[c->index] || c->mask != 0xf) return;
                    const tex_t *t = g->rt.color[c->index];
                    if (has_sc && !(sc.x <= 0 && sc.y <= 0 && sc.x + sc.w >= (int)t->d.width && sc.y + sc.h >= (int)t->d.height)) return;
                    g->clear_c[c->index] = 1; g->cc[c->index] = MTLClearColorMake(c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3]); }
                else { const p_clear_ds *c = a; if (!g->rt.depth) return;
                    if (c->depth_mask) { g->clear_d = 1; g->cd = c->depth; } if (c->stencil_mask) { g->clear_s = 1; g->cs = (uint32_t)c->stencil; } }
                g->sc = sc; g->has_sc = has_sc; g->ops[g->nops++] = p; break; }
            case OP_SET_RT: { p_set_rt rb; const p_set_rt *r = set_rt_rec(a, h.size, &rb);
                if (rt_same(&R.rt, r)) {   // Back to this render pass's targets: execute if hoisting holds
                    if (!ng) return;
                    uint64_t bound[512]; int nb = 0;   // The order of the original "check at the start": the current slots (stage x textures 128 + images 32), followed by those bound within the scan range
                    for (int st = 0; st < 6; st++) { for (int k = 0; k < NTEX && nb < 512; k++) if (S.tex[st][k]) bound[nb++] = h_ser(S.tex[st][k]);
                                                     for (int k = 0; k < 32 && nb < 512; k++) if (S.img[st][k]) bound[nb++] = h_ser(S.img[st][k]); }
                    for (int k = 0; k < nbh && nb < 512; k++) bound[nb++] = h_ser(bh[k]);
                    for (int gi = 0; gi < ng; gi++) {   // Disjoint and not bound
                        grp *g = &G[gi]; if (!g->nops) return;
                        for (int k = 0; k < 9; k++) { if (k < 8 ? !g->clear_c[k] : !(g->clear_d || g->clear_s)) continue;
                            uint64_t ser; int lv, sl; rt_sub(&g->rt, k, &ser, &lv, &sl); if (!ser) return;
                            for (int j = 0; j < nb; j++) if (bound[j] == ser) return;
                            for (int m = 0; m < 9; m++) { uint64_t s2; int l2, sl2; if (m < 8 && m >= R.rt.n) continue; rt_sub(&R.rt, m, &s2, &l2, &sl2);
                                if (s2 == ser && l2 == lv && sl2 == sl) return; } } }
                    // Register all skip entries first, then execute: when a hoisted render pass ends the store lookahead scans forward, and the clears at their original positions must already be in the skip set
                    for (int gi = 0; gi < ng; gi++) { g_hoist_skip[g_hoist_n++] = G[gi].rt_op; for (int k = 0; k < G[gi].nops; k++) g_hoist_skip[g_hoist_n++] = G[gi].ops[k]; }
                    p_set_rt rt0 = R.rt; p_scissor sc0 = R.sc; int hs0 = R.has_sc;   // This render pass's targets, scissor and pending clears: restored as they were after execution
                    uint8_t cc0f[8]; MTLClearColor cc0[8]; uint8_t cd0f = R.clear_d, cs0f = R.clear_s; double cd0 = R.cd; uint32_t cs0 = R.cs;
                    memcpy(cc0f, R.clear_c, 8); memcpy(cc0, R.cc, sizeof cc0);
                    for (int gi = 0; gi < ng; gi++) {   // Execute: temporarily swap in that group's targets and clears and open a clear-only render pass
                        grp *g = &G[gi];
                        R.rt = g->rt; memcpy(R.clear_c, g->clear_c, 8); memcpy(R.cc, g->cc, sizeof R.cc); R.clear_d = g->clear_d; R.clear_s = g->clear_s; R.cd = g->cd; R.cs = g->cs;
                        R.sc = g->sc; R.has_sc = g->has_sc;
                        PD("H %llu hoisted pure-clear pass (originally after this pass)", g_stat_pass + 1);
                        rp_begin_ex(1); rp_end();
                    }
                    R.rt = rt0; R.sc = sc0; R.has_sc = hs0; memcpy(R.clear_c, cc0f, 8); memcpy(R.cc, cc0, sizeof cc0); R.clear_d = cd0f; R.clear_s = cs0f; R.cd = cd0; R.cs = cs0;
                    if (!g_hoist_groups) MLOG("pure-clear pass hoisting: first case %d groups (before pass %llu)", ng, g_stat_pass + 1);
                    g_hoist_groups += (uint64_t)ng;
                    return;
                }
                if (in_grp && !G[ng - 1].nops) return;   // The previous group has no clear (only set targets): not recognized
                if (ng >= 4) return;
                memset(&G[ng], 0, sizeof G[ng]); G[ng].rt_op = p; G[ng].rt = *r; ng++; in_grp = 1; break; }
            default: break;
        }
        p += h.size;
    }
}
