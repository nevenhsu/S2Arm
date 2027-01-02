// Two passes merged into one when the later one reads the earlier one's attachment at the same pixel, and the snapshots for sampling an attachment of the same pass.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Readable tile render pass merge (merge B step 2) ----------
// When a draw of the later pass samples, at the same pixel, a color attachment written by the earlier pass, the two passes are merged into one render pass: what the earlier pass wrote stays in the tile,
// and the later pass reads it directly with the readable tile version (<key>_bf, function-constant specialization), instead of first landing in main memory and being read back just to be sampled.
// Planning (fuse_try, at the start of the earlier pass) does only structural checks; the closed-form proof of same-pixel addressing is done at every draw of the later pass (fz_p2_draw), and if it cannot be proven the merged render pass is ended and
// a normal render pass is reopened with the later pass's original targets (the earlier pass's result is stored as usual, equivalent to not merging).
static void fz_unskip(void) { for (int i = 0; i < g_fz.nskip; i++) for (int j = 0; j < g_hoist_n; j++) if (g_hoist_skip[j] == g_fz.skip[i]) { g_hoist_skip[j] = g_hoist_skip[--g_hoist_n]; break; } }
static int fz_reuse_op(const uint8_t *p) { for (int i = 0; i < g_fz.nreuse; i++) if (g_fz.reuse[i] == p) return 1; return 0; }
// Diagnostic DM_NVN_FUSE_CHECK=1: in-run double rendering. For the later pass's draws that can be proven, keep a state snapshot per draw; after the merged render pass ends, make a copy of the attachments the later pass wrote (the merge path's result),
// then turn off all lookahead and redraw one by one through the normal path with the later pass's original targets and original clears, and compare the two byte by byte (same frame, same input, no dependence on cross-run determinism). The redraw result is left on the attachment (no effect if identical)
static int fz_check_on(void) { static int v = -1; if (v < 0) v = getenv("DM_NVN_FUSE_CHECK") != NULL; return v; }
typedef struct { int idx; p_draw dw; p_draw_idx di; p_scissor sc; int has_sc; void *S_; } fz_snap;
static fz_snap g_fzs[8]; static int g_nfzs, g_fzs_bad, g_fz_checking; static uint64_t g_fzc_same, g_fzc_diff;
// 诊断双画（DM_NVN_FUSE_CHECK 合遍检查、DM_NVN_FB_TILE_CHECK 片上读检查）现建的临时纹理 / 缓冲（11-12：原先不进驻留集、编完命令就丢引用——
//   Metal 4 的命令缓冲不保留资源，GPU 执行时它们已不驻留 / 已释放，报 kIOGPUCommandBufferCallbackErrorPageFault；Mac 上开片上读检查的两局缺页即此，
//   旧的双画检查读数作废）：dbl_keep 进驻留集并记进 keep；dbl_retire 在本次提交的提交回调（GPU 做完）里才出驻留集、放引用——回调块捕获 keep，
//   所以 GPU 执行期间它们一直活着。回调块按加入顺序跑：放在各比对块之后加
static void dbl_keep(NSMutableArray *keep, id<MTLResource> r) { if (!r) return; res_add(r); [keep addObject:r]; }
static void dbl_retire(NSMutableArray *keep) {
    if (!keep.count) return;
    NSArray *held = [keep copy]; [keep removeAllObjects];
    [g_commit_blocks addObject:^{ for (id<MTLResource> r in held) res_remove(r); }];
}
static void draw(const p_draw *dw, const p_draw_idx *di);
static void fz_snap_take(const p_draw *dw, const p_draw_idx *di) {
    if (g_nfzs >= 8) { g_fzs_bad = 1; return; }
    fz_snap *z = &g_fzs[g_nfzs++]; z->idx = di != NULL; if (dw) z->dw = *dw; if (di) z->di = *di; z->sc = R.sc; z->has_sc = R.has_sc;
    z->S_ = malloc(sizeof S); memcpy(z->S_, &S, sizeof S);
}
static void fz_check_run(const fuse_t *fz) {
    if (!g_nfzs || g_fzs_bad) { if (g_fzs_bad) MLOG("【红】 in-game double render: the later pass has more than 8 draws, not compared"); goto out; }
    {
    id<MTLTexture> att[8], scr[8]; uint64_t sers[8]; int na = 0; NSMutableArray *keep = [NSMutableArray array];
    // fz_end has already restored R.rt from the physical union to the later pass's logical targets; wrote is still registered by physical slot and must be aligned through p2map.
    for (int j = 0; j < fz->rt2.n && j < 8; j++) if (fz->p2map[j] >= 0 && fz->wrote[fz->p2map[j]] && fz->rt2.color[j]) {
        id<MTLTexture> t = tex_mtl(fz->rt2.color[j]); if (!t) continue;
        MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:t.width height:t.height mipmapped:NO];
        d.usage = MTLTextureUsageShaderRead; d.storageMode = MTLStorageModePrivate;
        id<MTLTexture> c = [g_dev newTextureWithDescriptor:d]; if (!c) continue;
        dbl_keep(keep, c);
        enc_b_copy_texture(blit(), t, 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(t.width, t.height, 1), c, 0, 0, MTLOriginMake(0, 0, 0));
        att[na] = t; scr[na] = c; sers[na] = fz->rt2.color[j]->serial; na++; }
    if (!na) { MLOG("【红】 in-game double render: %d draw snapshots kept, but no comparable attachment", g_nfzs); goto out; }
    static typeof(S) Ssave; memcpy(&Ssave, &S, sizeof S); typeof(R) Rsave = R; const uint8_t *en0 = g_exec_next;
    g_fz_checking = 1; g_exec_next = NULL;   // Turn off all lookahead during the redraw (continuation / hoisting / merging / depth-stencil on demand): normal path
    R.rt = fz->rt2; memcpy(R.clear_c, fz->clr2, 8); memcpy(R.cc, fz->cc2, sizeof R.cc); R.clear_d = fz->cd2f; R.clear_s = fz->cs2f; R.cd = fz->cd2; R.cs = fz->cs2;
    for (int i = 0; i < g_nfzs; i++) { fz_snap *z = &g_fzs[i]; memcpy(&S, z->S_, sizeof S); args_dirty_all(); R.sc = z->sc; R.has_sc = z->has_sc; g_pso_dirty = g_dss_dirty = 1; prog_resolve();
        draw(z->idx ? NULL : &z->dw, z->idx ? &z->di : NULL); }
    rp_end();
    memcpy(&S, &Ssave, sizeof S); args_dirty_all(); R = Rsave; g_exec_next = en0; g_fz_checking = 0; g_pso_dirty = g_dss_dirty = 1; prog_resolve();
    for (int a = 0; a < na; a++) {
        id<MTLTexture> t = att[a], c = scr[a]; NSUInteger W = t.width, H = t.height, bpp = (NSUInteger)(att_bytes(t, 0) / (W * H));
        id<MTLBuffer> b1 = [g_dev newBufferWithLength:W * H * bpp options:MTLResourceStorageModeShared], b2 = [g_dev newBufferWithLength:W * H * bpp options:MTLResourceStorageModeShared];
        if (!b1 || !b2) continue;
        dbl_keep(keep, b1); dbl_keep(keep, b2);
        id<MTL4ComputeCommandEncoder> b = blit();
        enc_b_copy_texture_buffer(b, c, 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(W, H, 1), b1, 0, W * bpp, W * H * bpp);
        enc_b_copy_texture_buffer(b, t, 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(W, H, 1), b2, 0, W * bpp, W * H * bpp);
        unsigned long long ser = sers[a], pass = g_stat_pass, frame = atomic_load(&g_cur_frame); NSUInteger nb = W * H * bpp;
        [g_commit_blocks addObject:^{
            const uint8_t *x = b1.contents, *y = b2.contents; uint64_t dpx = 0, maxd = 0;
            for (NSUInteger k = 0; k < nb; k += bpp) if (memcmp(x + k, y + k, bpp)) { dpx++; for (NSUInteger q = 0; q < bpp; q++) { uint64_t dd = (uint64_t)abs((int)x[k + q] - (int)y[k + q]); if (dd > maxd) maxd = dd; } }
            if (dpx) { g_fzc_diff++; MLOG("【红】 in-game double render: frame %llu pass %llu attachment ser=%llu merged vs normal: differing pixels %llu / %lu (max per-byte difference %llu)", frame, pass, ser, (unsigned long long)dpx, (unsigned long)(nb / bpp), (unsigned long long)maxd); }
            else { g_fzc_same++; MLOG("in-game double render: frame %llu pass %llu attachment ser=%llu merged vs normal: identical byte for byte (%lu pixels)", frame, pass, ser, (unsigned long)(nb / bpp)); }
            if ((g_fzc_same + g_fzc_diff) % 300 == 0) MLOG("in-game double render totals: identical %llu times, different %llu times", (unsigned long long)g_fzc_same, (unsigned long long)g_fzc_diff);
        }];
    }
    dbl_retire(keep);   // 临时纹理与读回缓冲持有到这次提交的 GPU 做完（排在上面各比对块之后）
    }
out:
    for (int i = 0; i < g_nfzs; i++) free(g_fzs[i].S_);
    g_nfzs = 0; g_fzs_bad = 0;
}
static void fz_end(void) {   // End of a merged render pass (called by rp_end): interrupted before entering the later pass -> retract the skip entries and restore the targets to the earlier pass's; otherwise restore to the later pass's
    if (!g_fz.active) return;
    if (g_fz.phase == 1) { fz_unskip(); R.rt = g_fz.rt1; } else R.rt = g_fz.rt2;
    g_fz.active = 0;
    if (g_fz.phase == 2 && fz_check_on() && !g_fz_checking) { fuse_t fz = g_fz; R.rt = fz.rt2; fz_check_run(&fz); }
    else { for (int i = 0; i < g_nfzs; i++) free(g_fzs[i].S_); g_nfzs = 0; g_fzs_bad = 0; }
}
static int sub_eq(const p_set_rt *a, int ka, const p_set_rt *b, int kb) { uint64_t s1, s2; int l1, l2, x1, x2; rt_sub(a, ka, &s1, &l1, &x1); rt_sub(b, kb, &s2, &l2, &x2); return s1 && s1 == s2 && l1 == l2 && x1 == x2; }
static int prog_samples_ser(const prog_t *pg, uint64_t tex[6][NTEX], uint64_t img[6][32], uint64_t ser) {   // Whether this texture is bound in any texture / image / typed buffer slot declared by the program's reflection
    __unsafe_unretained NvProg *pr = pg ? prog_get(pg) : nil; if (!pr) return 1;
    for (int st = 0; st < 5; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh || sh->stage >= 6) continue;
        for (int i = 0; i < sh->rf.nb; i++) { const nvn_rbind *b = &sh->rf.b[i]; uint64_t h;
            if (b->kind == NVN_RB_IMG) h = b->reg < 32 ? img[sh->stage][b->reg] : 0; else if (b->kind == NVN_RB_TEX || b->kind == NVN_RB_TBUF) h = tex_slot_h(tex[sh->stage], img[sh->stage], b->reg); else continue;
            if (h && h_ser(h) == ser) return 1; } }
    return 0;
}
static int g_defer_env_ab, g_defer_env_off;   // Environment switches: read once at the start of each submit (defer_reset); the hot path does not call getenv
static void defer_env(void) { const char *x = getenv("DM_NVN_DEFER_AB"), *e = getenv("DM_NVN_DEFER"); g_defer_env_ab = x && !strcmp(x, "1"); g_defer_env_off = e && !strcmp(e, "0"); }
static int defer_on(void) {
    if (!g_defer_env_ab) return tbdr_on() && !g_defer_env_off;
    if (g_defer_ab < 0) { g_defer_ab = 0; g_defer_ab_on = 0; }
    return tbdr_on() && (g_defer_ab || g_defer_ab_on); }
static int defer_handle_sub(uint64_t h, const p_set_rt *r, int k, int cover) {
    int tid = (int)(h & 0xfffff); if (tid >= g_ntreg || !g_treg[tid].ok) return 0;
    uint64_t ser; int lv, sl; rt_sub(r, k, &ser, &lv, &sl); if (!ser || g_treg[tid].t.serial != ser) return 0;
    if (!g_treg[tid].has_v || !g_treg[tid].v.set_levels) return cover;
    view_t v = g_treg[tid].v; int n = v.nlevels > 0 ? v.nlevels : 1;
    return lv >= v.base_level && lv < v.base_level + n && (!v.set_layers || (sl >= v.min_layer && sl < v.min_layer + (v.nlayers > 0 ? v.nlayers : 1)));
}
static int defer_prog_hits(const prog_t *pg, uint64_t tex[6][NTEX], uint64_t img[6][32], const p_set_rt *r, int color_only, int cover) {
    __unsafe_unretained NvProg *pr = pg ? prog_get(pg) : nil; if (!pr) return 1;
    for (int st = 0; st < 5; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh || sh->stage < 0 || sh->stage >= 6) continue;
        for (int i = 0; i < sh->rf.nb; i++) { const nvn_rbind *b = &sh->rf.b[i]; uint64_t h = 0;
            if (b->kind == NVN_RB_IMG) h = b->reg < 32 ? img[sh->stage][b->reg] : 0;
            else if (b->kind == NVN_RB_TEX || b->kind == NVN_RB_TBUF) h = tex_slot_h(tex[sh->stage], img[sh->stage], b->reg);
            else continue;
            if (!h) continue;
            for (int k = 0; k < (color_only ? r->n : 9); k++) if ((color_only ? r->color[k] : (k < 8 ? r->color[k] : r->depth)) && defer_handle_sub(h, r, k, cover)) return 1;
        }
    }
    return 0;
}
static void defer_collect_reads(defer_t *d, const prog_t *pg, uint64_t tex[6][NTEX], uint64_t img[6][32]) {
    __unsafe_unretained NvProg *pr = pg ? prog_get(pg) : nil; if (!pr) { d->nreads = 513; return; }
    for (int st = 0; st < 5; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh || sh->stage < 0 || sh->stage >= 6) continue;
        for (int i = 0; i < sh->rf.nb; i++) { const nvn_rbind *b = &sh->rf.b[i]; uint64_t h = 0;
            if (b->kind == NVN_RB_IMG) h = b->reg < 32 ? img[sh->stage][b->reg] : 0;
            else if (b->kind == NVN_RB_TEX || b->kind == NVN_RB_TBUF) h = tex_slot_h(tex[sh->stage], img[sh->stage], b->reg);
            else continue;
            if (!h) continue; int seen = 0; for (int j = 0; j < d->nreads; j++) seen |= d->p_reads[j] == h;
            if (!seen && d->nreads < 512) d->p_reads[d->nreads++] = h;
        }
    }
}
static int defer_rt_hits_reads(const p_set_rt *r, int idx) {
    if (idx < 0 || idx >= r->n || !r->color[idx]) return 0;
    for (int i = 0; i < g_defer.nreads; i++) if (defer_handle_sub(g_defer.p_reads[i], r, idx, 1)) return 1;
    return 0;
}
static int defer_q_superset(const p_set_rt *q) {
    memset(g_defer.lmap, 0xff, sizeof g_defer.lmap);
    for (int i = 0; i < g_defer.p_rt.n; i++) if (g_defer.p_rt.color[i]) { int found = 0;
        // The indices must be the same: a normal fragment function's color(n) output is written to physical attachment n, and lmap only changes the write mask / blend and cannot move the output (only the _bf version with output mapping constants can).
        // With different indices, deferral would write P's output into a different attachment of Q.
        if (i < q->n && q->color[i] && sub_eq(&g_defer.p_rt, i, q, i)) { g_defer.lmap[i] = (uint8_t)i; found = 1; }
        if (!found) return 0;
    }
    return 1;
}
static int defer_take(const p_draw *dw, const p_draw_idx *di) {
    if (g_defer.n >= 64) { g_defer.reason = 20; return 0; }
    defer_snap *z = &g_defer.snap[g_defer.n++]; z->idx = di != NULL; if (dw) z->dw = *dw; if (di) z->di = *di;
    z->sc = R.sc; z->has_sc = R.has_sc; z->S_ = malloc(sizeof S); memcpy(z->S_, &S, sizeof S); for (int k = 0; k < 8; k++) z->pm[k] = (uint8_t)k; g_defer_draws++; return 1;
}
static void defer_release(void) { defer_release_one(&g_defer); }
static void defer_env(void);
static void defer_reset(void) { defer_clear_all(); g_defer_replaying = 0; defer_env(); }
static int defer_begin_q(const uint8_t *op) {
    int found = 0, first = -1;
    for (int i = 0; i < 4; i++) if (g_defer_slots[i].active && !g_defer_slots[i].at_q && g_defer_slots[i].q_op == op) { found = 1; if (first < 0) first = i; }
    if (!found) return 0;
    rp_flush();
    g_defer_cur = &g_defer_slots[first]; R.rt = g_defer.q_rt; R.has_rt = 1;
    for (int i = 0; i < 4 && !R.rt.depth; i++) { const defer_t *d = &g_defer_slots[i]; if (d->active && !d->at_q && d->q_op == op && d->q_rt.depth) { R.rt.depth = d->q_rt.depth; R.rt.dview = d->q_rt.dview; R.rt.has_dview = d->q_rt.has_dview; } }   // Attach the depth-stencil needed by any group (the depths of groups with the same Q have been checked compatible)
    memset(R.clear_c, 0, sizeof R.clear_c); R.clear_d = R.clear_s = 0;
    for (int i = 0; i < 4; i++) { defer_t *d = &g_defer_slots[i]; if (!d->active || d->at_q || d->q_op != op) continue;
        for (int j = 0; j < d->q_rt.n; j++) { int k = d->lmap[j]; if (k >= 0 && d->clear_c[k]) { R.clear_c[j] = 1; R.cc[j] = d->cc[k]; } }
        if (d->clear_d) { R.clear_d = 1; R.cd = d->cd; } if (d->clear_s) { R.clear_s = 1; R.cs = d->cs; }
        d->at_q = 1; g_defer_natq++;
    }
    return 1;
}
// Samples-passed counting starts (see the declaration by vis_clear)
static void vis_count_begin(void) {
    g_vis_on = 1; g_vis_counting = 1; vis_clear();
    if (g_enc && !g_enc_has_vis) { PD("M %llu occlusion query counting starts: render pass split here", g_stat_pass); rp_end(); }
}
static void defer_replay(void) {
    if (g_defer_replaying) return;
    int any = 0; for (int i = 0; i < 4; i++) if (g_defer_slots[i].active && g_defer_slots[i].at_q) any = 1;
    if (!any) return;
    typeof(S) save; memcpy(&save, &S, sizeof S); p_scissor sc = R.sc; int has_sc = R.has_sc; int vis = g_vis_counting;
    const uint8_t *en0 = g_exec_next; g_defer_replaying = 1; g_exec_next = NULL;
    for (int gi, after = 0; (gi = defer_next(1, after)) >= 0;) { defer_t *d = &g_defer_slots[gi]; after = d->born;   // In creation order: the groups' P ranges do not overlap and are arranged in sequence, so the group order is the original draw order
        g_defer_cur = d; if (d->reset_between) g_vis_counting = 0;
        { static int once; if (!once++) MLOG("deferred pass merge: first case pass %llu, group %d replays %d draws", g_stat_pass, gi, d->n); }   // With multiple groups, several groups may already have been created before the first replay, so it cannot be judged by g_defer_n == 1
        for (int i = 0; i < d->n; i++) { defer_snap *z = &d->snap[i]; static uint8_t lm[8]; for (int j = 0; j < 8; j++) lm[j] = d->lmap[j] == 0xff || d->lmap[j] >= 8 ? 0xff : z->pm[d->lmap[j]];
            memcpy(&S, z->S_, sizeof S); args_dirty_all(); R.sc = z->sc; R.has_sc = z->has_sc; g_pso_dirty = g_dss_dirty = 1; prog_resolve(); g_pso_lmap = lm; draw(z->idx ? NULL : &z->dw, z->idx ? &z->di : NULL); }
        defer_release_one(d);
    }
    g_vis_counting = vis; memcpy(&S, &save, sizeof S); args_dirty_all(); prog_resolve(); R.sc = sc; R.has_sc = has_sc; g_pso_lmap = NULL; g_pso_fsfn = nil; memset(&g_pso_fz, 0, sizeof g_pso_fz); g_pso_dirty = g_dss_dirty = 1; g_exec_next = en0; g_defer_replaying = 0; g_defer_cur = &g_defer_slots[0];
}
static void defer_fallback(void) {
    if (g_defer_replaying || !defer_has_active()) return;
    g_defer_fallbacks++; MLOG("【红】 deferred pass merge: groups still not replayed at the end of the submission; falling back to each group's original P target");
    if (g_enc) { enc_r_end(g_enc); g_enc = nil; if (g_rtdup_n) rtdup_flush(); if (g_nbcrt) bcrt_flush(); }
    typeof(S) save; memcpy(&save, &S, sizeof S); p_set_rt rt = R.rt; g_defer_replaying = 1;
    for (int gi, after = 0; (gi = defer_next(0, after)) >= 0;) { defer_t *d = &g_defer_slots[gi]; after = d->born; g_defer_cur = d; R.rt = d->p_rt; R.has_rt = 1; memcpy(R.clear_c, d->clear_c, 8); memcpy(R.cc, d->cc, sizeof R.cc);
        R.clear_d = d->clear_d; R.clear_s = d->clear_s; R.cd = d->cd; R.cs = d->cs;
        for (int i = 0; i < d->n; i++) { defer_snap *z = &d->snap[i]; memcpy(&S, z->S_, sizeof S); args_dirty_all(); R.sc = z->sc; R.has_sc = z->has_sc; g_pso_dirty = g_dss_dirty = 1; g_pso_lmap = z->pm; draw(z->idx ? NULL : &z->dw, z->idx ? &z->di : NULL); }
        rp_end(); defer_release_one(d);
    }
    memcpy(&S, &save, sizeof S); args_dirty_all(); R.rt = rt; g_defer_replaying = 0; g_defer_cur = &g_defer_slots[0];
}
static const uint8_t *defer_cont(int *ci) {   // The next segment after a list ends (within the same submit): first the caller return stack, then the remaining handles of this submit; returns NULL when there are none left
    for (;;) { int k = (*ci)++;
        if (k < g_ret_n) { if (g_ret_n > 16) return NULL; return g_ret[g_ret_n - 1 - k]; }
        k -= g_ret_n; if (k < g_nrest) return (const uint8_t *)g_rest[k];
        return NULL; }
}
// Deferral pre-screen (binary search on the store lookahead index, zero scanning): for every color subresource of P, the first "used as attachment / cleared" event after this draw must be "used as attachment under a different SetRenderTargets,
// whose targets cover all of P's colors"; cleared first / never used as attachment again in this submit -> deferral is impossible, return directly. Read events carry no level; handed to the full lookahead to check by level.
static int defer_pre(void) {
    if (!g_sdx_ok || !g_exec_cur || !g_exec_seq || g_sdx_op[g_exec_seq - 1] != g_exec_cur) return 0;
    uint32_t P = g_exec_seq - 1;
    for (int k = 0; k < R.rt.n; k++) { if (!R.rt.color[k]) continue;
        uint64_t ser; int lv, sl; rt_sub(&R.rt, k, &ser, &lv, &sl);
        int b = sdx_bucket(ser, 0); if (b < 0) return 0;
        uint32_t lo = g_sdx_bst[b], end = g_sdx_bst[b + 1], hi = end;
        while (lo < hi) { uint32_t m = (lo + hi) / 2; if (g_sdx[m].seq <= P) lo = m + 1; else hi = m; }
        int ok = 0, same = 0; uint32_t walk = 0, prt = lo > g_sdx_bst[b] && g_sdx[lo - 1].seq == P ? g_sdx[lo - 1].rtseq : SDX_NONE;   // SetRenderTargets sequence number of P's own render pass (taken from this draw's used-as-attachment event)
        for (uint32_t j = lo; j < end; j++) { const sdx_ev *e = &g_sdx[j];
            if (++walk > 64) return 0;   // Too many events (a heavily sampled texture): not taken as a candidate, conservative and avoids a long walk
            if (g_hoist_n && hoist_skipped(e->op)) continue;
            if (e->kind == SDX_READ || e->kind == SDX_NEED) continue;   // Read events carry no level (reading another level is not a conflict); handed to the full lookahead to check by level
            if (e->plane != 0 || e->lv != lv || e->sl != sl) continue;
            if (e->kind == SDX_CLEAR) return 0;
            if (e->rtseq == SDX_NONE || e->rtseq >= g_sdx_nop) return 0;
            p_set_rt rb; const p_set_rt *r = set_rt_op(g_sdx_op[e->rtseq], &rb);
            if (rt_same(r, &R.rt)) { if (e->rtseq != prt) same = 1; continue; }   // Same target: one immediately following is a continuation segment of P, one separated by other render passes is Q; the pre-screen does not distinguish them, and if there is still no other candidate at the end it is handed to the full lookahead
            for (int i = 0; i < R.rt.n; i++) { if (!R.rt.color[i]) continue; int f = 0;
                for (int q = 0; q < r->n && !f; q++) if (r->color[q] && sub_eq(&R.rt, i, r, q)) f = 1;
                if (!f) return 0; }
            ok = 1; break; }
        if (!ok && !same) return 0; }
    return 1;
}
static int ind_binst_on(void);
static void defer_try(const p_draw *dw, const p_draw_idx *di) {
    if (!defer_on() || defer_has_in_p() || g_defer_replaying || g_fz.active || g_fz_checking || !g_exec_next || !R.rt.n) return;
    if (ind_binst_on() && ((dw && dw->ind) || (di && di->ind))) return;
    int slot = defer_slot_free(); if (slot < 0) return;
    g_defer_cur = &g_defer_slots[slot];
    int ncol = 0; for (int i = 0; i < R.rt.n; i++) ncol += R.rt.color[i] != NULL; if (!ncol) return;   // Render passes with only depth-stencil attached (shadow maps etc.): Q is defined as covering P's colors, so a P without color can never be deferred -- previously the pre-screen let it through idly and the full lookahead scanned dozens of draws for nothing
    int has_clear = R.clear_d || R.clear_s; for (int i = 0; i < 8; i++) has_clear |= R.clear_c[i]; if (!has_clear) return;
    if (!defer_pre()) return;
    memset(&g_defer, 0, sizeof g_defer); g_defer.p_rt = R.rt; memcpy(g_defer.clear_c, R.clear_c, 8); memcpy(g_defer.cc, R.cc, sizeof R.cc);
    g_defer.clear_d = R.clear_d; g_defer.clear_s = R.clear_s; g_defer.cd = R.cd; g_defer.cs = R.cs;
    uint64_t tex[6][NTEX], img[6][32]; memcpy(tex, S.tex, sizeof tex); memcpy(img, S.img, sizeof img); const prog_t *pg = S.prog; ds_st ds = S.ds;
    const uint8_t *p = g_exec_next, *p_end = NULL, *qop = NULL; const p_set_rt *q = NULL; p_set_rt qbuf, scan_rt = R.rt; int srt_hit = -1, ci = 0, draws = 1, p_has_draw = 1; defer_collect_reads(&g_defer, pg, tex, img);   // The current draw is P's first
    for (int guard = 0; guard < 200000; guard++) {
        op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (rec_bad(h)) { rec_bad_red("deferral lookahead", p, h, NULL, NULL); g_defer.reason = 21; goto fail; }
        if (g_hoist_n && hoist_skipped(p)) { p += h.size; continue; }
        switch (h.op) {
            case OP_END: { const uint8_t *nx = defer_cont(&ci); if (!nx) { g_defer.reason = 1; goto fail; } p = nx; continue; }
            case OP_CALL: g_defer.reason = 2; goto fail;
            case OP_JUMP: memcpy(&p, a, 8); continue;
            case OP_BIND_PROGRAM: { p_bind_program bpt_; pg = prog_live(bind_program_rec(a, h.size, &bpt_)); break; }
            case OP_BIND_TEX: case OP_BIND_TEX1: case OP_BIND_IMG: { p_bind_handles t1; const p_bind_handles *b = bind_rec(h.op, a, &t1); bh_fresh(b); int lim = h.op == OP_BIND_IMG ? 32 : NTEX;
                if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= lim) for (int k = 0; k < b->n; k++) { if (h.op == OP_BIND_IMG) img[b->stage][b->first + k] = b->h[k]; else tex[b->stage][b->first + k] = b->h[k]; } break; }
            case OP_BIND_STATE: { const p_bind_state *b = a; if (b->kind == 5) memcpy(&ds, b->bytes, sizeof ds); break; }
            case OP_DRAW: case OP_DRAW_IDX:
                if (!p_end && ind_binst_on()) { p_draw dt_; p_draw_idx it_; const p_draw *d_ = h.op == OP_DRAW ? draw_rec(a, h.size, &dt_) : NULL; const p_draw_idx *x_ = h.op == OP_DRAW_IDX ? draw_idx_rec(a, h.size, &it_) : NULL;
                    if ((d_ && d_->ind) || (x_ && x_->ind)) { g_defer.reason = 2; goto fail; } }
                if (defer_prog_hits(pg, tex, img, &g_defer.p_rt, 1, 1)) { /* Suggestion: here, after identifying that an output mapping is needed but _bf is missing, call bf_want_note. */ g_defer.reason = 7; goto fail; }
                if (p_end) {   // Draws in the intermediate range: must not write textures P reads, must not write P's depth-stencil (and must not test stencil when P writes stencil)
                    if (srt_hit < 0) { srt_hit = 0; for (int k = 0; k < scan_rt.n && !srt_hit; k++) if (scan_rt.color[k] && defer_rt_hits_reads(&scan_rt, k)) srt_hit = 1; }   // Attachments change only at SetRenderTargets: computed once per segment
                    if (srt_hit) { g_defer.reason = 12; goto fail; }
                    if (scan_rt.depth && g_defer.p_rt.depth && scan_rt.depth->serial == g_defer.p_rt.depth->serial && (ds.dw || (g_defer.p_st && ds.st))) { g_defer.reason = 13; goto fail; }
                    break; }
                draws++; if (draws > 64) { g_defer.reason = 20; goto fail; } p_has_draw = 1; defer_collect_reads(&g_defer, pg, tex, img); g_defer.p_dw |= ds.dw; g_defer.p_st |= ds.st && ((S.st_wmask[0] | S.st_wmask[1]) != 0) && (ds.fail_f != NVN_STENCIL_OP_KEEP || ds.zfail_f != NVN_STENCIL_OP_KEEP || ds.zpass_f != NVN_STENCIL_OP_KEEP || ds.fail_b != NVN_STENCIL_OP_KEEP || ds.zfail_b != NVN_STENCIL_OP_KEEP || ds.zpass_b != NVN_STENCIL_OP_KEEP); if (g_defer.p_dw) { g_defer.reason = 8; goto fail; } break;
            case OP_RESET_COUNTER: g_defer.reset_between = 1; break;
            case OP_COPY_T2T: { const p_copy_t2t *c = a;   // Texture copy: allowed only if neither end touches P's attachments and the destination is not a texture P samples
                uint64_t ss = c->src ? c->src->serial : 0, ds_ = c->dst ? c->dst->serial : 0; int bad = !ss || !ds_;
                for (int k = 0; k < g_defer.p_rt.n && !bad; k++) if (g_defer.p_rt.color[k] && (g_defer.p_rt.color[k]->serial == ss || g_defer.p_rt.color[k]->serial == ds_)) bad = 1;
                if (g_defer.p_rt.depth && (g_defer.p_rt.depth->serial == ss || g_defer.p_rt.depth->serial == ds_)) bad = 1;
                for (int k = 0; k < g_defer.nreads && !bad; k++) if (h_ser(g_defer.p_reads[k]) == ds_) bad = 1;
                if (g_defer.nreads > 512) bad = 1;
                if (bad) { g_defer.reason = 3; g_defer.reason_op = h.op; goto fail; } break; }
            case OP_MULTI_DRAW: case OP_REPORT_COUNTER: case OP_RENDER_COND: case OP_UPDATE_UB: case OP_COPY_B2B: case OP_CLEAR_BUF: case OP_COPY_B2T: case OP_COPY_T2B: case OP_CLEAR_TEX: case OP_DISPATCH: case OP_DLSS: case OP_DRAW_TEX: g_defer.reason = 3; g_defer.reason_op = h.op; goto fail;
            case OP_CLEAR_COLOR: { const p_clear_color *c = a; if (!p_end) { g_defer.reason = 16; goto fail; }   // A clear inside P's continuation segment: do not defer
                if (c->index >= 0 && c->index < scan_rt.n && (defer_rt_hits_reads(&scan_rt, c->index) || (scan_rt.color[c->index] && defer_rt_hits_reads(&g_defer.p_rt, c->index)))) { g_defer.reason = 5; goto fail; } break; }
            case OP_CLEAR_DS: if (!p_end) { g_defer.reason = 16; goto fail; } break;
            case OP_SET_RT: { p_set_rt rb; const p_set_rt *r = set_rt_rec(a, h.size, &rb);
                if (!p_end && rt_same(r, &g_defer.p_rt)) break;   // The same target set once more (the game often sends it repeatedly): still a continuation segment of P, and its draws are deferred together
                if (!p_end) p_end = p; int shared = 0; for (int i = 0; i < g_defer.p_rt.n; i++) for (int j = 0; j < r->n; j++) if (g_defer.p_rt.color[i] && r->color[j] && sub_eq(&g_defer.p_rt, i, r, j)) shared = 1;
                if (shared) {   // An empty render pass (targets set, then changed again without drawing or clearing) touches no attachment: it is neither taken as Q nor counted as a conflict
                    const uint8_t *e = p + h.size; int ec = ci, empty = 0;
                    for (int g2 = 0; g2 < 200000; g2++) { op_hdr he; memcpy(&he, e, sizeof he);
                        if (rec_bad(he)) { rec_bad_red("deferral empty-pass lookahead", e, he, NULL, NULL); break; }
                        if (he.op == OP_JUMP) { memcpy(&e, e + 8, 8); continue; }
                        if (he.op == OP_END) { const uint8_t *nx = defer_cont(&ec); if (!nx) break; e = nx; continue; }
                        if (he.op == OP_SET_RT) { empty = 1; break; }
                        if (he.op == OP_DRAW || he.op == OP_DRAW_IDX || he.op == OP_MULTI_DRAW || he.op == OP_DRAW_TEX || he.op == OP_CLEAR_COLOR || he.op == OP_CLEAR_DS || he.op == OP_CALL || he.op == OP_DISPATCH || he.op == OP_CLEAR_TEX || he.op == OP_COPY_T2T || he.op == OP_COPY_B2T || he.op == OP_COPY_T2B || he.op == OP_DLSS) break;
                        e += he.size; }
                    if (empty) break; }
                if (!shared) break; if (!p_has_draw || !defer_q_superset(r)) { g_defer.reason = 6; goto fail; } qbuf = *r; q = &qbuf; qop = p; goto q_found; }
            default: break;
        }
        if (h.op == OP_SET_RT) { set_rt_rec(a, h.size, &scan_rt); srt_hit = -1; }
        p += h.size;
    }
fail:
    if (g_defer.reason && passdump()) PD("G %llu rejected reason=%d op=%d", g_stat_pass + 1, g_defer.reason, g_defer.reason_op); memset(&g_defer, 0, sizeof g_defer); return;
q_found:
    p = qop; op_hdr qh; memcpy(&qh, p, sizeof qh); p += qh.size; int q_body = 0, q_clears = 0;   // Binding tracking continues from the main scan's state (does not go back to S at the start of P)
    for (int guard = 0; guard < 200000; guard++) { op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (rec_bad(h)) { rec_bad_red("deferral Q lookahead", p, h, NULL, NULL); g_defer.reason = 21; goto fail; }
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        // The whole Q segment (up to the next SetRenderTargets / end of list): no draw may sample P's color attachments through a view covering P's level -- after deferral P's result is still in the tile and has not landed in main memory, so sampling would read old content
        if (h.op == OP_DRAW_TEX) { g_defer.reason = 3; g_defer.reason_op = h.op; goto fail; }   // not analysed (draw_tex)
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) { if (defer_prog_hits(pg, tex, img, &g_defer.p_rt, 1, 1)) { g_defer.reason = 14; goto fail; } q_body = 1; p += h.size; continue; }
        if (q_body && (h.op == OP_SET_RT || h.op == OP_END)) break;
        if (!q_body && h.op == OP_END) { const uint8_t *nx = defer_cont(&ci); if (!nx) { g_defer.reason = 9; goto fail; } p = nx; continue; }
        if (h.op == OP_CALL || h.op == OP_MULTI_DRAW) { g_defer.reason = 9; g_defer.reason_op = h.op; goto fail; }
        // After Q's SetRenderTargets and before its first draw and any clear, another SetRenderTargets arrives (the game sets targets repeatedly, the previous one being an empty render pass): if the new targets still cover P take it as Q, otherwise do not defer
        if (!q_body && h.op == OP_SET_RT && !q_clears) { p_set_rt r2b; const p_set_rt *r2 = set_rt_rec(a, h.size, &r2b); if (!defer_q_superset(r2)) { g_defer.reason = 15; goto fail; } qbuf = *r2; q = &qbuf; qop = p; p += h.size; continue; }
        if (h.op == OP_CLEAR_COLOR || h.op == OP_CLEAR_DS) q_clears = 1;
        if (!q_body && (h.op == OP_END || h.op == OP_SET_RT || h.op == OP_UPDATE_UB || h.op == OP_COPY_B2B || h.op == OP_CLEAR_BUF || h.op == OP_DISPATCH || h.op == OP_DLSS)) { g_defer.reason = 9; g_defer.reason_op = h.op; goto fail; }
        if (h.op == OP_BIND_PROGRAM) { p_bind_program bpt_; pg = prog_live(bind_program_rec(a, h.size, &bpt_)); } else if (h.op == OP_BIND_TEX || h.op == OP_BIND_TEX1 || h.op == OP_BIND_IMG) { p_bind_handles t1; const p_bind_handles *b = bind_rec(h.op, a, &t1); bh_fresh(b); int lim = h.op == OP_BIND_IMG ? 32 : NTEX; if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= lim) for (int k = 0; k < b->n; k++) { if (h.op == OP_BIND_IMG) img[b->stage][b->first + k] = b->h[k]; else tex[b->stage][b->first + k] = b->h[k]; } }
        else if (h.op == OP_CLEAR_COLOR) { const p_clear_color *c = a; if (c->index >= 0 && c->index < q->n && q->color[c->index]) for (int i = 0; i < g_defer.p_rt.n; i++) if (g_defer.p_rt.color[i] && sub_eq(q, c->index, &g_defer.p_rt, i)) { g_defer.reason = 10; goto fail; } }
        p += h.size;
    }
    if (!q || !defer_q_superset(q) || g_defer.n >= 64) { g_defer.reason = 11; goto fail; }
    for (int i = 0; i < 4; i++) if (&g_defer_slots[i] != &g_defer && g_defer_slots[i].active && g_defer_slots[i].q_op == qop && !defer_same_q_depth(&g_defer_slots[i], q)) { g_defer.reason = 17; goto fail; }
    g_defer.q_rt = *q; if (!q->depth && g_defer.p_rt.depth) { g_defer.q_rt.depth = g_defer.p_rt.depth; g_defer.q_rt.dview = g_defer.p_rt.dview; g_defer.q_rt.has_dview = g_defer.p_rt.has_dview; } { int na = 0; for (int i = 0; i < 4; i++) { const defer_t *d = &g_defer_slots[i]; if (d != &g_defer && d->active && d->at_q) na += d->n; }
      if (na + 1 > 64) { g_defer.reason = 20; goto fail; } }
    g_defer.q_op = qop; g_defer.p_end_op = p_end; g_defer.in_p = 1; g_defer.active = 1; g_defer_nact++; g_defer_pend = p_end; g_defer_n++; g_defer.born = g_defer_n;
    // Chained: this render pass is exactly the Q of upstream groups (they are at_q, waiting to be replayed when this render pass opens), and this render pass is itself deferred as a whole -- the upstream groups are merged into the new group in creation order:
    // the target space of an upstream group = this render pass's targets = the new group's P targets, and the snapshot's mapping is composed as pm' = upstream lmap o pm; the upstream clears are already in R and are carried along with the new group below
    for (int gi, after = 0; (gi = defer_next(1, after)) >= 0;) { defer_t *d = &g_defer_slots[gi]; after = d->born; if (d == &g_defer) continue;
        for (int k = 0; k < 8; k++) if (d->lmap[k] != 0xff && d->lmap[k] != k) { g_defer.reason = 18; goto fail; }   // Only merge in upstream groups with an identity mapping (see defer_q_superset)
        for (int i = 0; i < d->n; i++) { defer_snap z = d->snap[i]; uint8_t pm[8]; for (int k = 0; k < 8; k++) pm[k] = d->lmap[k] == 0xff || d->lmap[k] >= 8 ? 0xff : z.pm[d->lmap[k]];
            memcpy(z.pm, pm, 8); g_defer.snap[g_defer.n++] = z; }
        g_defer.reset_between |= d->reset_between; d->n = 0; defer_release_one(d); } if (!defer_take(dw, di)) { defer_release_one(&g_defer); return; }
    memset(R.clear_c, 0, sizeof R.clear_c); R.clear_d = R.clear_s = 0; PD("G %llu accepted group %d P→Q draws=%d", g_stat_pass + 1, slot, draws);
}
// Pre-screen of the necessary condition for merging (binary search on the submit index, zero scanning on failure): merging requires that "the first draw of the later pass (the next SET_RT with a different target that has not been hoisted)
// samples some color attachment of the earlier pass", i.e. there is an SDX_READ event for that attachment at that draw's sequence number. If not satisfied there is certainly no merge, saving the per-operation scan below;
// only if satisfied does it go through the original planning (the decision is exactly the same as without the pre-screen). When the index is unavailable, plan as before.
static int fz_prefilter(void) {
    if (!g_sdx_ok || !g_exec_seq || g_sdx_op[g_exec_seq - 1] != g_exec_cur) return 1;
    uint32_t P = g_exec_seq - 1, lo = 0, hi = g_rtx_n;
    while (lo < hi) { uint32_t m = (lo + hi) / 2; if (g_rtx_seq[m] <= P) lo = m + 1; else hi = m; }
    for (; lo < g_rtx_n; lo++) { const uint8_t *op = g_sdx_op[g_rtx_seq[lo]]; if (g_hoist_n && hoist_skipped(op)) continue; p_set_rt rb; if (!rt_same(&R.rt, set_rt_op(op, &rb))) break; }
    if (lo >= g_rtx_n) return 0;
    uint32_t r2 = g_rtx_seq[lo], a = 0, b = g_drx_n;
    while (a < b) { uint32_t m = (a + b) / 2; if (g_drx_seq[m] <= r2) a = m + 1; else b = m; }
    if (a >= g_drx_n) return 0;
    uint32_t fd = g_drx_seq[a];
    for (uint32_t k = lo + 1; k < g_rtx_n && g_rtx_seq[k] < fd; k++) if (!(g_hoist_n && hoist_skipped(g_sdx_op[g_rtx_seq[k]]))) return 0;   // The target changes again before the first draw: step two of the original planning gives up as well
    for (int j = 0; j < R.rt.n && j < 8; j++) { if (!R.rt.color[j]) continue; int bk = sdx_bucket(R.rt.color[j]->serial, 0); if (bk < 0) continue;
        uint32_t e0 = g_sdx_bst[bk], e1 = g_sdx_bst[bk + 1];
        while (e0 < e1) { uint32_t m = (e0 + e1) / 2; if (g_sdx[m].seq < fd) e0 = m + 1; else e1 = m; }
        for (; e0 < g_sdx_bst[bk + 1] && g_sdx[e0].seq == fd; e0++) if (g_sdx[e0].kind == SDX_READ) return 1; }
    return 0;
}
static void fuse_try(void) {
    if (g_fz.active || !g_exec_next || g_hoist_n + 12 > HOIST_MAX || !R.rt.n) return;
    if (!fz_prefilter()) return;
    // One: from the earlier pass to the next SetRenderTargets, only draws and state are allowed
    const uint8_t *p = NULL, *r2op = NULL, *reuse[8]; int nreuse = 0; const p_set_rt *r2 = NULL; p_set_rt r2b; p_scissor sc = R.sc; int has_sc = R.has_sc;
    fz_cursor cur = fz_cursor_from_exec(); op_hdr h; const void *a;
    for (int guard = 0; guard < 200000 && !r2; guard++) {
        if (!fz_next(&cur, &p, &h, &a)) return;
        switch (h.op) {
            case OP_COPY_T2T: case OP_COPY_B2T: case OP_COPY_T2B: case OP_CLEAR_TEX: case OP_DISPATCH: case OP_DLSS: case OP_RENDER_COND:
            case OP_CLEAR_COLOR: case OP_CLEAR_DS: case OP_UPDATE_UB: case OP_COPY_B2B: case OP_CLEAR_BUF: return;
            case OP_SCISSOR: sc = *(const p_scissor *)a; has_sc = 1; break;
            case OP_SET_RT: {
                int pend = R.clear_d || R.clear_s; for (int i = 0; i < 8; i++) pend |= R.clear_c[i];
                set_rt_rec(a, h.size, &r2b);
                if (rt_same(&R.rt, &r2b)) {
                    if (g_enc_mode == 1 || pend || !R.has_rt || !tbdr_on() || nreuse >= 8) return;
                    reuse[nreuse++] = p; continue;
                }
                r2 = &r2b; r2op = p; continue;
            }
            default: break;
        }
    }
    if (!r2 || rt_same(&R.rt, r2)) return;
    // Two: from the start of the later pass to its first draw, only clears (not clearing shared attachments) and state are allowed
    const uint8_t *cl[8]; int ncl = 0; uint8_t clr[8] = {0}; MTLClearColor cc[8]; int cd_f = 0, cs_f = 0; double cdv = 0; uint32_t csv = 0;
    if (!fz_next(&cur, &p, &h, &a)) return;   // Continue from the cursor of step one (already past the later pass's SET_RT, keeping the cross-handle / return stack position)
    for (int guard = 0; guard < 200000; guard++) {
        if (h.op == OP_DRAW_TEX) return;   // not analysed (draw_tex): no merge across it
        if (h.op == OP_DRAW || h.op == OP_DRAW_IDX) break;
        switch (h.op) {
            case OP_COPY_T2T: case OP_COPY_B2T: case OP_COPY_T2B: case OP_CLEAR_TEX: case OP_DISPATCH: case OP_DLSS: case OP_SET_RT: case OP_UPDATE_UB: case OP_COPY_B2B: case OP_CLEAR_BUF: case OP_RENDER_COND: return;
            case OP_SCISSOR: sc = *(const p_scissor *)a; has_sc = 1; break;
            case OP_CLEAR_COLOR: { const p_clear_color *c = a; if (ncl >= 8 || c->index < 0 || c->index >= r2->n || !r2->color[c->index] || c->mask != 0xf) return;
                const tex_t *t = r2->color[c->index];
                if (has_sc && !(sc.x <= 0 && sc.y <= 0 && sc.x + sc.w >= (int)t->d.width && sc.y + sc.h >= (int)t->d.height)) return;
                clr[c->index] = 1; cc[c->index] = MTLClearColorMake(c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3]); cl[ncl++] = p; break; }
            case OP_CLEAR_DS: { const p_clear_ds *c = a; if (ncl >= 8 || !r2->depth) return;
                if (c->depth_mask) { cd_f = 1; cdv = c->depth; } if (c->stencil_mask) { cs_f = 1; csv = (uint32_t)c->stencil; } cl[ncl++] = p; break; }
            default: break;
        }
        if (!fz_next(&cur, &p, &h, &a)) return;
    }
    // Three: union of attachments (the earlier pass's attachments keep their original indices, those unique to the later pass are appended), consistent sizes, compatible depth
    p_set_rt U = R.rt; int n = R.rt.n; int8_t p2map[8]; memset(p2map, -1, sizeof p2map);
    for (int k = 0; k < r2->n && k < 8; k++) { if (!r2->color[k]) continue;
        int j = -1; for (int m = 0; m < R.rt.n; m++) if (R.rt.color[m] && sub_eq(&R.rt, m, r2, k)) { j = m; break; }
        if (j < 0) { if (n >= 8) return; j = n++; U.color[j] = r2->color[k]; U.cview[j] = r2->cview[k]; U.has_cview[j] = r2->has_cview[k]; }
        else if (clr[k]) return;   // The start of the later pass wants to clear an attachment the earlier pass is drawing to: after merging this clear has nowhere to go
        p2map[k] = (int8_t)j; }
    U.n = n;
    { uint64_t s0; int l0, x0; rt_sub(&U, 0, &s0, &l0, &x0); if (!U.color[0]) return;
      uint32_t w0 = MAX(U.color[0]->d.width >> l0, 1u), h0 = MAX(U.color[0]->d.height >> l0, 1u);
      for (int j = 1; j < n; j++) { uint64_t s_; int l_, x_; rt_sub(&U, j, &s_, &l_, &x_); if (!U.color[j] || MAX(U.color[j]->d.width >> l_, 1u) != w0 || MAX(U.color[j]->d.height >> l_, 1u) != h0) return; } }
    int depth_from_r2 = 0;
    if (R.rt.depth && r2->depth && !sub_eq(&R.rt, 8, r2, 8)) return;
    if (!R.rt.depth && r2->depth) { U.depth = r2->depth; U.dview = r2->dview; U.has_dview = r2->has_dview; depth_from_r2 = 1; }
    if ((cd_f || cs_f) && !depth_from_r2) return;   // The depth is already in use in the earlier pass: the depth clear at the start of the later pass has nowhere to go
    // Four: draws of the earlier pass must not sample attachments brought in by the later pass; when the depth comes from the later pass, depth-stencil testing must not be enabled
    static uint64_t tex[6][NTEX], img[6][32]; memcpy(tex, S.tex, sizeof tex); memcpy(img, S.img, sizeof img);
    const prog_t *pg = S.prog; ds_st ds = S.ds;
    cur = fz_cursor_from_exec();
    for (;;) {   // The first loop iteration checks the draw that opens the render pass (current state), then checks the draws in the range one by one
        if (depth_from_r2 && (ds.dt || ds.dw || ds.st)) return;
        for (int j = R.rt.n; j < n; j++) if (prog_samples_ser(pg, tex, img, U.color[j]->serial)) return;
        if (depth_from_r2 && prog_samples_ser(pg, tex, img, U.depth->serial)) return;
        for (;;) {
            const uint8_t *q; op_hdr hq; const void *aq;
            if (!fz_next(&cur, &q, &hq, &aq)) return;
            if (q == r2op) goto planned;
            if (hq.op == OP_BIND_PROGRAM) { p_bind_program bpt_; pg = prog_live(bind_program_rec(aq, hq.size, &bpt_)); }
            else if (hq.op == OP_BIND_STATE) { const p_bind_state *b = aq; if (b->kind == 5) memcpy(&ds, b->bytes, sizeof ds); }
            else if (hq.op == OP_BIND_TEX || hq.op == OP_BIND_TEX1 || hq.op == OP_BIND_IMG) { p_bind_handles t1; const p_bind_handles *b = bind_rec(hq.op, aq, &t1); bh_fresh(b); int lim = hq.op == OP_BIND_IMG ? 32 : NTEX;
                if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= lim) for (int k = 0; k < b->n; k++) { if (hq.op == OP_BIND_IMG) img[b->stage][b->first + k] = b->h[k]; else tex[b->stage][b->first + k] = b->h[k]; } }
            else if (hq.op == OP_DRAW_TEX) return;   // not analysed (draw_tex): no merge across it
            else if (hq.op == OP_DRAW || hq.op == OP_DRAW_IDX) break;
        }
    }
planned:
    {   // Five: pre-screen the first draw of the later pass (static conditions), to avoid attaching the union of attachments for nothing: track the program and texture bindings up to that draw
        const prog_t *pg2 = S.prog; static uint64_t t2[6][NTEX], i2[6][32]; memcpy(t2, S.tex, sizeof t2); memcpy(i2, S.img, sizeof i2);
        cur = fz_cursor_from_exec();
        for (;;) { const uint8_t *q; op_hdr hq; const void *aq; if (!fz_next(&cur, &q, &hq, &aq)) return; if (q == p) break;
            if (hq.op == OP_BIND_PROGRAM) { p_bind_program bpt_; pg2 = prog_live(bind_program_rec(aq, hq.size, &bpt_)); }
            else if (hq.op == OP_BIND_TEX || hq.op == OP_BIND_TEX1 || hq.op == OP_BIND_IMG) { p_bind_handles t1; const p_bind_handles *b = bind_rec(hq.op, aq, &t1); bh_fresh(b); int lim = hq.op == OP_BIND_IMG ? 32 : NTEX;
                if (b->stage >= 0 && b->stage < 6 && b->first >= 0 && b->first + b->n <= lim) for (int k = 0; k < b->n; k++) { if (hq.op == OP_BIND_IMG) i2[b->stage][b->first + k] = b->h[k]; else t2[b->stage][b->first + k] = b->h[k]; } }
        }
        NvProg *pr2 = pg2 ? prog_get(pg2) : nil; NvShader *vs2 = pr2 ? pr2->sh[0] : nil, *fs2 = pr2 ? pr2->sh[1] : nil;
        if (!vs2 || !fs2) return;
        int touches = 0;
        for (int st = 0; st < 5; st++) { __unsafe_unretained NvShader *sh = pr2->sh[st]; if (!sh || sh->stage >= 6) continue;
            for (int i = 0; i < sh->rf.nb; i++) { const nvn_rbind *bb = &sh->rf.b[i]; uint64_t h;
                if (bb->kind == NVN_RB_IMG) h = bb->reg < 32 ? i2[sh->stage][bb->reg] : 0; else if (bb->kind == NVN_RB_TEX || bb->kind == NVN_RB_TBUF) h = tex_slot_h(t2[sh->stage], i2[sh->stage], bb->reg); else continue;
                uint64_t ser = h ? h_ser(h) : 0; if (!ser) continue;
                int j = -1; for (int m = 0; m < R.rt.n; m++) if (R.rt.color[m] && R.rt.color[m]->serial == ser) { j = m; break; }
                if (j < 0) continue;
                if (sh != fs2 || bb->kind != NVN_RB_TEX || (fs2->rf.fc_mixed[bb->reg >> 6] >> (bb->reg & 63) & 1)) return;
                int any = 0;
                for (int c = 0; c < fs2->rf.nfc; c++) if (fs2->rf.fc_reg[c] == bb->reg) { int l = fs2->rf.fc_locn[c];
                    if (l >= 32 || (vs2->rf.uv_attr[l] < 0 && vs2->rf.uv_aff_attr[l] < 0)) return; any = 1; }
                if (!any) return;
                touches = 1; } }
        if (!touches) return;   // The later pass does not read the earlier pass's attachments: merging has no benefit
        int ident = 1; for (int c = 0; c < 8; c++) if (fs2->rf.color_mask >> c & 1) { if (p2map[c] < 0) return; if (p2map[c] != c) ident = 0; }
        if (!ident && !fs2->rf.nfo) return;
    }
    memset(&g_fz, 0, sizeof g_fz);
    g_fz.active = 1; g_fz.phase = 1; g_fz.n1 = R.rt.n; g_fz.nreuse = nreuse; g_fz.rt1 = R.rt; g_fz.rt2 = *r2; g_fz.rt2_op = r2op; memcpy(g_fz.reuse, reuse, sizeof reuse); memcpy(g_fz.p2map, p2map, 8);
    for (int j = 0; j < 8; j++) g_fz.lmap1[j] = j < R.rt.n ? (uint8_t)j : 0xff;
    fz_probe_cov2(r2, p, p2map, clr, g_fz.n1, n);
    g_fz.skip[g_fz.nskip++] = r2op; for (int i = 0; i < ncl; i++) g_fz.skip[g_fz.nskip++] = cl[i];
    for (int i = 0; i < g_fz.nskip; i++) g_hoist_skip[g_hoist_n++] = g_fz.skip[i];
    R.rt = U;
    memcpy(g_fz.clr2, clr, 8); memcpy(g_fz.cc2, cc, sizeof cc); g_fz.cd2f = (uint8_t)cd_f; g_fz.cs2f = (uint8_t)cs_f; g_fz.cd2 = cdv; g_fz.cs2 = csv;
    for (int k = 0; k < 8; k++) if (clr[k]) { R.clear_c[p2map[k]] = 1; R.cc[p2map[k]] = cc[k]; }
    if (cd_f) { R.clear_d = 1; R.cd = cdv; } if (cs_f) { R.clear_s = 1; R.cs = csv; }
    if (!g_fz_n++) MLOG("readable-tile pass merge: first case pass %llu (%d physical attachments)", g_stat_pass + 1, n);
    PD("F %llu merge with the next pass (readable tile): physical attachments %d, previous pass %d", g_stat_pass + 1, n, R.rt.n == n ? g_fz.n1 : g_fz.n1);
}
// 可读瓦片版的「第 j 个输出写附件 k」常量编号（S2A.Dsh DshFetch.OmIndex 同一公式）：前 4 个输出 64 + 8 j + k，第 5–8 个 128 + 8 (j − 4) + k（96–127 有 100 / 101 别的常量）
static inline int bf_om_index(int j, int k) { return j < 4 ? 64 + 8 * j + k : 128 + 8 * (j - 4) + k; }
// 与打包时生成的 S2A_BC_ON 保持一致。相同着色器的其它采样仍可独立读取瓦片。
static int bf_uses_gradients(NvShader *fs, const int *fx) {
    for (uint32_t mask = fs->primitive_gradients; mask; mask &= mask - 1) {
        unsigned i = __builtin_ctz(mask);
        if (i < fs->rf.nfc && fx[i] >= 0) return 1;
    }
    return 0;
}
#ifndef BF_SPECIALIZE   // 单测换成可控快慢的桩
#define BF_SPECIALIZE(lib, cv, e) fn_spec((lib), @"main0", (cv), (e))
#endif
static id<MTLFunction> bf_fn(NvShader *fs, const int *fx, uint8_t fbmask, const uint8_t *lmap) {   // The readable tile version is specialized by constants (cached)
    // 预热种子可能来自另一种 GPU。仅变更输出映射时没有瓦片输入，也不需要重心坐标。
    if (!g_barycentric && bf_uses_gradients(fs, fx)) return nil;
    bf_key bk; memset(&bk, 0, sizeof bk); memcpy(bk.key, fs->key, sizeof bk.key); bk.fbmask = fbmask; bk.nfc = (uint8_t)MIN(fs->rf.nfc, 32);
    for (int i = 0; i < bk.nfc; i++) bk.fx[i] = (int8_t)fx[i];
    memcpy(bk.lmap, lmap, 8);
    hl_unfair_lock(&g_fz_fn_lock);
    __unsafe_unretained id<MTLFunction> hit = hm_get_id(&g_bf_fn, &bk);
    if (hit) { id<MTLFunction> f = hit; os_unfair_lock_unlock(&g_fz_fn_lock); return f; }
    dispatch_group_t fly = hm_get_id(&g_bf_fly, &bk);
    if (fly) {   // 同键正有人在特化：等它（只等这一个键），再查表；它失败了这次也按失败返回（不接着重编，同原先失败不进表）
        os_unfair_lock_unlock(&g_fz_fn_lock);
        uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        hl_group_wait(fly, DISPATCH_TIME_FOREVER);
        atomic_fetch_add(&g_bf_fly_waits, 1); atomic_fetch_add(&g_bf_fly_wait_ns, clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0);
        hl_unfair_lock(&g_fz_fn_lock); id<MTLFunction> f = hm_get_id(&g_bf_fn, &bk); os_unfair_lock_unlock(&g_fz_fn_lock);
        return f;
    }
    fly = dispatch_group_create(); dispatch_group_enter(fly); hm_put_id(&g_bf_fly, &bk, fly);
    int load = !fs->bf_tried; if (load) fs->bf_tried = 1;   // the shader's _bf library, once by name（读在锁外；同一着色器别的键这时到，见下面等库）
    id<MTLLibrary> lib = fs->bf_lib;
    os_unfair_lock_unlock(&g_fz_fn_lock);
    if (load) {
        size_t kl = strlen(fs->key); NSError *e = nil;
        NSString *path = [NSString stringWithFormat:@"%.*s_bf", (int)(kl > 2 ? kl - 2 : kl), fs->key];
        lib = lib_from_pack(path.UTF8String, &e);   // S2Arm: from the library container, or its file without one
        if (!lib) MLOG("【红】 failed to load the readable-tile version %s: %s", path.UTF8String, e.localizedDescription.UTF8String);
        hl_unfair_lock(&g_fz_fn_lock); fs->bf_lib = lib; fs->bf_tried = lib ? 2 : 3; if (lib) g_bf_libs++; os_unfair_lock_unlock(&g_fz_fn_lock);
    } else {   // 别的线程正在读这个着色器的库（bf_tried == 1）：读完前每 1 ms 看一次（读库是一次文件读 + 建库，毫秒级，只同一着色器的不同键碰得上）
        for (;;) { hl_unfair_lock(&g_fz_fn_lock); int st = fs->bf_tried; lib = fs->bf_lib; os_unfair_lock_unlock(&g_fz_fn_lock); if (st != 1) break; hl_usleep(1000); }
    }
    id<MTLFunction> f = nil;
    if (lib) {
        MTLFunctionConstantValues *cv = [MTLFunctionConstantValues new];
        for (int i = 0; i < fs->rf.nfc; i++) { int v = fx[i]; [cv setConstantValue:&v type:MTLDataTypeInt atIndex:(NSUInteger)i]; }
        for (int q = 0; q < 8; q++) { bool b = fbmask >> q & 1; [cv setConstantValue:&b type:MTLDataTypeBool atIndex:(NSUInteger)(32 + q)]; }
        for (int j = 0; j < fs->rf.nfo; j++) for (int q = 0; q < 8; q++) { bool b = lmap[q] == fs->rf.fo_color[j]; [cv setConstantValue:&b type:MTLDataTypeBool atIndex:(NSUInteger)bf_om_index(j, q)]; }
        NSError *e = nil; f = BF_SPECIALIZE(lib, cv, &e);
        if (!f) {
            NSMutableString *k = [NSMutableString stringWithFormat:@"%02x", fbmask];
            for (int i = 0; i < fs->rf.nfc; i++) [k appendFormat:@",%d", fx[i]];
            for (int j = 0; j < 8; j++) [k appendFormat:@"/%02x", lmap[j]];
            MLOG("【红】 readable-tile version specialization failed %s (%s): %s", fs->key, k.UTF8String, e.localizedDescription.UTF8String);
        }
    }
    hl_unfair_lock(&g_fz_fn_lock); if (f) hm_put_id(&g_bf_fn, &bk, f); hm_del_id(&g_bf_fly, &bk); os_unfair_lock_unlock(&g_fz_fn_lock);
    dispatch_group_leave(fly);
    return f;
}
// ref: constant buffer slot << 16 | vec4 index (0..4095, a 64 KB buffer) << 2 | component (nvn_refl.m; it was slot << 8 with 64 vec4s, upstream reference implementation, MIT)
static int ubo_float(int slot, uint32_t ref, float *out) {   // Component cmp of vector vec of the uniform slot (read on the CPU side; not read if it falls within a buffer write pending execution in this submit)
    int sl = ref >> 16, vec = ref >> 2 & 4095, cmp = ref & 3;
    if (slot < 0 || slot >= 6 || sl < 0 || sl >= 16) return 0;
    const p_bind_buf *u = &S.ubo[slot][sl]; uint64_t off = (uint64_t)vec * 16 + (uint64_t)cmp * 4;
    if (!u->addr || off + 4 > u->size || pend_hits(u->addr + off, 4)) return 0;
    const uint8_t *p = addr_cpu(u->addr + off, 4);
    if (!p) return 0;
    memcpy(out, p, 4); return 1;
}
// The game profile's zero_skip (game.tsv, filled at library build from games/zero_skip.tsv by title ID): "<fragment key>:<ubo register>:<vector>:<component>", whitespace-separated.
//   DM_NVN_ZSKIP_FACTS replaces the list (0 = none). Read once, before the first lookup; unit tests' zskip_test_add entries stay
static int g_zskip_loaded;
static void zskip_facts_load(void) {
    g_zskip_loaded = 1;
    const char *e = getenv("DM_NVN_ZSKIP_FACTS"), *src = e && *e ? e : DM_GAME_ZERO_SKIP;
    if (!strcmp(src, "0")) return;
    for (const char *q = src; *q;) { size_t n = strcspn(q, " \t,");
        char w[64]; char key[17]; int slot, vec, comp, used = 0;
        if (n && n < sizeof w) { memcpy(w, q, n); w[n] = 0;
            if (sscanf(w, "%16[0-9a-f]:%d:%d:%d%n", key, &slot, &vec, &comp, &used) == 4 && used == (int)n && strlen(key) >= 8 && (slot < 0 || (slot < 18 && vec >= 0 && vec < 1024 && comp >= 0 && comp < 4))) zskip_test_add(key, slot, vec, comp);
            else RED_ONCE(49, "zero_skip entry not understood (want <key>:<ubo>:<vec>:<comp>), ignored"); }
        q += n; q += strspn(q, " \t,"); }
    if (g_zskip_nf) MLOG("zero-source skip facts: %d shader(s) (%s)", g_zskip_nf, e && *e ? "DM_NVN_ZSKIP_FACTS" : "profile key zero_skip");
}
static int zskip_fact_for(const char *key, zskip_fact *out) {
    if (!key) return 0;
    if (!g_zskip_loaded) zskip_facts_load();
    for (int i = 0; i < g_zskip_nf; i++) if (!strncmp(key, g_zskip_facts[i].key, strlen(g_zskip_facts[i].key))) { *out = g_zskip_facts[i]; return 1; }   // Runtime keys carry the _b suffix
    return 0;
}
static int zskip_view_zero(int tid) {
    if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) return 0;
    treg_t *r = &g_treg[tid]; const tex_t *t = &r->t; int lv0 = r->has_v && r->v.set_levels ? r->v.base_level : 0;
    int nl = r->has_v && r->v.set_levels && r->v.nlevels > 0 ? r->v.nlevels : 1;
    int sl0 = r->has_v && r->v.set_layers ? r->v.min_layer : 0;
    int ns = r->has_v && r->v.set_layers && r->v.nlayers > 0 ? r->v.nlayers : 1;
    for (int l = 0; l < nl; l++) for (int s = 0; s < ns; s++) if (!zskip_has(t->serial, lv0 + l, sl0 + s)) return 0;
    return 1;
}
// While an occlusion query is counting, a skipped draw should have contributed passed samples: it only does not matter if "there is no report before the next reset".
// Looking forward in replay order from after this draw: sample count reset encountered first -> does not matter (return 1); sample count report encountered first, or the end cannot be seen (submit ends) -> matters (return 0)
static int zskip_vis_dead(void) {
    if (!g_vis_counting) return 1;
    const uint8_t *p = g_exec_next; int ci = 0; if (!p) return 0;
    for (int guard = 0; guard < 200000; guard++) { op_hdr h; memcpy(&h, p, sizeof h); const void *a = p + 8;
        if (rec_bad(h)) { rec_bad_red("occlusion lookahead", p, h, NULL, NULL); return 0; }
        if (h.op == OP_JUMP) { memcpy(&p, a, 8); continue; }
        if (h.op == OP_END) { p = defer_cont(&ci); if (!p) return 0; continue; }
        if (h.op == OP_CALL) return 0;
        if (h.op == OP_RESET_COUNTER || h.op == OP_REPORT_COUNTER) { uint64_t t; memcpy(&t, a, 8); if (t == NVN_COUNTER_TYPE_SAMPLES_PASSED) return h.op == OP_RESET_COUNTER; }
        p += h.size; }
    return 0;
}
static int zskip_can_draw(NvProg *pr) {
    // Skip conditions (all must hold): the fragment key is in the fact table, the view bound to every texture slot declared by its reflection covers only subresources known to be all zero, the coefficient is finite,
    // no depth write and no stencil, not counting an occlusion query, and every color attachment to be written is already 0 (a candidate cleared entirely to 0 in this render pass, or known all zero) -- writing 0 over 0.
    // Reasons for not holding (the N line of PASSDUMP): 1 depth / stencil 2 occlusion query counting with a report before the reset 3 coefficient unreadable or non-finite 4 image slot 5 sampled view not known all zero 6 no target 7 target is not 0
    if (!zskip_on() || !pr) return 0;
    NvShader *fs = nil; for (int st = 0; st < 5; st++) if (pr->sh[st] && pr->sh[st]->stage == 1) fs = pr->sh[st];
    zskip_fact f; float coeff; int why = 0;
    if (!fs || !zskip_fact_for(fs->key, &f)) return 0;
    if (S.ds.dw || S.ds.st) why = 1;
    else if (!zskip_vis_dead()) why = 2;
    else if (f.ubo_slot >= 0 && (!ubo_float(1, (uint32_t)((f.ubo_slot << 16) | (f.vec << 2) | f.comp), &coeff) || !isfinite(coeff))) why = 3;   // ubo_slot < 0: this shader has no coefficient
    for (int i = 0; !why && i < fs->rf.nb; i++) { nvn_rbind *b = &fs->rf.b[i];
        if (b->kind == NVN_RB_IMG || b->kind == NVN_RB_IMGU) { why = 4; break; }
        if (b->kind != NVN_RB_TEX && b->kind != NVN_RB_TBUF) continue;
        int tid = (int)(tex_slot_h(S.tex[1], S.img[1], b->reg) & 0xfffff); if (!zskip_view_zero(tid)) why = 5; }
    if (!why && (!R.has_rt || !R.rt.n)) why = 6;
    for (int i = 0; !why && i < R.rt.n && i < 8; i++) { if (!R.rt.color[i]) continue;
        int pending = g_enc ? g_zskip_cand_ok[i] : zskip_zero_clear(i);   // Render pass already open: look at the candidates noted when the render pass was opened (not yet drawn to); not open: look at the pending clears
        if (!pending && (g_enc || R.clear_c[i] || !zskip_target_zero(R.rt.color[i], &R.rt.cview[i], R.rt.has_cview[i]))) why = 7; }
    if (why) PD("N %llu zero-source draw not skipped reason=%d set %d", g_stat_pass + 1, why, g_zskip_n);
    return !why;
}
// 本像素证明（uv_proof / scr_proof）的 y 约定 v = (1 − y) / 2 只在左上角原点、视口不 swizzle 时等于本像素的行：左下角原点（g_origin_ll）
//   视口段把视口上下翻转（v.originY += v.height），视口 swizzle（如 NEGATIVE_Y）也会翻 y，同一式子读到镜像行（画面线审 10-30）；任一成立就不证
static int vp_y_upper_left(void) {
    uint32_t sw; memcpy(&sw, S.vp_sw[0], 4);
    return !atomic_load_explicit(&g_origin_ll, memory_order_relaxed) && !sw;
}
static int uv_proof(NvShader *vs, int locn, const p_draw *dw, const p_draw_idx *di) {   // The interpolated output locn at every pixel center is exactly this pixel's texel center: u = (x + 1) / 2, v = (1 - y) / 2, w = 1, viewport and scissor cover the whole block
    if (locn < 0 || locn >= 32 || vs->rf.pos_attr < 0 || !vp_y_upper_left()) return 0;
    int direct = vs->rf.uv_attr[locn] >= 0, aff = vs->rf.uv_aff_attr[locn] >= 0;
    if (!direct && !aff) return 0;
    float sc[4] = {1, 0, 1, 0};   // Pass-through as-is = scale 1, offset 0
    if (!direct) for (int q = 0; q < 4; q++) if (!ubo_float(0, vs->rf.uv_aff[locn][q], &sc[q])) return 0;
    NSUInteger W = g_pass.cw, H = g_pass.ch;   // canvas units, as the viewport (internal resolution)
    if (S.has_vp && !(S.vp[0][0] == 0 && S.vp[0][1] == 0 && S.vp[0][2] == (float)W && S.vp[0][3] == (float)H)) return 0;
    if (R.has_sc && !(R.sc.x <= 0 && R.sc.y <= 0 && R.sc.x + R.sc.w >= (int)W && R.sc.y + R.sc.h >= (int)H)) return 0;
    float P[64][4], Q[64][4]; int n = dw ? dw->count : di->count;
    if (attr_read(vs->rf.pos_attr, dw, di, P) || attr_read(direct ? vs->rf.uv_attr[locn] : vs->rf.uv_aff_attr[locn], dw, di, Q)) return 0;
    for (int k = 0; k < n; k++) { float w = vs->rf.pos_w1 ? 1.0f : P[k][3];
        float u = direct ? Q[k][0] : fmaf(Q[k][0], sc[0], sc[1]), v = direct ? Q[k][1] : fmaf(Q[k][1], sc[2], sc[3]);   // The same fma as the shader
        if (w != 1.0f || u != (P[k][0] + 1.0f) * 0.5f || v != (1.0f - P[k][1]) * 0.5f) { PD("F %llu uv proof: vertex %d position %g,%g uv %g,%g (scale / offset %g,%g,%g,%g)", g_stat_pass, k, P[k][0], P[k][1], u, v, sc[0], sc[1], sc[2], sc[3]); return 0; } }
    return 1;
}
// 10-30 屏幕坐标证明（遍内自采样改片上读取 fb_tile_try、跨遍合并 fz_p2_draw 共用）：插值量 locn 在每个像素中心都正好是本像素的纹素中心。
//   离线已证（dmsh_build scr_uv_locns）：顶点 main0 / main0_z 顶层写 .x = (P.x + P.w) / 2、.y = (P.w - P.y) / 2、.w = P.w；片元按 .xy / .w 采样（dmsh_fetch proj）。
//   这里核运行时的另一半：视口正好覆盖整个目标（同 uv_proof 的映射约定）；没走几何 / 曲面阶段、不写图层（只证了 main0 / main0_z）；宽屏外推参数为零（外推块会改 P.x）。
//   push_late：外推参数此刻还没算（fb_tile_try 在 draw_widen 之前判）——不在这里拒带外推块的程序，改由 draw() 在 draw_widen 之后核：走了 ⑤ 的笔外推参数非零就不外推这一笔
//   （fb_tile_unpush）。11-02 塞尔达：⑤ 被「宽屏 + 带外推块」一刀切拒了 430 次 / 帧，这些笔算出的外推参数 405/405 全是 0
//   att（fb_tile_try 传本笔读的附件，跨遍合并传 NULL）：满屏加宽了它的存储（画布比游戏尺寸大），而这一笔的视口仍是游戏尺寸、原点在左上角——
//   同样是「视口覆盖游戏画的那块」，屏幕坐标与存储纹素一一对应，也算成立（11-12 Mac 1920×1350 满屏局：画布 1600×1125、视口 1600×900，原先一律拒，⑤ 为 0）。
//   这一笔片上读的是本像素瓦片，像素对不对由 DM_NVN_FB_TILE_CHECK 双画逐字节比核
static uint64_t g_fb_l5wd;   // ⑤ 里靠「满屏加宽、视口 = 游戏尺寸」放行的次数（fb_report）
// ndc（#1152）：片元自己把插值量 locn 换成 uv（fma(x / w, 0.5, 0.5)、fma(y / w, -0.5, 0.5)）——插值量要正好是 gl_Position（顶点 scr_pos），算出的就是本像素屏幕坐标；其余前提相同
// A vertex branch that collapses an entire instance to one point cannot
// contribute filled triangles. Require *every* input controlling the return
// to advance per instance. Bindings may differ on the very next draw.
static int instance_uv_ok(NvShader *vs, int locn, int prim) {
    if (!vs || (unsigned)locn >= 32 || !(vs->scr_instance_uv >> locn & 1) || !vs->scr_instance_attrs ||
        (prim != NVN_DRAW_PRIMITIVE_TRIANGLES && prim != NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP) ||
        S.poly.mode != NVN_POLYGON_MODE_FILL || g_wd > 0 || S.rast_discard) return 0;
    for (uint32_t mask = vs->scr_instance_attrs; mask; mask &= mask - 1) {
        unsigned a = __builtin_ctz(mask);
        if (a >= 16 || (int)a >= S.nattr || !S.attr[a].fmt) return 0;
        int st = S.attr[a].stream;
        if (st >= 16 || st >= S.nstream || !S.stream[st].divisor || !S.stream[st].stride) return 0;
    }
    return 1;
}
static int scr_proof_size(NvProg *pr, NvShader *vs, int locn, int ndc, int push_late, const tex_t *att, NSUInteger W, NSUInteger H, int prim) {
    if (!vs || (unsigned)locn >= 32) return 0;
    if (!((ndc ? vs->rf.scr_pos : vs->rf.scr_uv) >> locn & 1) && (ndc || !instance_uv_ok(vs, locn, prim))) return 0;
    for (int st = 2; st < 6; st++) if (pr->sh[st]) return 0;
    if (vs->layer_out || (!push_late && g_wd > 0 && vs->push)) return 0;
    if (!vp_y_upper_left()) return 0;   // y 约定只在左上角原点、视口不 swizzle 时成立（画面线审 10-30）
    if (!W || !H || !S.has_vp || S.vp[0][0] != 0 || S.vp[0][1] != 0) return 0;
    if (S.vp[0][2] == (float)W && S.vp[0][3] == (float)H) return 1;
    if (att && g_wd > 0 && rs_xy_one(g_pass.rs) && S.vp[0][2] == (float)MAX(att->d.width, 1u) && S.vp[0][3] == (float)MAX(att->d.height, 1u)
        && (att->d.width < W || att->d.height < H)) { g_fb_l5wd++; return 1; }
    return 0;
}
static int scr_proof(NvProg *pr, NvShader *vs, int locn, int ndc, int push_late, const tex_t *att) {
    return scr_proof_size(pr, vs, locn, ndc, push_late, att, g_pass.cw, g_pass.ch, -1);
}
// 开遍前 g_pass 仍是上一遍。此时只用待挂的目标，调用方还会核对所有附件
// 同尺寸、读写的是起始级，且未加宽。已经开遍的仍以实际画布为准。
static int fb_scr_proof(NvProg *pr, NvShader *vs, int locn, int ndc, const tex_t *att, int pre, int prim) {
    if (!pre) return scr_proof_size(pr, vs, locn, ndc, 1, att, g_pass.cw, g_pass.ch, prim);
    return att && scr_proof_size(pr, vs, locn, ndc, 1, NULL, att->d.width, att->d.height, prim);
}
// One draw of the later pass: verify and produce the specialization. Returns 0 = cannot be proven (the caller ends the merged render pass and reopens with the original targets)
static int swz_ident_for(MTLPixelFormat f, MTLTextureSwizzleChannels s);   // 下面 fb_tile_try 前定义
// 片元取重心坐标只用在实心三角形上。没有这项能力，仍从快照或另一遍采样。
static int fb_gradient_ok(int prim) {
    return g_barycentric && (prim == NVN_DRAW_PRIMITIVE_TRIANGLES || prim == NVN_DRAW_PRIMITIVE_TRIANGLE_STRIP) &&
           S.poly.mode == NVN_POLYGON_MODE_FILL && !S.rast_discard;
}
static int fz_p2_draw(NvProg *pr, const p_draw *dw, const p_draw_idx *di, uint8_t lmap[8], __strong id<MTLFunction> *fn) {
    NvShader *vs = pr->sh[0], *fs = pr->sh[1]; *fn = nil;
    if (!vs || !fs) { PD("F %llu not provable: no vertex / fragment shader", g_stat_pass); return 0; }
    if (!g_fz.rt2.depth && R.rt.depth && (S.ds.dt || S.ds.dw || S.ds.st)) { PD("F %llu not provable: depth comes from the previous pass and this draw has depth / stencil testing on", g_stat_pass); return 0; }
    int fx[32]; for (int i = 0; i < 32; i++) fx[i] = -1; uint8_t fbmask = 0;
    for (int st = 0; st < 5; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh || sh->stage >= 6) continue;
        for (int i = 0; i < sh->rf.nb; i++) { const nvn_rbind *b = &sh->rf.b[i]; uint64_t h;
            if (b->kind == NVN_RB_IMG) h = b->reg < 32 ? S.img[sh->stage][b->reg] : 0; else if (b->kind == NVN_RB_TEX || b->kind == NVN_RB_TBUF) h = tex_slot_h(S.tex[sh->stage], S.img[sh->stage], b->reg); else continue;
            uint64_t ser = h ? h_ser(h) : 0; if (!ser) continue;
            int j = -1; for (int m = 0; m < g_fz.n1; m++) if (R.rt.color[m] && R.rt.color[m]->serial == ser) { j = m; break; }
            if (j < 0) continue;   // What is sampled is not an attachment of the earlier pass
            if (sh != fs || b->kind != NVN_RB_TEX) { PD("F %llu not provable: a non-fragment stage or a non-texture slot reads the previous pass's attachment", g_stat_pass); return 0; }
            if (fs->rf.fc_mixed[b->reg >> 6] >> (b->reg & 63) & 1) { PD("F %llu not provable: slot %d has mixed use", g_stat_pass, b->reg); return 0; }
            uint64_t s_; int lv, sl; rt_sub(&R.rt, j, &s_, &lv, &sl);
            if (lv || sl || MAX(R.rt.color[j]->d.width, 1u) != g_pass.cw || MAX(R.rt.color[j]->d.height, 1u) != g_pass.ch) { PD("F %llu not provable: the attachment is not level 0 layer 0, or its size differs", g_stat_pass); return 0; }
            {   // The sampled view must also be exactly the attachment itself (previously only the attachment being level 0 layer 0 was checked, not the view bound by the shader -- when the same texture is sampled through a view of level k / layer k / a changed format,
                // the proof would still hold, the sampling would be changed to read on-tile level 0 / the original format, and the picture would be wrong). The view's starting level / layer must be 0 and its format must equal the attachment's actual format, otherwise do not merge
                int tid_ = (int)(h & 0xfffff); void *tv_ = NULL; if (tid_) tex_fast_rid(tid_, &tv_); __unsafe_unretained id<MTLTexture> tv = (__bridge id<MTLTexture>)tv_;
                uint32_t apf_ = tv.parentTexture ? (uint32_t)tv.parentTexture.pixelFormat : (uint32_t)tv.pixelFormat; uint8_t swz_[4];
                if (R.rt.has_cview[j] && R.rt.cview[j].set_format && !(nvn_fmt_to_mtl(R.rt.cview[j].format, &apf_, swz_) && apf_)) apf_ = 0;   // The attachment is attached through a format-changing view: take that format; if unrecognized, do not merge
                MTLPixelFormat apf = (MTLPixelFormat)apf_; MTLTextureSwizzleChannels tsw = tv.swizzle;   // a read of the tile takes no channel mapping either (alpha 1 of an RGBX attachment, tex_by_id)
                int tsw_id = swz_ident_for(apf, tsw);   // 恒等，或只在格式缺的分量上补 0 / 0 / 1（同 fb_tile_try，见 swz_ident_for）
                if (!tv || (tv.parentTexture && (tv.parentRelativeLevel || tv.parentRelativeSlice)) || tv.pixelFormat != apf || !tsw_id) {
                    static int lg; if (lg++ < 8) LOG("[nvn-mtl] on-chip read merge: slot %d sampled view (base level %lu layer %lu format %lu%s) does not match the attachment (level 0 layer 0 format %lu); not merged (frame %llu pass %llu)", b->reg,
                        tv && tv.parentTexture ? (unsigned long)tv.parentRelativeLevel : 0ul, tv && tv.parentTexture ? (unsigned long)tv.parentRelativeSlice : 0ul, (unsigned long)tv.pixelFormat, tsw_id ? "" : ", swizzled", (unsigned long)apf,
                        (unsigned long long)atomic_load(&g_cur_frame), g_stat_pass);
                    PD("F %llu not provable: slot %d sampled view is not the attachment itself (level / layer / format / channel mapping differ)", g_stat_pass, b->reg); return 0; } }
            int any = 0;
            for (int c = 0; c < fs->rf.nfc; c++) if (fs->rf.fc_reg[c] == b->reg) {
                if ((fs->rf.fc_proj >> c & 1) ? !scr_proof(pr, vs, fs->rf.fc_locn[c], fs->rf.fc_ndc >> c & 1, 0, NULL) : !uv_proof(vs, fs->rf.fc_locn[c], dw, di)) { PD("F %llu not provable: slot %d sample coordinate is not this pixel (interpolated output %d)", g_stat_pass, b->reg, fs->rf.fc_locn[c]); return 0; }
                fx[c] = j; fbmask |= (uint8_t)(1u << j); any = 1; }
            if (!any) { PD("F %llu not provable: slot %d sample is not in the rewritable table", g_stat_pass, b->reg); return 0; } } }
    memset(lmap, 0xff, 8);
    for (int c = 0; c < 8; c++) if (fs->rf.color_mask >> c & 1) { if (g_fz.p2map[c] < 0) { PD("F %llu not provable: output color %d has no matching attachment", g_stat_pass, c); return 0; } lmap[g_fz.p2map[c]] = (uint8_t)c; }
    int ident = !fbmask; for (int c = 0; c < 8; c++) if ((fs->rf.color_mask >> c & 1) && g_fz.p2map[c] != c) ident = 0;
    if (ident) { for (int q = 0; q < 8; q++) if (lmap[q] != 0xff) g_fz.wrote[q] = 1; if (fz_check_on()) fz_snap_take(dw, di); return 1; }   // Does not read the tile and the output is not shifted: use the original version (the write mask still follows the mapping)
    if (!fs->rf.nfo) { bf_want_note(fs->key); PD("F %llu not provable: no readable-tile version (outputs would need moving)", g_stat_pass); return 0; }
    if (bf_uses_gradients(fs, fx) && !fb_gradient_ok(dw ? dw->prim : di ? di->prim : -1)) return 0;
    *fn = bf_fn(fs, fx, fbmask, lmap);
    if (!*fn) return 0;
    memset(&g_fz_desc, 0, sizeof g_fz_desc); g_fz_desc.kind = 1; g_fz_desc.fbmask = fbmask; for (int i = 0; i < 32; i++) g_fz_desc.fx[i] = (int8_t)fx[i];
    for (int q = 0; q < 8; q++) if (lmap[q] != 0xff) g_fz.wrote[q] = 1;
    if (fz_check_on()) fz_snap_take(dw, di);
    g_fz_draws++; return 1;
}
// Diagnostic DM_NVN_KEYDUMP=<fragment shader key prefix>[:<count, default 6>[:<frame interval>]]: watch only this class of draws (for real devices; no frame number to guess). The first N matching draws force PASSDUMP's per-binding lines on (K / B / d:
// textures with format / view / channel swizzle, samplers with LOD clamps), plus [kd] lines: vertex attribute formats, each vertex stream (first 4 vertices of per-vertex streams, all instances of per-instance streams) and every value of each uniform buffer of both stages.
// Run the same switch once on the Mac and once on the device and compare item by item to see which input differs on the device (Super Mario 3D World + Bowser's Fury's magenta squares in 1-1: particle 5e4de7561c670fee, iPhone only, not reproducible on the Mac)
static void kd_floats(const char *what, int reg, uint64_t addr, uint64_t size, uint64_t cap) {
    void *mb; uint64_t mo; const uint8_t *base;
    if (!addr || !size) { fprintf(stderr, "[kd]   %s r%d unbound\n", what, reg); return; }
    if (!nvn_be_addr(addr, 1, &mb, &mo) || !(base = [(__bridge id<MTLBuffer>)mb contents])) { fprintf(stderr, "[kd]   %s r%d addr=%#llx not in a memory pool\n", what, reg, (unsigned long long)addr); return; }
    uint64_t n = MIN(size, cap) / 4; const float *v = (const float *)(base + mo);
    fprintf(stderr, "[kd]   %s r%d addr=%#llx size=%llu%s\n", what, reg, (unsigned long long)addr, (unsigned long long)size, pend_hits(addr, size) ? " (pending writes in this submission)" : "");
    for (uint64_t i = 0; i < n; i += 16) {
        char line[1024]; size_t o = 0;
        for (uint64_t k = i; k < n && k < i + 16 && o < sizeof line - 24; k++) o += snprintf(line + o, sizeof line - o, " %.6g", v[k]);
        fprintf(stderr, "[kd]     +%#06llx%s\n", (unsigned long long)(i * 4), line);
    }
}
static int kd_draw(NvProg *pr, const p_draw *dw, const p_draw_idx *di) {
    static char key[24]; static int left = -1, every; static uint64_t last = ~0ull;
    if (left < 0) { left = 0; const char *e = getenv("DM_NVN_KEYDUMP");
        if (e && *e) { size_t n = strcspn(e, ":"); if (n > 23) n = 23; memcpy(key, e, n); key[n] = 0; const char *c = strchr(e, ':'); left = c ? atoi(c + 1) : 6; every = c && strchr(c + 1, ':') ? atoi(strchr(c + 1, ':') + 1) : 0;
            MLOG("DM_NVN_KEYDUMP: fragment shader %s, %d draws logged in detail%s ([kd] / [pass] lines)", key, left, every ? ", at most once every that many frames" : ""); } }
    if (left <= 0 || !pr->sh[1] || strncmp(pr->sh[1]->key, key, strlen(key))) return 0;
    uint64_t fr = atomic_load(&g_cur_frame);
    if (every > 0 && last != ~0ull && fr < last + (uint64_t)every) return 0;   // at most once every `every` frames: samples spread over the session, no need to guess the frame of the scene
    last = fr; left--;
    int count = dw ? dw->count : di->count, inst = dw ? dw->instances : di->instances, first = dw ? dw->first : 0, binst = dw ? dw->base_instance : di->base_instance;
    fprintf(stderr, "[kd] F%llu pass %llu vs=%s fs=%s prim %d vertices %d instances %d first %d base_vertex %d base_instance %d target %s\n", (unsigned long long)atomic_load(&g_cur_frame), g_stat_pass,
            pr->sh[0] ? pr->sh[0]->key : "-", pr->sh[1]->key, dw ? dw->prim : di->prim, count, inst, first, di ? di->base_vertex : 0, binst, R.rt.n && R.rt.color[0] ? "yes" : "no");
    for (int i = 0; i < S.nattr && i < 16; i++) fprintf(stderr, "[kd]   attr %d format %#x offset %u stream %u\n", i, (unsigned)S.attr[i].fmt, (unsigned)S.attr[i].offset, (unsigned)S.attr[i].stream);
    for (int s_ = 0; s_ < S.nstream && s_ < 16; s_++) {
        uint32_t st = S.stream[s_].stride, dv = S.stream[s_].divisor;
        fprintf(stderr, "[kd]   stream %d stride %u divisor %u buffer %#llx size %llu\n", s_, st, dv, (unsigned long long)S.vbuf[s_].address, (unsigned long long)S.vbuf[s_].size);
        if (!S.vbuf[s_].address || !st) continue;
        uint64_t from = (uint64_t)(dv ? binst : (di ? di->base_vertex : first)) * st, n = (uint64_t)st * (dv ? (uint64_t)MIN(inst, 8) : 4);
        if (from < S.vbuf[s_].size) kd_floats("stream", s_, S.vbuf[s_].address + from, MIN(n, S.vbuf[s_].size - from), 512);
    }
    for (int stg = 0; stg < 2; stg++) { NvShader *sh = pr->sh[stg]; if (!sh) continue;
        for (int i = 0; i < sh->rf.nb; i++) if (sh->rf.b[i].kind == NVN_RB_CBUF && sh->rf.b[i].reg < 16) {
            const p_bind_buf *u = &S.ubo[stg][sh->rf.b[i].reg]; kd_floats(stg ? "fragment uniform" : "vertex uniform", sh->rf.b[i].reg, u->addr, u->size, 4096); } }
    return 1;
}
// Diagnostic DM_NVN_MAGSCAN=<fragment key>:<scan every N frames, default 30>:<frames per phase, default 600>: on-device self-check for the magenta squares (Super Mario 3D World + Bowser's Fury 1-1, iPhone only, not reproducible on the Mac).
// In a scan frame, as soon as each render pass ends, a compute kernel reads its color attachments (read goes through the same format decode as the game's shader samples) and gathers per 16x16 block: the magenta pixel count (R and B both >= 0.8 of the largest channel, G <= 0.1 of it),
// the non-finite pixel count and each channel's min / max. An attachment with a block holding one single magenta value throughout (exactly what the squares in the iPhone screenshot are, aligned to the 16-pixel grid) or with non-finite values gets a [mag] line (index of the pass within the frame, distance from the pass holding this particle, attachment serial / format / size, block position and value).
// Four phases rotate: phase 0 draws as usual, phase 1 drops every draw of this fragment shader, phases 2 / 3 keep the geometry and replace the fragment output with a constant (grey / bright magenta). Comparing the phases tells whether this draw causes it
// and whether its fragment output (texture reads, value range) matters; the first pass where the magenta blocks show tells which step goes wrong
static char g_ms_key[24]; static int g_ms_every, g_ms_plen, g_ms_init;
static int ms_on(void);
static const char *const k_ms_phase[4] = {"normal", "shader dropped", "shader outputs constant gray", "shader outputs constant bright magenta"};
static int ms_phase_now(void) { return (int)(atomic_load(&g_cur_frame) / (uint64_t)g_ms_plen % 4); }
// Phases 2 / 3: this shader's draws keep their geometry and the fragment stage is replaced by a constant output (grey 0.5 / bright magenta 1500,2,1500). The pipeline cache key carries the replacement function, kept apart from the original pipeline; these pipelines are not recorded in the prewarm list
static id<MTLFunction> ms_fs_override_(NvShader *fs) {
    if (!fs || !ms_on() || strncmp(fs->key, g_ms_key, strlen(g_ms_key))) return nil;
    int ph = ms_phase_now(); if (ph < 2) return nil;
    static id<MTLFunction> fn[2]; static int failed;
    if (!fn[0] && !failed) { NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal;\n"
            "fragment float4 msg() { return float4(0.5, 0.5, 0.5, 1.0); }\nfragment float4 msm() { return float4(1500.0, 2.0, 1500.0, 0.6); }\n" options:nil error:&e];
        fn[0] = [lib newFunctionWithName:@"msg"]; fn[1] = [lib newFunctionWithName:@"msm"];
        if (!fn[0] || !fn[1]) { failed = 1; MLOG("【红】 DM_NVN_MAGSCAN: cannot compile the constant fragment shaders %s", e.localizedDescription.UTF8String); } }
    return failed ? nil : fn[ph - 2];
}
static int ms_on(void) {
    if (!g_ms_init) { g_ms_init = 1; const char *e = getenv("DM_NVN_MAGSCAN");
        if (e && *e) { size_t n = strcspn(e, ":"); if (n > 23) n = 23; memcpy(g_ms_key, e, n); g_ms_key[n] = 0;
            const char *c = strchr(e, ':'); g_ms_every = c ? atoi(c + 1) : 30; c = c ? strchr(c + 1, ':') : NULL; g_ms_plen = c ? atoi(c + 1) : 600;
            if (g_ms_every < 1) g_ms_every = 30; if (g_ms_plen < g_ms_every) g_ms_plen = 600;
            MLOG("DM_NVN_MAGSCAN: fragment shader %s; every %d frames, scans each pass's color attachments for magenta blocks; every %d frames, switches phase (0 normal / 1 drop this shader's draws / 2 it outputs constant gray / 3 it outputs constant bright magenta) ([mag] lines)", g_ms_key, g_ms_every, g_ms_plen); } }
    return g_ms_key[0] != 0;
}
static uint64_t g_ms_ppass = ~0ull, g_ms_pframe = ~0ull, g_ms_drawn, g_ms_dropped;
// returns 1 = this phase drops the draw
static int ms_draw(NvProg *pr) {
    if (!ms_on() || !pr->sh[1] || strncmp(pr->sh[1]->key, g_ms_key, strlen(g_ms_key))) return 0;   // a deferred draw returns before this when recorded and only arrives here when replayed: every draw passes exactly once
    uint64_t f = atomic_load(&g_cur_frame);
    if (f / (uint64_t)g_ms_plen % 4 == 1) { g_ms_dropped++; return 1; }
    g_ms_drawn++; if (g_ms_pframe != f) { g_ms_pframe = f; g_ms_ppass = g_stat_pass; }   // the pass where this particle first draws this frame
    return 0;
}
static const char k_ms_msl[] =
"#include <metal_stdlib>\nusing namespace metal;\n"
"kernel void ms(texture2d<float, access::read> t [[texture(0)]], device uint *o [[buffer(0)]], uint2 g [[thread_position_in_grid]], uint2 tg [[threadgroup_position_in_grid]],\n"
"               uint li [[thread_index_in_threadgroup]], uint si [[simdgroup_index_in_threadgroup]], uint sl [[thread_index_in_simdgroup]]) {\n"
"  threadgroup uint sh[8][8]; bool in = g.x < o[0] && g.y < o[1]; float4 c = in ? t.read(g) : float4(0); float m = max(c.r, max(c.g, c.b));\n"
"  bool bad = in && (isnan(c.r) || isnan(c.g) || isnan(c.b) || isinf(c.r) || isinf(c.g) || isinf(c.b));\n"
"  bool mag = in && !bad && m > 0.0 && c.r >= 0.8 * m && c.b >= 0.8 * m && c.g <= 0.1 * m;\n"
"  uint r = as_type<uint>(max(c.r, 0.0)), gg = as_type<uint>(max(c.g, 0.0)), b = as_type<uint>(max(c.b, 0.0));\n"
"  uint v[8] = {simd_sum(mag ? 1u : 0u), simd_sum(bad ? 1u : 0u), simd_min(in ? r : ~0u), simd_max(in ? r : 0u), simd_min(in ? gg : ~0u), simd_max(in ? gg : 0u), simd_min(in ? b : ~0u), simd_max(in ? b : 0u)};\n"
"  if (sl == 0) for (int k = 0; k < 8; k++) sh[si][k] = v[k];\n"
"  threadgroup_barrier(mem_flags::mem_threadgroup); if (li) return;\n"
"  for (int s = 1; s < 8; s++) { v[0] += sh[s][0]; v[1] += sh[s][1]; for (int k = 2; k < 8; k += 2) { v[k] = min(v[k], sh[s][k]); v[k + 1] = max(v[k + 1], sh[s][k + 1]); } }\n"
"  device uint *q = o + 4 + 4 * (tg.y * o[2] + tg.x); q[0] = v[0] | v[1] << 16 | (v[2] == v[3] && v[4] == v[5] && v[6] == v[7] ? 1u << 31 : 0u); q[1] = v[3]; q[2] = v[5]; q[3] = v[7]; }\n";
#define MS_BUF (16u << 20)
#define MS_MAXE 256
typedef struct { uint64_t pass_idx, ser; int att, pdist, fmt; uint32_t w, h, off; } ms_ent;
typedef struct { __strong id<MTLBuffer> b; uint64_t frame, fence; uint32_t used; int n, busy, full; ms_ent e[MS_MAXE]; } ms_scan;
static ms_scan g_ms_s[2]; static int g_ms_cur = -1;   // which buffer this scan frame writes (-1 = not scanning this frame)
static uint64_t g_ms_curf = ~0ull, g_ms_first;
static __strong id<MTLTexture> g_ms_att[8]; static NSUInteger g_ms_lv[8], g_ms_sl[8]; static uint64_t g_ms_aser[8]; static int g_ms_na; static uint64_t g_ms_apass;
static int g_ms_seq = -1, g_ms_sc, g_ms_hitf, g_ms_maxblk, g_ms_pscan; static uint64_t g_ms_f0, g_ms_f1, g_ms_pmag;   // the phase being tallied (frame / frames per phase) and its totals
static void ms_poll(void) {
    for (int k = 0; k < 2; k++) { ms_scan *s = &g_ms_s[k]; if (!s->busy || g_ms_cur == k || s->fence > g_done) continue;
        int seq = (int)(s->frame / (uint64_t)g_ms_plen);
        if (seq != g_ms_seq) {
            if (g_ms_seq >= 0) MLOG("[mag] phase %d (%s) frames %llu–%llu: scanned %d frames, frames with uniform magenta blocks (a whole 16×16 block of one magenta value) %d, at most %d blocks in one frame; magenta pixels in the attachments of the shader's pass %.1f per frame (%d frames); this shader drawn %llu times, dropped %llu times so far",
                                    g_ms_seq % 4, k_ms_phase[g_ms_seq % 4], (unsigned long long)g_ms_f0, (unsigned long long)g_ms_f1, g_ms_sc, g_ms_hitf, g_ms_maxblk, g_ms_pscan ? (double)g_ms_pmag / g_ms_pscan : 0.0, g_ms_pscan,
                                    (unsigned long long)g_ms_drawn, (unsigned long long)g_ms_dropped);
            g_ms_seq = seq; g_ms_sc = g_ms_hitf = g_ms_maxblk = g_ms_pscan = 0; g_ms_pmag = 0; g_ms_f0 = s->frame; }
        g_ms_sc++; g_ms_f1 = s->frame; int fblk = 0, pseen = 0;
        for (int i = 0; i < s->n; i++) { const ms_ent *e = &s->e[i]; const uint32_t *o = (const uint32_t *)((const uint8_t *)s->b.contents + e->off);
            uint32_t tw = (e->w + 15) / 16, th = (e->h + 15) / 16; uint64_t bad = 0, mag = 0; int ublk = 0, mblk = 0, nl = 0; char line[1400]; size_t lo = 0;
            for (uint32_t t = 0; t < tw * th; t++) { const uint32_t *q = o + 4 + 4 * t; uint32_t nmag = q[0] & 0xffff, nbad = q[0] >> 16 & 0x7fff; bad += nbad; mag += nmag;
                uint32_t npx = MIN(16u, e->w - t % tw * 16) * MIN(16u, e->h - t / tw * 16);
                int uni = q[0] >> 31;   // the whole block holds one value
                int allm = nmag == npx;
                if (allm) mblk++; if (allm && uni && npx >= 64) ublk++;
                if (((allm && uni && npx >= 64) || nbad) && nl < 8 && lo < sizeof line - 120) { float r, g, b; memcpy(&r, &q[1], 4); memcpy(&g, &q[2], 4); memcpy(&b, &q[3], 4); nl++;
                    lo += snprintf(line + lo, sizeof line - lo, " [%u,%u%s max %g %g %g non-finite %u]", t % tw * 16, t / tw * 16, uni ? " uniform" : "", r, g, b, nbad); } }
            fblk += ublk; if (e->pdist == 0 && e->att == 0) { g_ms_pmag += mag; pseen = 1; }
            if (ublk || bad) MLOG("[mag] F%llu phase %llu pass %llu (shader's pass %+d) attachment %d ser=%llu format %d %ux%u: uniform magenta blocks %d (all-magenta blocks %d), non-finite pixels %llu%s", (unsigned long long)s->frame, (unsigned long long)(s->frame / (uint64_t)g_ms_plen % 4),
                                  (unsigned long long)e->pass_idx, e->pdist, e->att, (unsigned long long)e->ser, e->fmt, e->w, e->h, ublk, mblk, (unsigned long long)bad, line);
        }
        if (fblk) g_ms_hitf++; if (fblk > g_ms_maxblk) g_ms_maxblk = fblk; g_ms_pscan += pseen;
        if (s->full) MLOG("[mag] F%llu scan buffer full; the remaining passes of this frame were not scanned", (unsigned long long)s->frame);
        s->busy = 0; s->n = 0; s->used = 0; s->full = 0; }
}
void ms_note(MTL4RenderPassDescriptor *pd, NSUInteger nc) {
    g_ms_na = 0; if (!ms_on()) return;
    uint64_t f = atomic_load(&g_cur_frame);
    if (f != g_ms_curf) {   // a new frame: the previous scan frame's counts are processed once its submission completes
        g_ms_curf = f; g_ms_first = g_stat_pass + 1; if (g_ms_cur >= 0) g_ms_cur = -1;
        if (f % (uint64_t)g_ms_every == 0) { for (int k = 0; k < 2; k++) if (!g_ms_s[k].busy) { g_ms_cur = k; break; }
            if (g_ms_cur >= 0) { ms_scan *s = &g_ms_s[g_ms_cur];
                if (!s->b) { s->b = [g_dev newBufferWithLength:MS_BUF options:MTLResourceStorageModeShared]; if (!s->b) { g_ms_cur = -1; return; } res_add(s->b); }
                s->busy = 1; s->frame = f; s->n = 0; s->used = 0; s->full = 0; s->fence = 0; } } }
    ms_poll();
    if (g_ms_cur < 0) return;
    g_ms_apass = g_stat_pass + 1;
    for (NSUInteger i = 0; i < nc && i < 8; i++) { id<MTLTexture> t = pd.colorAttachments[i].texture; if (!t) continue;
        g_ms_att[g_ms_na] = t; g_ms_lv[g_ms_na] = pd.colorAttachments[i].level; g_ms_sl[g_ms_na] = pd.colorAttachments[i].slice; g_ms_aser[g_ms_na] = R.rt.color[i] ? R.rt.color[i]->serial : 0; g_ms_na++; }
}
void ms_after(void) {
    if (!g_ms_na) return;
    int na = g_ms_na; g_ms_na = 0;
    if (g_ms_cur < 0 || g_stat_pass != g_ms_apass) { for (int i = 0; i < na; i++) g_ms_att[i] = nil; return; }
    static int failed; static id<MTLComputePipelineState> ps; static id at; static int logged_att;
    if (failed) return;
    if (!ps) { NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:@(k_ms_msl) options:nil error:&e]; id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"ms"] : nil;
        ps = fn ? [g_dev newComputePipelineStateWithFunction:fn error:&e] : nil;
        at = rec_table(tab_new(1, 1, 0, &e));
        if (!ps || !at) { failed = 1; MLOG("【红】 DM_NVN_MAGSCAN: cannot create the compute pipeline %s", e.localizedDescription.UTF8String); return; } }
    ms_scan *s = &g_ms_s[g_ms_cur]; int pdist = g_ms_pframe == s->frame && g_ms_ppass != ~0ull ? (int)((int64_t)g_stat_pass - (int64_t)g_ms_ppass) : 9999;
    for (int i = 0; i < na; i++) { id<MTLTexture> t = g_ms_att[i]; g_ms_att[i] = nil;
        MTLPixelFormat pf = t.pixelFormat;
        int ok = pf == MTLPixelFormatRGBA8Unorm || pf == MTLPixelFormatRGBA8Unorm_sRGB || pf == MTLPixelFormatBGRA8Unorm || pf == MTLPixelFormatBGRA8Unorm_sRGB || pf == MTLPixelFormatRGB10A2Unorm
              || pf == MTLPixelFormatRG11B10Float || pf == MTLPixelFormatRGBA16Float || pf == MTLPixelFormatRGBA16Unorm || pf == MTLPixelFormatRGBA32Float;
        if (!ok || !(t.usage & MTLTextureUsageShaderRead) || t.sampleCount > 1 || (t.width >> g_ms_lv[i]) < 64 || t.storageMode == MTLStorageModeMemoryless || (t.textureType != MTLTextureType2D && t.textureType != MTLTextureType2DArray)) continue;
        if (pdist == 0 && !logged_att++) MLOG("[mag] attachment %d of the shader's pass: ser=%llu format %lu %lux%lu level %lu layer %lu storage %lu usage %#lx compression type %ld allowGPUOptimizedContents %d", i, (unsigned long long)g_ms_aser[i], (unsigned long)pf,
                                             (unsigned long)t.width, (unsigned long)t.height, (unsigned long)g_ms_lv[i], (unsigned long)g_ms_sl[i], (unsigned long)t.storageMode, (unsigned long)t.usage, (long)t.compressionType, (int)t.allowGPUOptimizedContents);
        uint32_t w = (uint32_t)MAX(t.width >> g_ms_lv[i], 1ul), h = (uint32_t)MAX(t.height >> g_ms_lv[i], 1ul), tw = (w + 15) / 16, th = (h + 15) / 16, need = 16 + tw * th * 16;
        if (s->n >= MS_MAXE || s->used + need > MS_BUF) { s->full = 1; continue; }
        id<MTLTexture> v = t;
        if (t.textureType != MTLTextureType2D || g_ms_lv[i] || g_ms_sl[i]) v = mtl_view(t, pf, MTLTextureType2D, NSMakeRange(g_ms_lv[i], 1), NSMakeRange(g_ms_sl[i], 1));
        if (!v) continue;
        uint32_t *o = (uint32_t *)((uint8_t *)s->b.contents + s->used); o[0] = w; o[1] = h; o[2] = tw; o[3] = 0;
        ms_ent *e = &s->e[s->n++]; e->pass_idx = g_stat_pass - g_ms_first; e->ser = g_ms_aser[i]; e->att = i; e->pdist = pdist; e->fmt = (int)pf; e->w = w; e->h = h; e->off = s->used; s->used += need;
        if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
        id<MTL4ComputeCommandEncoder> ce = (id<MTL4ComputeCommandEncoder>)enc_c_begin(NULL); enc_c_table(ce, at);
        tab_tex(at, v, 0); tab_buf(at, s->b, e->off, 0);
        enc_c_pso(ce, ps); enc_c_dispatch(ce, MTLSizeMake(tw, th, 1), MTLSizeMake(16, 16, 1)); enc_c_end(ce);
        args_dirty_all(); s->fence = g_fence + 1;
        if (v != t) defer_obj_unref(v);
    }
}
// Same-pass feedback sampling: a texture view this draw's fragment stage samples is exactly the level and layer of a color attachment of the current render pass (Super Mario 3D World + Bowser's Fury:
// 66a71a3081b91b9a writes the tone-mapped 1920x1080 RGB10A2 image as an attachment while sampling it as a texture). On the Switch (Maxwell, immediate-mode) the read returns the content from before this draw;
// on Metal, writing and sampling the same attachment within one render pass is undefined: the Mac happens to read correctly, while the iPhone (A20 Pro) now and then reads whole 16x16 blocks as (1,0,1) and FXAA carries them into the picture - the magenta squares in 1-1
// (measured with DM_NVN_MAGSCAN: the squares first appear on this attachment, and still appear with the particle dropped).
// The fix: before this draw opens its render pass, end the current render pass (the attachment lands in memory), copy that level and layer into a snapshot texture in the replay stream, make this draw sample the snapshot; later draws reopen the render pass as usual (loading the attachment).
// A 2D / 2D array view of any number of levels and layers is copied whole (see ④); a 3D view, a view of a view, and multisample views are reported once and left as they are.
// Shaders the game profile's feedback_snap lists (see fb_want) skip ② and always take the copy: they were profiled as reading their own tile on a real device
// Which draws get it (S2Arm 10-27, Super Mario Odyssey: 5345f3231650f0b7 samples the 1280x720 scene target it draws into, once a frame, and its bloom ba12a528caca7398 samples a view of
// levels 0-1 while drawing level 1; on the iPhone the moon's glow flared for one frame now and then and magenta squares showed — the third game of this kind): every draw, all games.
// A hit is handled by the cheapest step that gives the Switch's result (the content from before this draw), stepping up only when needed:
//   ① the view holds levels below the one being drawn: narrow the view to them (no copy, the pass stays open)
//   ② this draw does not write the sampled slot, and the open pass has not changed it: read memory as it is
//   ③ this draw does not write the sampled slot, but the pass changed it: end the pass before sampling, so the slot lands in memory; no copy
//   ⑤ a proven same-pixel read can use the on-chip variant, keeping the pass open (fb_tile_try below)
//   ④ this draw writes the slot it samples and cannot use ⑤: copy the whole sampled view into a same-shaped snapshot and sample that.
//      Ending the preceding pass alone does not isolate the read: this draw would still sample and write the same resource in its new pass (#296).
// A view only counts as feedback when it holds the level AND the layer being drawn; one that does not is skipped silently (the slot is attached, not sampled)
// Shaders listed in the game profile's feedback_snap (key prefixes, space-separated) or DM_NVN_FB_SNAP=all / <keys,...> go straight to ④ (after ①); DM_NVN_FB_SNAP=0 turns the check off.
// DM_NVN_FB_SELFREAD=1 restores the old unisolated self-read for diagnosis; the default (=0) uses ④ when ⑤ cannot handle the read.
// fb_report logs the hits of each step every 300 frames
static char g_fb_keys[16][20]; static int g_fb_nk = -1, g_fb_all, g_fb_off, g_fb_selfread = -1;
static int fb_want(const char *key) {   // 1 = copy on every hit (listed); 0 = automatic (copy only when needed, see above)
    if (g_fb_nk < 0) { g_fb_nk = 0; const char *e = getenv("DM_NVN_FB_SNAP"), *src = e && *e ? e : DM_GAME_FEEDBACK_SNAP;
        if (!strcmp(src, "0")) { g_fb_off = 1; MLOG("same-pass feedback sampling snapshot: off (DM_NVN_FB_SNAP=0)"); }
        if (!strcmp(src, "all")) g_fb_all = 1;
        else if (strcmp(src, "0")) for (const char *q = src; *q && g_fb_nk < 16;) { size_t n = strcspn(q, ", "); if (n) { if (n > 16) n = 16; memcpy(g_fb_keys[g_fb_nk], q, n); g_fb_keys[g_fb_nk++][n] = 0; } q += n; q += strspn(q, ", "); }
        if (g_fb_all || g_fb_nk) MLOG("same-pass feedback sampling snapshot: %s%s", g_fb_all ? "all fragment shaders" : src, e && *e ? " (DM_NVN_FB_SNAP)" : " (profile key feedback_snap)"); }
    if (g_fb_selfread < 0) { const char *e = getenv("DM_NVN_FB_SELFREAD"); g_fb_selfread = e && !strcmp(e, "1");
        if (g_fb_selfread) MLOG("same-pass feedback sampling: unisolated self-read enabled for diagnosis (DM_NVN_FB_SELFREAD=1)"); }
    if (g_fb_all) return 1;
    for (int i = 0; i < g_fb_nk; i++) if (!strncmp(key, g_fb_keys[i], strlen(g_fb_keys[i]))) return 1;
    return 0;
}
// The one level a draw's sampler lets it read through texture slot reg (combined handle's sampler sid), counted from the view's base, or -1 (upstream reference implementation, MIT,
//   56e4577b). Only a combined handle's sampler (the shader's SAMPT binding of the same slot) is known here: with a mip filter, a minimum and a maximum LOD that are the same whole
//   number pin every fetch to that level, whatever LOD the shader asks for
static int fb_pinned_level(const NvShader *fs, unsigned reg, int sid) {
    int combined = 0; for (int j = 0; j < fs->rf.nb && !combined; j++) combined = fs->rf.b[j].kind == NVN_RB_SAMPT && fs->rf.b[j].reg == reg;
    if (!combined || sid <= 0) return -1;
    rmu_lock(); int ok = sid < g_nsreg && g_sreg_ok[sid]; samp_par sp = ok ? g_sreg[sid] : (samp_par){0}; rmu_unlock();
    if (!ok || sp.minf < 2 || sp.lod_min != sp.lod_max || sp.lod_min < 0 || sp.lod_min > 15 || sp.lod_min != floorf(sp.lod_min)) return -1;   // minf 0, 1: no mip filter, the base level
    return (int)sp.lod_min;
}
static uint64_t g_fb_pin;   // ⓪ pinned-level views (fb_prepare)
static uint64_t g_fb_l1, g_fb_l1b, g_fb_l2, g_fb_l3;   // hits per layer ① narrowed view ② read memory as it was ③ pass ended first (④ = g_fb_count, a snapshot); see fb_prepare
static id<MTLTexture> fb_narrow_view(id<MTLTexture> base, id<MTLTexture> t, MTLTextureType vt, NSUInteger tl, NSUInteger n, NSUInteger slice, NSUInteger nsl) {   // levels tl..tl+n-1, slices slice..slice+nsl-1 (0 = t's) of base as type vt, t's format / swizzle; eight kept (the view holds base, so the key stays valid)
    static __strong id<MTLTexture> pool[8]; static __unsafe_unretained id<MTLTexture> pbase[8]; static NSUInteger pkey[8][4]; static MTLPixelFormat ppf[8]; static MTLTextureSwizzleChannels psw[8]; static int next;
    MTLTextureSwizzleChannels sw = t.swizzle; MTLPixelFormat pf = t.pixelFormat; MTLTextureType tt = vt; NSUInteger ns = nsl ? nsl : t.textureType == MTLTextureType2DArray ? t.arrayLength : 1;
    for (int i = 0; i < 8; i++) if (pool[i] && pbase[i] == base && pkey[i][0] == tl && pkey[i][1] == n && pkey[i][2] == slice && pkey[i][3] == (ns << 4 | tt) && ppf[i] == pf && !memcmp(&psw[i], &sw, sizeof sw)) return pool[i];
    id<MTLTexture> v = mtl_view_sw(base, pf, tt, NSMakeRange(tl, n), NSMakeRange(slice, ns), sw); if (!v) return nil;
    if (pool[next]) defer_obj_unref(pool[next]); pool[next] = v; pbase[next] = base; pkey[next][0] = tl; pkey[next][1] = n; pkey[next][2] = slice; pkey[next][3] = ns << 4 | tt; ppf[next] = pf; psw[next] = sw; next = (next + 1) & 7;
    return v;
}
// A snapshot of the shape a sampled view has: `nl` levels from level tl of the base and `ns` slices (a 2D array / cube base; 1 otherwise). The mip chain is kept because
// the shader's LOD means the same in the snapshot as in the attachment (fb_prepare ④ copies every level and slice into it). One per slot of the draw: distinct sources of one draw
// never share a snapshot, even with the same shape (10-27 #570 follow-up, xy0v0 ae42eb856: two same-format same-size attachments read the second one's copy); kept across draws
// 快照池合计上限（PR #2230 复审）：每槽 4 路、只替换不释放，最坏 16 张整屏快照（1080p RGBA16F 带 mip 一张约 22 MB，合计约 354 MB，原先 4 张约 88 MB）。
//   iPhone 上贴着内存上限跑的款扛不住这一块：所有槽位合计保留的快照按 allocatedSize 记，超过 FB_SNAP_CAP 就从最久没用的放起，直到回到上限以下；
//   本笔绘制已取用的（used_draw = g_draw_seq）不放。fb_report 每 300 帧报保留字节与因上限放掉的张数
enum { FB_SNAP_CAP = 96u << 20 };
static uint64_t g_fbsnap_bytes, g_fbsnap_cap_evict;
static id<MTLTexture> fb_snap_shape(MTLTextureType tt, MTLPixelFormat pf, NSUInteger bw, NSUInteger bh, NSUInteger tl, NSUInteger nl, NSUInteger ns, int slot) {   // tt: the base's type (2D / 2D array); a cube / cube array view is made from the 2D array snapshot by fb_narrow_view, never as a cube base (see tex_desc)
    enum { FB_SNAP_WAYS = 4 };
    static struct { __strong id<MTLTexture> t; uint64_t used, used_draw, bytes; } pool[4][FB_SNAP_WAYS];
    static uint64_t tick;
    NSUInteger w = mip_extent(bw, tl), h = mip_extent(bh, tl), al = tt == MTLTextureType2D ? 1 : ns;
    int lru = 0;
    for (int i = 0; i < FB_SNAP_WAYS; i++) {
        id<MTLTexture> p = pool[slot][i].t;
        if (p && p.textureType == tt && p.pixelFormat == pf && p.width == w && p.height == h && p.mipmapLevelCount == nl && p.arrayLength == al) {
            pool[slot][i].used = ++tick; pool[slot][i].used_draw = g_draw_seq; return p;
        }
        if (pool[slot][i].used < pool[slot][lru].used) lru = i;
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = tt; d.pixelFormat = pf; d.width = w; d.height = h; d.mipmapLevelCount = nl;
    d.arrayLength = al;
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView; d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> t = [g_dev newTextureWithDescriptor:d]; if (!t) return nil; res_add(t);
    if (pool[slot][lru].t) { defer_obj_release(pool[slot][lru].t); g_fbsnap_bytes -= pool[slot][lru].bytes; }
    pool[slot][lru].t = t; pool[slot][lru].used = ++tick; pool[slot][lru].used_draw = g_draw_seq; pool[slot][lru].bytes = (uint64_t)t.allocatedSize;
    g_fbsnap_bytes += pool[slot][lru].bytes;
    while (g_fbsnap_bytes > FB_SNAP_CAP) {   // 合计超上限：放最久没用的（本笔绘制取用的不放）
        int vs = -1, vw = -1;
        for (int s2 = 0; s2 < 4; s2++) for (int w2 = 0; w2 < FB_SNAP_WAYS; w2++)
            if (pool[s2][w2].t && pool[s2][w2].used_draw != g_draw_seq && (vs < 0 || pool[s2][w2].used < pool[vs][vw].used)) { vs = s2; vw = w2; }
        if (vs < 0) break;   // 只剩本笔绘制在用的：这一笔要的就是这么多，下一笔再收
        defer_obj_release(pool[vs][vw].t); pool[vs][vw].t = nil; g_fbsnap_bytes -= pool[vs][vw].bytes; pool[vs][vw].bytes = 0; pool[vs][vw].used = 0; g_fbsnap_cap_evict++;
    }
    return t;
}
// ⑤ 遍内自采样改片上读取（10-30 帧率能耗线；DM_NVN_FB_TILE=0 关）：第 ③ 步结束遍之前先试——这一笔采样本遍已改过的附件 k，且只在本像素读它：
//   就用片元着色器的可读瓦片版（_bf，FX_i = k）直接读瓦片里的颜色，遍不结束。瓦片里正是「这一笔之前」的内容（同 Switch：先前的笔已写进，本笔的写还没落），
//   和第 ③ 步结束遍后重新载入读到的一样，却省了整片写回 + 读入（塞尔达每帧 250 处切遍、附件读写约 10 GB）。
//   证明不成立（槽混用、坐标不是投影本像素、视图不是附件本身、没有 _bf、特化失败……）回到 ③（本笔不写采样槽）或 ④（自写槽快照）。
//   已知差别：同一笔里重叠的片元，后者读到前者刚写的值（Switch 两者都读本笔之前）；DM_NVN_FB_TILE_CHECK 双画比对量它
static uint64_t g_fb_l5, g_fb_l5_unpush, g_fb_l5ld;   // ⑤ 的次数；其中外推参数非零、这一笔不外推的次数（fb_report）
// DM_NVN_FB_TILE_CHECK=1（诊断，同局双画逐字节比对；每帧最多 DM_NVN_FB_TILE_CHECK 次，=1 时每帧 8 次）：命中 ⑤ 的笔先按常规路径（③ / ④）画、
//   结果拷出；附件恢复成这一笔之前的底，再按 ⑤（读瓦片）画同一笔；两份逐字节比。同一帧、同一笔、同一组输入，不依赖两局能否复现。只比单命中的笔
static struct { int pending, forcing, fx[32], n; uint8_t fbmask, lmap[8]; __strong id<MTLFunction> fn; __strong id<MTLTexture> att[8], s0[8]; __strong NSMutableArray *keep; uint64_t ser[8], frame, quota; } g_fbc;
static _Atomic uint64_t g_fbc_same, g_fbc_diff;
static long fbc_limit(void) { static long v = -2; if (v == -2) { const char *e = getenv("DM_NVN_FB_TILE_CHECK"); v = e && atol(e) > 0 ? (atol(e) == 1 ? 8 : atol(e)) : 0; if (v) MLOG("same-pass feedback sampling: on-chip read double render on (DM_NVN_FB_TILE_CHECK, up to %ld draws a frame)", v); } return v; }
static id<MTLTexture> fbc_copy(id<MTLTexture> t) {   // 同形私有纹理，拷 0 级 0 层；进驻留集并持有到提交回调（dbl_keep，draw_top 末尾 dbl_retire）
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:t.width height:t.height mipmapped:NO];
    d.usage = MTLTextureUsageShaderRead; d.storageMode = MTLStorageModePrivate; id<MTLTexture> c = [g_dev newTextureWithDescriptor:d]; if (!c) return nil;
    if (!g_fbc.keep) g_fbc.keep = [NSMutableArray array];
    dbl_keep(g_fbc.keep, c);
    enc_b_copy_texture(blit(), t, 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(t.width, t.height, 1), c, 0, 0, MTLOriginMake(0, 0, 0)); return c;
}
static struct { int on; int fx[32]; uint8_t fbmask, lmap[8]; id<MTLFunction> fn; } g_fbt;   // 本笔的片上读取方案（fb_prepare 定，draw 取管线时用，下一笔清）
static int fb_tile_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_NVN_FB_TILE"); v = !(e && !strcmp(e, "0")); if (!v) MLOG("same-pass feedback sampling: on-chip read off (DM_NVN_FB_TILE=0)"); } return v; }
// 颜色格式的分量数（只认能当附件的常见单 / 双 / 三分量格式；其余按 4，即「缺的分量」为空、只认恒等）
static int pf_ncomp(MTLPixelFormat f) {
    switch ((int)f) {
        case MTLPixelFormatR8Unorm: case MTLPixelFormatR8Unorm_sRGB: case MTLPixelFormatR8Snorm: case MTLPixelFormatR8Uint: case MTLPixelFormatR8Sint:
        case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Snorm: case MTLPixelFormatR16Uint: case MTLPixelFormatR16Sint: case MTLPixelFormatR16Float:
        case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: case MTLPixelFormatR32Float: return 1;
        case MTLPixelFormatRG8Unorm: case MTLPixelFormatRG8Unorm_sRGB: case MTLPixelFormatRG8Snorm: case MTLPixelFormatRG8Uint: case MTLPixelFormatRG8Sint:
        case MTLPixelFormatRG16Unorm: case MTLPixelFormatRG16Snorm: case MTLPixelFormatRG16Uint: case MTLPixelFormatRG16Sint: case MTLPixelFormatRG16Float:
        case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: case MTLPixelFormatRG32Float: return 2;
        case MTLPixelFormatRG11B10Float: case MTLPixelFormatB5G6R5Unorm: return 3;
        default: return 4;
    }
}
// 视图通道顺序按读数等于恒等：格式有的分量必须原样，缺的分量取贴图读的缺省（G / B 为 0、A 为 1）。帧缓冲读取（[[color(n)]] 按 float4 读）缺的分量
//   苹果 GPU 给的正是 0 / 0 / 1（11-02 实测 R32Float / RG32Float / RG11B10Float / R16Float / R8Unorm），所以这样的视图读瓦片与采样逐分量相同。
//   11-02 塞尔达：灯光 / 贴花 7636e1d2542c221a_b、eadbb36f187df11e_b 采样 R32Float 附件 7 的视图通道顺序是 (R, 0, 0, 1)，原先只认严格恒等 → 每帧 80 次结束遍（附件像素 82.6%）
static int swz_ident_for(MTLPixelFormat f, MTLTextureSwizzleChannels s) {
    int n = pf_ncomp(f); const MTLTextureSwizzle c[4] = {s.red, s.green, s.blue, s.alpha}, id[4] = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha};
    for (int i = 0; i < 4; i++) if (c[i] != id[i] && !(i >= n && c[i] == (i == 3 ? MTLTextureSwizzleOne : MTLTextureSwizzleZero))) return 0;
    return 1;
}
// ⑤ 走不成的原因计数（300 帧统计行里列出前几名；#1152 异度之刃 iPhone：每帧 2000–3600 次 ④ 快照、⑤ 0 次，诊断里看不出被哪条前提挡住）
enum { FBR_STATE, FBR_NO_VS, FBR_NO_FO, FBR_MIXED, FBR_NOT_PROJ, FBR_SCR_PROOF, FBR_NO_FC, FBR_SUB, FBR_PRE_SIZE, FBR_CANVAS, FBR_VIEW, FBR_SWIZZLE, FBR_NO_FN, FBR_N };
static const char *const g_fbr_name[FBR_N] = {"pass state", "no vertex shader", "no fragment outputs", "texture also read another way", "not sampled at its own pixel",
    "same pixel not proven", "slot not a tile read", "attachment level / layer not 0", "pass sizes differ (pass not open)", "canvas differs from the pass", "view format differs", "view swizzle", "no tile-read variant"};
static uint64_t g_fbr[FBR_N];
enum { FB4_LISTED, FB4_PRE_BLOCKED, FB4_PRE_REFUSED, FB4_DIRTY_REFUSED, FB4_LOADED_REFUSED, FB4_NOT_LOADED, FB4_N };
static const char *const g_fb4_name[FB4_N] = {"forced by DM_NVN_FB list", "pass not open, deferred replay / merge", "pass not open, refused", "drawn in this pass, refused", "loaded, refused", "pass open, slot not loaded (cleared / don't-care)"};
static uint64_t g_fb4[FB4_N];
static inline int fbr(int r) { g_fbr[r]++; return 0; }
static int fb_tile_try(NvProg *pr, NvShader *fs, int k, int reg, id<MTLTexture> tv, int pre, int prim) {   // pre：遍还没开（开遍前定，调用方让这一槽开遍时载入）
    NvShader *vs = pr->sh[0];
    if (!fb_tile_on() || (pre ? g_enc != nil : !g_enc) || k < 0 || k >= 8) return fbr(FBR_STATE);
    if (!vs) return fbr(FBR_NO_VS);
    if (!fs->rf.nfo) return fbr(FBR_NO_FO);
    if (fs->rf.fc_mixed[reg >> 6] >> (reg & 63) & 1) return fbr(FBR_MIXED);   // 同一张纹理还有别的读法（如读邻像素）：只能结束遍
    int fx[32]; memcpy(fx, g_fbt.on ? g_fbt.fx : (int[32]){[0 ... 31] = -1}, sizeof fx); int any = 0;
    for (int c = 0; c < fs->rf.nfc; c++) if (fs->rf.fc_reg[c] == reg) {
        if (!(fs->rf.fc_proj >> c & 1)) return fbr(FBR_NOT_PROJ);
        if ((fs->primitive_gradients >> c & 1) && !fb_gradient_ok(prim)) return fbr(FBR_STATE);
        if (!fb_scr_proof(pr, vs, fs->rf.fc_locn[c], fs->rf.fc_ndc >> c & 1, R.rt.color[k], pre, prim)) return fbr(FBR_SCR_PROOF);
        fx[c] = k; any = 1; }
    if (!any) return fbr(FBR_NO_FC);
    uint64_t s_; int lv, sl; rt_sub(&R.rt, k, &s_, &lv, &sl);
    if (lv || sl || !R.rt.color[k]) return fbr(FBR_SUB);
    if (pre) {   // 遍的画布还没定：要求本遍每个附件游戏尺寸都与它相同（画布 = 它），且不放宽（放宽会改画布）
        uint32_t w0 = MAX(R.rt.color[k]->d.width, 1u), h0 = MAX(R.rt.color[k]->d.height, 1u);
        if (g_wd > 0) return fbr(FBR_PRE_SIZE);
        for (int i = 0; i < R.rt.n && i < 8; i++) if (R.rt.color[i] &&
            (MAX(R.rt.color[i]->d.width, 1u) != w0 || MAX(R.rt.color[i]->d.height, 1u) != h0 ||
             (R.rt.has_cview[i] && R.rt.cview[i].set_levels && R.rt.cview[i].base_level))) return fbr(FBR_PRE_SIZE);
        if (R.rt.depth && (MAX(R.rt.depth->d.width, 1u) != w0 || MAX(R.rt.depth->d.height, 1u) != h0 ||
            (R.rt.has_dview && R.rt.dview.set_levels && R.rt.dview.base_level))) return fbr(FBR_PRE_SIZE);
    } else {   // 遍已开：附件 k 的画布（canvas 单位：内部分辨率按游戏尺寸、满屏按加宽后的存储，tex_extent_at）要正好是这一遍的画布，同像素由 scr_proof 证。
        //   原先比游戏尺寸 d.width / d.height：满屏加宽了存储、画布跟着变宽 / 变高，永远不等，⑤ 一律被拒（11-12 Duo 一款开放世界游戏：13.3 万次自采样全走快照、累计拷 372 GB、每帧 412 遍）
        id<MTLTexture> at = tex_mtl(R.rt.color[k]); if (!at) return fbr(FBR_CANVAS);
        tex_extent ex = tex_extent_at(R.rt.color[k], at, 0, 0);
        if (MAX(ex.canvas.width, 1u) != g_pass.cw || MAX(ex.canvas.height, 1u) != g_pass.ch) return fbr(FBR_CANVAS); }
    {   // 采样的视图必须就是附件本身（同 fz_p2_draw：起始级 / 层 0、单级、格式同附件实际格式、通道顺序恒等、单采样）
        uint32_t apf_ = tv.parentTexture ? (uint32_t)tv.parentTexture.pixelFormat : (uint32_t)tv.pixelFormat; uint8_t swz_[4];
        if (R.rt.has_cview[k] && R.rt.cview[k].set_format && !(nvn_fmt_to_mtl(R.rt.cview[k].format, &apf_, swz_) && apf_)) return fbr(FBR_VIEW);
        MTLTextureSwizzleChannels tsw = tv.swizzle;
        if (!swz_ident_for(tv.pixelFormat, tsw)) return fbr(FBR_SWIZZLE);   // 恒等，或只在格式缺的分量上补 0 / 0 / 1（见 swz_ident_for）
        if ((tv.parentTexture && (tv.parentRelativeLevel || tv.parentRelativeSlice)) || tv.pixelFormat != (MTLPixelFormat)apf_ || tv.mipmapLevelCount != 1 || tv.sampleCount != 1) return fbr(FBR_VIEW); }
    uint8_t fbmask = (uint8_t)((g_fbt.on ? g_fbt.fbmask : 0) | (1u << k)), lmap[8]; memset(lmap, 0xff, 8);
    for (int c = 0; c < 8; c++) if (fs->rf.color_mask >> c & 1) lmap[c] = (uint8_t)c;   // 输出不搬位置：第 c 个颜色写附件 c
    id<MTLFunction> fn = bf_fn(fs, fx, fbmask, lmap);
    if (!fn) return fbr(FBR_NO_FN);
    if (pre && fbc_limit()) return 0;   // 双画检查要开着的遍：遍未开的这一笔照 ④
    if (fbc_limit() && !g_fbc.forcing) {   // 双画检查：这一笔先按老路（③）画，⑤ 留到 draw_top 里第二遍
        uint64_t fr = atomic_load(&g_cur_frame); if (fr != g_fbc.frame) { g_fbc.frame = fr; g_fbc.quota = 0; }
        if (g_fbc.pending || g_fbt.on || g_fbc.quota >= (uint64_t)fbc_limit()) { g_fbc.pending = 0; return 0; }   // 多命中 / 超额：不比，照老路
        rp_end(); g_fbc.n = 0;
        for (int c = 0; c < R.rt.n && c < 8; c++) if ((fs->rf.color_mask >> c & 1) && R.rt.color[c]) {
            uint64_t s_2; int lv2, sl2; rt_sub(&R.rt, c, &s_2, &lv2, &sl2); id<MTLTexture> at = tex_mtl(R.rt.color[c]);
            if (lv2 || sl2 || !at || at.textureType != MTLTextureType2D || at.sampleCount != 1) { g_fbc.n = 0; return 0; }
            g_fbc.att[g_fbc.n] = at; g_fbc.ser[g_fbc.n] = R.rt.color[c]->serial; g_fbc.s0[g_fbc.n] = fbc_copy(at); if (!g_fbc.s0[g_fbc.n]) { g_fbc.n = 0; return 0; } g_fbc.n++; }
        g_fbc.pending = 1; g_fbc.quota++; memcpy(g_fbc.fx, fx, sizeof fx); g_fbc.fbmask = fbmask; memcpy(g_fbc.lmap, lmap, 8); g_fbc.fn = fn;
        return 0; }   // 调用方照 ③ 走（遍已结束）
    g_fbt.on = 1; memcpy(g_fbt.fx, fx, sizeof fx); g_fbt.fbmask = fbmask; memcpy(g_fbt.lmap, lmap, 8); g_fbt.fn = fn;
    if (++g_fb_l5 == 1) MLOG("same-pass feedback sampling: first on-chip read (frame %llu, shader %s slot %d reads attachment %d from the tile; the pass stays open)", (unsigned long long)atomic_load(&g_cur_frame), fs->key, reg, k);
    return 1;
}
// 双画检查（见 g_fbc）：老路画完的这一笔结果拷出，附件恢复成底，再按 ⑤ 画同一笔，两份逐字节比（GPU 做完后在提交回调里比）
static void draw_top(const p_draw *dw, const p_draw_idx *di) {
    draw(dw, di);
    if (!g_fbc.pending) return;
    g_fbc.pending = 0; rp_end();
    id<MTLTexture> r3[8]; int n = g_fbc.n;
    for (int a = 0; a < n; a++) { r3[a] = fbc_copy(g_fbc.att[a]); if (!r3[a]) return; }
    for (int a = 0; a < n; a++) enc_b_copy_texture(blit(), g_fbc.s0[a], 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(g_fbc.s0[a].width, g_fbc.s0[a].height, 1), g_fbc.att[a], 0, 0, MTLOriginMake(0, 0, 0));
    g_fbc.forcing = 1; draw(dw, di); g_fbc.forcing = 0; rp_end();
    for (int a = 0; a < n; a++) {
        id<MTLTexture> t = g_fbc.att[a], c = r3[a]; NSUInteger W = t.width, H = t.height, bpp = (NSUInteger)(att_bytes(t, 0) / (W * H)); if (!bpp) continue;
        id<MTLBuffer> b1 = [g_dev newBufferWithLength:W * H * bpp options:MTLResourceStorageModeShared], b2 = [g_dev newBufferWithLength:W * H * bpp options:MTLResourceStorageModeShared];
        if (!b1 || !b2) continue;
        dbl_keep(g_fbc.keep, b1); dbl_keep(g_fbc.keep, b2);
        enc_b_copy_texture_buffer(blit(), c, 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(W, H, 1), b1, 0, W * bpp, W * H * bpp);   // 经后端 blit()，不直写 MTL4 类型（mtl4_baseline）
        enc_b_copy_texture_buffer(blit(), t, 0, 0, MTLOriginMake(0, 0, 0), MTLSizeMake(W, H, 1), b2, 0, W * bpp, W * H * bpp);
        unsigned long long ser = g_fbc.ser[a], pass = g_stat_pass, frame = atomic_load(&g_cur_frame); NSUInteger nb = W * H * bpp;
        [g_commit_blocks addObject:^{
            const uint8_t *x = b1.contents, *y = b2.contents; uint64_t dpx = 0, maxd = 0;
            for (NSUInteger k = 0; k < nb; k += bpp) if (memcmp(x + k, y + k, bpp)) { dpx++; for (NSUInteger q = 0; q < bpp; q++) { uint64_t dd = (uint64_t)abs((int)x[k + q] - (int)y[k + q]); if (dd > maxd) maxd = dd; } }
            if (dpx) { atomic_fetch_add(&g_fbc_diff, 1); MLOG("【红】 on-chip read double render: frame %llu pass %llu attachment ser=%llu on-chip vs pass-ended: differing pixels %llu / %lu (max per-byte difference %llu)", frame, pass, ser, (unsigned long long)dpx, (unsigned long)(nb / bpp), (unsigned long long)maxd); }
            else atomic_fetch_add(&g_fbc_same, 1);
            uint64_t tot = atomic_load(&g_fbc_same) + atomic_load(&g_fbc_diff);
            if (tot % 100 == 0) MLOG("on-chip read double render totals: identical %llu, different %llu", (unsigned long long)atomic_load(&g_fbc_same), (unsigned long long)atomic_load(&g_fbc_diff));
        }];
    }
    dbl_retire(g_fbc.keep);   // s0 / r3 / b1 / b2 持有到这次提交的 GPU 做完（排在上面各比对块之后）
    for (int a = 0; a < n; a++) { g_fbc.att[a] = nil; g_fbc.s0[a] = nil; } g_fbc.fn = nil;
}
// After a draw: the color slots it wrote now differ from memory until the pass ends (fb_prepare copies a hit on such a slot); the same write test as udc_note_draw
static void fb_note_draw(NvProg *pr) {
    uint32_t cm = pr && pr->sh[1] ? pr->sh[1]->rf.color_mask : 0;
    if (R.has_rt) for (int i = 0; i < R.rt.n && i < 8; i++) if ((cm >> i & 1) && ((S.chmask.mask >> (4 * i)) & 0xf)) g_fb_dirty[i] = 1;
}
static uint64_t g_dsnap_st_dw, g_dsnap_st_clear, g_dsnap_st_other;   // 深度快照失效原因计数（dw=绘制写深度/模板、clear=清屏、other=其它，fb_report 每 300 帧报）
static void fb_report(uint64_t frame) {   // every 300 frames: hits per layer and what the copies cost
    static uint64_t h0, a0, b0, c0, d0, y0;
    if (g_fb_hits == h0) return;
    static uint64_t e0, f0;
    MLOG("same-pass feedback sampling up to frame %llu: %llu draws sampled their own pass's attachment: ① narrowed view %llu, ② read memory as it was %llu, ③ pass ended first %llu, ④ snapshot %llu (%.1f MB copied), ⑤ read on-chip, pass kept %llu (of them before the pass drew the slot, read as loaded %llu; widen push dropped on %llu; widened canvas, game-size viewport %llu)",
         (unsigned long long)frame, (unsigned long long)(g_fb_hits - h0), (unsigned long long)(g_fb_l1 - a0), (unsigned long long)(g_fb_l2 - b0), (unsigned long long)(g_fb_l3 - c0),
         (unsigned long long)(g_fb_count - d0), (g_fb_bytes - y0) / 1048576.0, (unsigned long long)(g_fb_l5 - e0), (unsigned long long)(g_fb_l5ld - f0), (unsigned long long)g_fb_l5_unpush, (unsigned long long)g_fb_l5wd);
    h0 = g_fb_hits; a0 = g_fb_l1; b0 = g_fb_l2; c0 = g_fb_l3; d0 = g_fb_count; y0 = g_fb_bytes; e0 = g_fb_l5; f0 = g_fb_l5ld;
    {   // ⑤ 被拒的原因（这 300 帧），按次数排前 4
        static uint64_t r0[FBR_N]; uint64_t d[FBR_N], tot = 0; for (int i = 0; i < FBR_N; i++) { d[i] = g_fbr[i] - r0[i]; r0[i] = g_fbr[i]; tot += d[i]; }
        if (tot) { char line[512]; int at = 0;
            for (int n = 0; n < 4; n++) { int m = -1; for (int i = 0; i < FBR_N; i++) if (d[i] && (m < 0 || d[i] > d[m])) m = i; if (m < 0) break;
                at += snprintf(line + at, sizeof line - (size_t)at, "%s%s %llu", n ? ", " : "", g_fbr_name[m], (unsigned long long)d[m]); d[m] = 0; if (at >= (int)sizeof line) break; }
            MLOG("same-pass feedback sampling up to frame %llu: on-chip read refused %llu times: %s", (unsigned long long)frame, (unsigned long long)tot, line); } }
    {   static uint64_t q0[FB4_N]; char line[512]; int at = 0; uint64_t tot = 0;
        for (int i = 0; i < FB4_N; i++) { uint64_t d = g_fb4[i] - q0[i]; q0[i] = g_fb4[i]; tot += d; if (d) at += snprintf(line + at, sizeof line - (size_t)at, "%s%s %llu", at ? ", " : "", g_fb4_name[i], (unsigned long long)d); if (at >= (int)sizeof line) break; }
        if (tot) MLOG("same-pass feedback sampling up to frame %llu: ④ snapshots by case: %s", (unsigned long long)frame, line); }
    {   static uint64_t dd0, dr0, du0, sd0, sc0, so0; uint64_t dd = g_fb_depth - dd0;   // 同遍深度采样：新拷 / 读旧拷 / 读出的值没去处、绑占位 + 失效原因（每 300 帧）
        if (dd || g_fb_depth_reuse != dr0 || g_dsnap_unused != du0)
            MLOG("same-pass depth sampling up to frame %llu: %llu copies, %llu reads of an earlier copy, %llu unused reads given a placeholder (stales: dw %llu, clear %llu, other %llu)",
                 (unsigned long long)frame, (unsigned long long)dd, (unsigned long long)(g_fb_depth_reuse - dr0), (unsigned long long)(g_dsnap_unused - du0),
                 (unsigned long long)(g_dsnap_st_dw - sd0), (unsigned long long)(g_dsnap_st_clear - sc0), (unsigned long long)(g_dsnap_st_other - so0));
        dd0 = g_fb_depth; dr0 = g_fb_depth_reuse; du0 = g_dsnap_unused; sd0 = g_dsnap_st_dw; sc0 = g_dsnap_st_clear; so0 = g_dsnap_st_other; }
    {   static uint64_t ev0; MLOG("same-pass feedback sampling up to frame %llu: snapshot pool keeps %.1f MB (cap %u MB), %llu released at the cap since the last report",
                                  (unsigned long long)frame, g_fbsnap_bytes / 1048576.0, FB_SNAP_CAP >> 20, (unsigned long long)(g_fbsnap_cap_evict - ev0)); ev0 = g_fbsnap_cap_evict; }
}
// Called before the draw opens its render pass: if a snapshot is needed, end the current render pass, copy the snapshot and register the substitution (used by this draw's argument encoding)
// #387 the depth snapshot of the pass's own depth attachment, kept while that depth stays unchanged: draws after the first that sample it read the same copy (one copy and
//   one pass break for a run of halo draws instead of one per draw). It goes stale when the depth or stencil may change: a draw writing depth or stencil to it, a depth / stencil
//   clear, a render-target change, a copy or buffer clear (storage may alias) and a new submission. Own storage (dsnap_storage), not fb_snap_shape's slots that other copies reuse in place
enum { DSNAP_CACHE = 4 };
typedef struct { uint64_t ser, dser; const void *mem; uint64_t size; __unsafe_unretained id<MTLTexture> src, base; __strong id<MTLTexture> snap, use; int valid, stencil; } dsnap_ent;   // stencil: the copy is read through a stencil view
static dsnap_ent g_dsnap_cache[DSNAP_CACHE];
#define g_dsnap (g_dsnap_cache[0])
static tex_t g_dsnap_after_t; static int g_dsnap_after_valid, g_dsnap_after_dw, g_dsnap_after_st;
static int dsnap_any_valid(void) { for (int i = 0; i < DSNAP_CACHE; i++) if (g_dsnap_cache[i].valid) return 1; return 0; }
static void dsnap_stale(void) {
    for (int i = 0; i < DSNAP_CACHE; i++) if (g_dsnap_cache[i].valid) { g_dsnap_cache[i].valid = 0; g_dsnap_st_other++; }
    g_dsnap_after_valid = g_dsnap_after_dw = g_dsnap_after_st = 0;
}
static int dsnap_hits_tex_ent(const dsnap_ent *e, const tex_t *t) {
    if (!e->valid) return 0;
    if (!t) return 1;
    if (t->serial == e->ser || (e->dser && t->serial == e->dser)) return 1;
    if (e->mem && t->mem && e->size && t->L.size) {
        uintptr_t a = (uintptr_t)e->mem, b = (uintptr_t)t->mem;
        if (a < b + t->L.size && b < a + e->size) return 1;
    }
    if (!e->base) return 0;
    id h = tex_get(t->serial);
    // Conformance is a property of the class: asked once per class (#2303: conformsToProtocol walking the protocol lists was nearly all of this check, ~1% of the submit thread).
    //   Submit thread only (its callers are the replay and fb_prepare), so the cached pair is not shared
    static __unsafe_unretained Class last; static int last_tex;
    if (h && object_getClass(h) != last) { last = object_getClass(h); last_tex = [h conformsToProtocol:@protocol(MTLTexture)]; }
    if (h && last_tex) {
        id<MTLTexture> mt = (id<MTLTexture>)h;
        if ((mt.parentTexture ? mt.parentTexture : mt) == e->base) return 1;
    }
    return 0;
}
static void dsnap_stale_tex_mode(const tex_t *t, int stale_depth, int stale_stencil, int cause) {
    if (!stale_depth && !stale_stencil) return;
    for (int i = 0; i < DSNAP_CACHE; i++) {
        dsnap_ent *e = &g_dsnap_cache[i];
        if (!e->valid) continue;
        if (!stale_depth && !(stale_stencil && e->stencil)) continue;
        if (dsnap_hits_tex_ent(e, t)) {
            e->valid = 0;
            if (cause == 1) g_dsnap_st_dw++;
            else if (cause == 2) g_dsnap_st_clear++;
            else g_dsnap_st_other++;
        }
    }
}
static void dsnap_stale_tex(const tex_t *t) { dsnap_stale_tex_mode(t, 1, 1, 0); }
static void dsnap_stale_addr(uint64_t dst, uint64_t n) {
    if (!dsnap_any_valid() || !n) return;
    uint64_t ca = nvn_ga2ca(dst);
    int unmapped = nvn_ga_unmapped(ca);   // 换不成 CPU 地址（nvn_ga2ca 原样回 GPU 地址）：判不了重叠，按改过算
    for (int i = 0; i < DSNAP_CACHE; i++) {
        dsnap_ent *e = &g_dsnap_cache[i];
        if (!e->valid) continue;
        if (!e->mem || !e->size || unmapped) { e->valid = 0; g_dsnap_st_other++; continue; }
        uint64_t a = (uint64_t)(uintptr_t)e->mem;
        if (ca < a + e->size && a < ca + n) { e->valid = 0; g_dsnap_st_other++; }
    }
}
// 存储按形状留 DSNAP_SLOTS 份（11-13，0400486024DEC000 读档进场景：每帧先后采样 768x432、1536x864 两张深度，只留一份时每帧来回整张重建，
//   每 300 帧新建 900 张、436 MB，常驻集跟着进出 900 次）。同形状照旧原地复用；份数满了换掉最久没用的那份，旧的照旧推迟到用过它的提交做完再放
enum { DSNAP_SLOTS = 8 };
static struct { __strong id<MTLTexture> t; uint64_t used; } g_dsnap_slot[DSNAP_SLOTS];
static uint64_t g_dsnap_tick, g_dsnap_new;   // g_dsnap_new: 新建过几张快照存储（单测看它）
static int dsnap_slot_pinned(id<MTLTexture> t) {
    if (!t) return 0;
    for (int c = 0; c < DSNAP_CACHE; c++) if (g_dsnap_cache[c].valid && g_dsnap_cache[c].snap == t) return 1;
    return 0;
}
// A depth view sampled in its own pass can be snapshotted when it is a whole 2D or 2D multisample texture (not a view of another texture); pure, t_nvn_dsnap_slots
static int dsnap_copyable(MTLTextureType tt, NSUInteger samples, int has_parent) {
    if (has_parent) return 0;
    return (tt == MTLTextureType2D && samples == 1) || (tt == MTLTextureType2DMultisample && samples > 1);
}
// samples > 1: a 2D multisample depth (one level), copied whole sample for sample (D-ATHR, a billiards game on the Mac: a 4x multisample depth sampled in its own pass was read in place)
static id<MTLTexture> dsnap_storage(MTLPixelFormat pf, NSUInteger bw, NSUInteger bh, NSUInteger tl, NSUInteger nl, NSUInteger samples) {
    NSUInteger w = mip_extent(bw, tl), h = mip_extent(bh, tl); int lru = -1; if (!samples) samples = 1;
    for (int i = 0; i < DSNAP_SLOTS; i++) { id<MTLTexture> t = g_dsnap_slot[i].t;
        if (dsnap_slot_pinned(t)) continue;
        if (t && t.pixelFormat == pf && t.width == w && t.height == h && t.mipmapLevelCount == nl && t.sampleCount == samples) { g_dsnap_slot[i].used = ++g_dsnap_tick; return t; }
        if (lru < 0 || g_dsnap_slot[i].used < g_dsnap_slot[lru].used) lru = i; }
    if (lru < 0) {
        int ec = -1, es = 0;
        for (int c = DSNAP_CACHE - 1; c >= 0; c--) if (g_dsnap_cache[c].valid && g_dsnap_cache[c].snap) {
            id<MTLTexture> st = g_dsnap_cache[c].snap;
            if (ec < 0 || (st.pixelFormat == pf && st.width == w && st.height == h && st.mipmapLevelCount == nl && st.sampleCount == samples)) ec = c;
            if (ec == c && st.pixelFormat == pf && st.width == w && st.height == h && st.mipmapLevelCount == nl && st.sampleCount == samples) break;
        }
        if (ec >= 0) {
            id<MTLTexture> drop = g_dsnap_cache[ec].snap;
            g_dsnap_cache[ec].valid = 0; g_dsnap_st_other++;
            for (int i = 0; i < DSNAP_SLOTS; i++) if (g_dsnap_slot[i].t == drop) { es = i; break; }
            if (drop && drop.pixelFormat == pf && drop.width == w && drop.height == h && drop.mipmapLevelCount == nl && drop.sampleCount == samples) {
                g_dsnap_slot[es].used = ++g_dsnap_tick; return drop;
            }
        }
        lru = es;
    }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO];
    if (samples > 1) { d.textureType = MTLTextureType2DMultisample; d.sampleCount = samples; nl = 1; }
    d.mipmapLevelCount = nl; d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView; d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> n = [g_dev newTextureWithDescriptor:d]; if (!n) return nil; res_add(n); g_dsnap_new++;
    if (g_dsnap_slot[lru].t) defer_obj_release(g_dsnap_slot[lru].t);
    g_dsnap_slot[lru].t = n; g_dsnap_slot[lru].used = ++g_dsnap_tick; return n;
}
// #674: the fragment shader's 3D texture slots that hold a 2D / 2D array texture get a 3D copy of it (nvn_tex3d_bridge.h), made here, before the draw binds: a blit cannot start inside the
//   open pass, and tex_fit runs while the draw is being encoded. The copy is the ID's alt (treg_t), dropped with its views. Every graphics stage: first seen in lighting shaders' fragment
//   slots; one game's vertex shader (6d820d025855ac1f, a battle-screen draw) declares slots 8 / 9 3D and binds an 8x8 RGBA8 2D texture there, which read 0 while only the fragment
//   stage was bridged. A copy is refreshed once a frame where no pass is open, so content the game changes later is at most a frame behind
static uint64_t g_t3b_made, g_t3b_copies;
static int t3b_pf_plain(MTLPixelFormat pf) {
    switch (pf) { case MTLPixelFormatR8Unorm: case MTLPixelFormatR16Unorm: case MTLPixelFormatR16Float: case MTLPixelFormatRG8Unorm: case MTLPixelFormatR32Float: case MTLPixelFormatRG16Unorm:
        case MTLPixelFormatRG16Float: case MTLPixelFormatRGBA8Unorm: case MTLPixelFormatRGBA8Unorm_sRGB: case MTLPixelFormatBGRA8Unorm: case MTLPixelFormatBGRA8Unorm_sRGB:
        case MTLPixelFormatRGB10A2Unorm: case MTLPixelFormatRG11B10Float: case MTLPixelFormatRG32Float: case MTLPixelFormatRGBA16Unorm: case MTLPixelFormatRGBA16Float:
        case MTLPixelFormatRGBA32Float: return 1; default: return 0; }
}
static void tex3d_prepare(NvProg *pr) {
    if (!pr || g_fz.active || g_defer_replaying) return;
    uint64_t frame = atomic_load(&g_cur_frame); id<MTLTexture> src[8], dst[8]; int n = 0;
    for (int st = 0; st < 5; st++) {   // 图形各阶段（0 顶点 / 1 片元 / 2 几何 / 3–4 曲面），下标同 NVN 阶段、S.tex[st]
    NvShader *fs = pr->sh[st]; if (!fs) continue;
    if (!(shader_prep(fs) & PREP_TEX3D)) continue;
    for (int i = 0; i < fs->rf.nb && n < 8; i++) { const nvn_rbind *b = &fs->rf.b[i]; if (b->kind != NVN_RB_TEX || b->dtt != (uint8_t)MTLTextureType3D) continue;
        int tid = (int)(tex_slot_h(S.tex[st], S.img[st], b->reg) & 0xfffff); id<MTLTexture> t = nil, have = nil; uint64_t made = 0;
        // g_rmu 是 os_unfair_lock：原先这里用 pthread_mutex_lock / unlock，签名不符直接返回错误、根本没上锁，游戏线程登记贴图让 g_treg 扩容（realloc）时
        //   这里读到已还给系统的旧表，提交线程缺页闪退（D-BHBZ / D-SCMX：两款 Switch 2 游戏、两台设备同址，draw 里内联的这一段）
        rmu_lock();
        if (tid >= 0 && tid < g_ntreg && g_treg[tid].ok) { void *tv = NULL; tex_fast_rid(tid, &tv); t = (__bridge id<MTLTexture>)tv; treg_t *r = &g_treg[tid];
            if (t && r->t3 && r->t3_of == (__bridge void *)t) { have = (__bridge id<MTLTexture>)r->t3; made = r->t3_made; } }
        rmu_unlock();
        unsigned depth = t ? t3b_depth((int)t.textureType, T3B_TYPE_3D, (unsigned)t.sampleCount, (unsigned)t.arrayLength, t3b_pf_plain(t.pixelFormat), t.width, t.height) : 0;
        if (t && !depth && (t.width > T3B_MAX_3D || t.height > T3B_MAX_3D || t.arrayLength > T3B_MAX_3D) && t3b_depth((int)t.textureType, T3B_TYPE_3D, (unsigned)t.sampleCount, 1, t3b_pf_plain(t.pixelFormat), 1, 1)) {
            static int once; if (!once++) MLOG("【红】 a %lux%lu texture (%lu layers, format %lu) in a 3D slot (shader %s slot %d) is past Metal's 3D limit of %d: no 3D copy, the slot reads 0 (first case; D-9SHZ: copying it aborted the process)",
                                               (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.arrayLength, (unsigned long)t.pixelFormat, fs->key, b->reg, T3B_MAX_3D); }
        if (!depth || (have && t3b_action(made, frame, g_enc != nil) == T3B_USE)) continue;
        if (!have) { MTLTextureDescriptor *d = [MTLTextureDescriptor new]; d.textureType = MTLTextureType3D; d.pixelFormat = t.pixelFormat; d.width = t.width; d.height = t.height; d.depth = depth;
            d.mipmapLevelCount = 1; d.storageMode = MTLStorageModePrivate; d.usage = MTLTextureUsageShaderRead;
            have = [g_dev newTextureWithDescriptor:d]; if (!have) { static int once; if (!once++) MLOG("【红】 cannot create the 3D copy of a %lux%lu texture of format %lu read through a 3D slot (shader %s): the slot reads 0 (first case)", (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.pixelFormat, fs->key); continue; }
            res_add(have); g_t3b_made++;
            if (g_t3b_made <= 4) MLOG("3D slot holding a %s texture (texture ID %d, %lux%lu, %u layer%s, format %lu, shader %s slot %d): bound as a 3D copy of it (%llu so far)", t.textureType == MTLTextureType2D ? "2D" : "2D array", tid,
                                      (unsigned long)t.width, (unsigned long)t.height, depth, depth == 1 ? "" : "s", (unsigned long)t.pixelFormat, fs->key, b->reg, (unsigned long long)g_t3b_made); }
        rmu_lock();
        int keep = 0; if (tid < g_ntreg && g_treg[tid].ok) { void *tv = NULL; tex_fast_rid(tid, &tv); treg_t *r = &g_treg[tid];
            if (tv == (__bridge void *)t) { if (r->t3 != (__bridge void *)have) { treg_drop_t3(r); r->t3 = treg_retain_view(r, have); r->t3_of = (__bridge void *)t; r->t3_rid = have.gpuResourceID._impl; }
                r->t3_made = frame + 1; keep = 1; } }
        rmu_unlock();
        if (!keep) { defer_obj_release(have); continue; }   // the ID was registered again meanwhile: the next draw looks again
        src[n] = t; dst[n] = have; n++; }
    }
    if (!n) return;
    { int pend = g_nlc || R.clear_d || R.clear_s; for (int c = 0; c < 8; c++) pend |= R.clear_c[c]; if (pend) { lc_land(); rp_flush(); memset(g_fb_dirty, 0, sizeof g_fb_dirty); } }   // a clear still waiting has not reached the source (as fb_prepare's copies)
    if (g_enc) rp_end();
    id e = blit();   // 变量用 id（MTL4 棘轮：直连 MTL4 只经包装）
    for (int i = 0; i < n; i++) { id<MTLTexture> t = src[i], base = t.parentTexture ? t.parentTexture : t;
        NSUInteger tl = t.parentTexture ? t.parentRelativeLevel : 0, ts = t.parentTexture ? t.parentRelativeSlice : 0, planes = dst[i].depth;
        for (NSUInteger sl = 0; sl < planes; sl++) enc_b_copy_texture(e, base, ts + sl, tl, MTLOriginMake(0, 0, 0), MTLSizeMake(t.width, t.height, 1), dst[i], 0, 0, MTLOriginMake(0, 0, sl));
        g_t3b_copies++; }
}
// Copy a depth attachment before a fragment shader samples it. Called for both
// ordinary texture slots and texture IDs held in a uniform buffer.
// 占位深度（fb_prepare_depth_tid 读出的值没有去处时绑它）：同格式、同类型（2D / 2D 多重采样）、1x1，按 (格式, 类型, 采样数) 留 4 份
static id<MTLTexture> dsnap_placeholder(MTLPixelFormat pf, MTLTextureType tt, NSUInteger samples) {
    static __strong id<MTLTexture> slot[4]; static int next;
    if (!samples) samples = 1;
    for (int i = 0; i < 4; i++) if (slot[i] && slot[i].pixelFormat == pf && slot[i].textureType == tt && slot[i].sampleCount == samples) return slot[i];
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:1 height:1 mipmapped:NO];
    if (tt == MTLTextureType2DMultisample) { d.textureType = tt; d.sampleCount = samples; }
    d.usage = MTLTextureUsageShaderRead | MTLTextureUsagePixelFormatView; d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> n = [g_dev newTextureWithDescriptor:d]; if (!n) { static int once; if (!once++) MLOG("【红】 same-pass depth sampling: cannot create the placeholder depth (format %lu); the draw keeps the copy path", (unsigned long)pf); return nil; }
    res_add(n); if (slot[next]) defer_obj_release(slot[next]); slot[next] = n; next = (next + 1) & 3; return n;
}
// 深度 / 模板格式每像素字节（mtl_pf_bytes 只管颜色格式、深度给 0：原先按 1 计，日志里深度快照的「MB copied」其实是像素数，少算 4–5 倍）。模板平面按 1 字节另算
static uint64_t dsnap_px_bytes(MTLPixelFormat pf) {
    switch (pf) { case MTLPixelFormatDepth16Unorm: return 2; case MTLPixelFormatDepth32Float: return 4; case MTLPixelFormatDepth32Float_Stencil8: return 5;
        case MTLPixelFormatStencil8: return 1;
#if TARGET_OS_OSX
        case MTLPixelFormatDepth24Unorm_Stencil8: return 4;
#endif
        default: return (uint64_t)MAX(mtl_pf_bytes(pf), 1u); }
}
static void fb_prepare_depth_tid(NvProg *pr, int tid, uint64_t ser, NvShader *fs, int reg, int texu, int *settled) {
    rmu_lock(); void *tv = NULL; tex_fast_rid(tid, &tv); id<MTLTexture> t = (__bridge id<MTLTexture>)tv; rmu_unlock();
    int dup = 0; for (int q = 0; q < g_fb_n; q++) dup |= g_fb_src[q] == t;
    if (!t || dup) return;
    id<MTLTexture> base = t.parentTexture ? t.parentTexture : t; NSUInteger tl = t.parentTexture ? t.parentRelativeLevel : 0, ts = t.parentTexture ? t.parentRelativeSlice : 0;
    if (!dsnap_copyable(t.textureType, t.sampleCount, base.parentTexture != nil)) { RED_ONCE(179, "same-pass depth sampling: the sampled view cannot be copied whole (type %lu samples %lu, shader %s); left as is", (unsigned long)t.textureType, (unsigned long)t.sampleCount, fs->key); return; }
    int ms = t.textureType == MTLTextureType2DMultisample;
    NSUInteger nl = t.mipmapLevelCount;
    if (!texu && reg >= 0 && reg < 256 && (fs->rf.tex_color_only[reg >> 6] >> (reg & 63) & 1) && fs->rf.color_known) {   // 读出的值只进颜色 RGB（翻译器 Taint.cs）
        int wr = 0; for (int i = 0; i < R.rt.n && i < 8 && !wr; i++) wr = R.rt.color[i] && (fs->rf.color_mask >> i & 1) && ((S.chmask.mask >> (4 * i)) & 0xf);
        if (!wr) {   // 本遍一个颜色都不写：读出的值没有去处。绑同格式同类型的 1x1 占位深度（不是本遍附件，不算同遍读写），不断遍、不拷
            //   12-02 01006BB00C6F0000：特效粒子在 2048² 阴影图那遍按槽 15 做阴影比较采样、只写颜色 RGB，每笔断遍 + 拷 2048²（D-TWYG / D-FNBJ 尖峰窗）
            id<MTLTexture> ph = dsnap_placeholder(base.pixelFormat, t.textureType, t.sampleCount);
            if (ph) {
            if (g_fb_use[g_fb_n] && g_fb_use[g_fb_n] != ph) defer_obj_unref(g_fb_use[g_fb_n]);
            g_fb_src[g_fb_n] = t; g_fb_use[g_fb_n] = ph; g_fb_rid[g_fb_n] = ph.gpuResourceID._impl; g_fb_n++; g_fb_hits++; g_dsnap_unused++;
            if (g_dsnap_unused == 1) MLOG("same-pass depth sampling: draw %llu (shader %s slot %d) reads its pass's depth %lux%lu but writes no color in this pass and the read only feeds color RGB: bound a placeholder, no copy, the pass stays open (first case)",
                                        (unsigned long long)g_draw_seq, fs->key, reg, (unsigned long)base.width, (unsigned long)base.height);
                return; } } }   // 占位建不出：照旧拷
    for (int i = 0; i < DSNAP_CACHE; i++) {
        dsnap_ent *e = &g_dsnap_cache[i];
        if (e->valid && e->ser == ser && e->src == t && e->use) {   // the same view of an unchanged depth: read the copy made for an earlier draw, the pass stays open
            if (i > 0) {
                dsnap_ent hit = *e;
                for (int k = i; k > 0; k--) g_dsnap_cache[k] = g_dsnap_cache[k - 1];
                g_dsnap_cache[0] = hit;
            }
            if (g_fb_use[g_fb_n] && g_fb_use[g_fb_n] != g_dsnap_cache[0].use) defer_obj_unref(g_fb_use[g_fb_n]);
            g_fb_src[g_fb_n] = t; g_fb_use[g_fb_n] = g_dsnap_cache[0].use; g_fb_rid[g_fb_n] = g_dsnap_cache[0].use.gpuResourceID._impl; g_fb_n++; g_fb_hits++; g_fb_depth_reuse++;
            return;
        }
    }
    id<MTLTexture> snap = dsnap_storage(base.pixelFormat, base.width, base.height, tl, nl, ms ? t.sampleCount : 1); if (!snap) return;
    // a clear still waiting (the depth clear folded into the next pass's load action, or lazy clears) has not reached the texture: land it first, or the copy holds the depth
    //   from before the clear, and later draws reuse it (audit P2-247; the colour branch below does the same)
    if (!*settled) { int pend = g_nlc || R.clear_d || R.clear_s; for (int c = 0; c < 8; c++) pend |= R.clear_c[c];
        *settled = 1; if (pend) { lc_land(); rp_flush(); memset(g_fb_dirty, 0, sizeof g_fb_dirty); } }
    if (g_enc) rp_end();
    id<MTL4ComputeCommandEncoder> e = blit(); uint64_t pb = dsnap_px_bytes(base.pixelFormat);
    for (NSUInteger l = 0; l < nl; l++) { NSUInteger w = mip_extent(base.width, tl + l), h = mip_extent(base.height, tl + l);
        enc_b_copy_texture(e, base, ts, tl + l, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, 1), snap, 0, l, MTLOriginMake(0, 0, 0));   // the view's own layer (audit P2-247: was layer 0)
        g_fb_bytes += (uint64_t)w * h * pb; }
    id<MTLTexture> use = fb_narrow_view(snap, t, ms ? MTLTextureType2DMultisample : MTLTextureType2D, 0, nl, 0, 1);
    if (!use) { RED_ONCE(180, "same-pass depth sampling: cannot create the snapshot view (format %lu); left as is", (unsigned long)t.pixelFormat); return; }
    if (g_fb_use[g_fb_n] && g_fb_use[g_fb_n] != use) defer_obj_unref(g_fb_use[g_fb_n]);
    g_fb_src[g_fb_n] = t; g_fb_use[g_fb_n] = use; g_fb_rid[g_fb_n] = use.gpuResourceID._impl; g_fb_n++; g_fb_hits++; g_fb_count++; g_fb_depth++;
    int victim = DSNAP_CACHE - 1;
    for (int i = 0; i < DSNAP_CACHE; i++) if (!g_dsnap_cache[i].valid) { victim = i; break; }
    if (g_dsnap_cache[victim].use) defer_obj_unref(g_dsnap_cache[victim].use);
    for (int k = victim; k > 0; k--) g_dsnap_cache[k] = g_dsnap_cache[k - 1];
    MTLPixelFormat vf = use.pixelFormat;
    int is_st = vf == MTLPixelFormatStencil8 || vf == MTLPixelFormatX32_Stencil8
#if TARGET_OS_OSX
        || vf == MTLPixelFormatX24_Stencil8
#endif
        ;
    g_dsnap_cache[0] = (dsnap_ent){
        .ser = ser,
        .dser = R.rt.depth ? R.rt.depth->serial : 0,
        .mem = R.rt.depth ? R.rt.depth->mem : NULL,
        .size = R.rt.depth ? R.rt.depth->L.size : 0,
        .src = t, .base = base, .snap = snap, .use = use,
        .valid = 1, .stencil = is_st,
    };
    {   // 每种深度快照（底图尺寸 / 格式 / 读的级与层 / 挂着的级与层）记一次，最多 16 种：玩家日志里只有第 1 / 100 次，尖峰窗每次约 4 Mi 像素的那张（D-TWYG / D-FNBJ）没留下是谁、读哪层
        static struct { NSUInteger w, h, tl, ts; MTLPixelFormat pf; int lv, sl; } seen[16]; static int nseen;
        uint64_t s9; int alv = 0, asl = 0; rt_sub(&R.rt, 8, &s9, &alv, &asl); int known = 0;
        for (int i = 0; i < nseen && !known; i++) known = seen[i].w == base.width && seen[i].h == base.height && seen[i].pf == base.pixelFormat && seen[i].tl == tl && seen[i].ts == ts && seen[i].lv == alv && seen[i].sl == asl;
        if (!known && nseen < 16) { seen[nseen++] = (typeof(seen[0])){base.width, base.height, tl, ts, base.pixelFormat, alv, asl};
            unsigned att = 0, wr = 0; for (int i = 0; i < R.rt.n && i < 8; i++) if (R.rt.color[i]) { att |= 1u << i; if ((fs->rf.color_mask >> i & 1) && ((S.chmask.mask >> (4 * i)) & 0xf)) wr |= 1u << i; }
            int sw = 0; for (int st = 0; st < 6 && pr; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh) continue; for (int i = 0; i < sh->rf.nb; i++) if (sh->rf.b[i].rw) sw = 1; }
            MLOG("same-pass depth sampling: new kind %d: depth %lux%lu format %lu (base type %lu, %lu layers, %lu levels), the draw reads view type %lu level %lu+%lu layer %lu, the pass draws level %d layer %d%s; shader %s slot %d (draw %llu); "
                 "pass colors %#x, this draw writes colors %#x (color list %s), may discard %d, writes sample mask %d, depth test %d write %d, writable storage bindings %d",
                 nseen, (unsigned long)base.width, (unsigned long)base.height, (unsigned long)base.pixelFormat, (unsigned long)base.textureType, (unsigned long)base.arrayLength, (unsigned long)base.mipmapLevelCount,
                 (unsigned long)t.textureType, (unsigned long)tl, (unsigned long)nl, (unsigned long)ts, alv, asl, g_rp_layered ? " (layered pass)" : "", fs->key, reg, (unsigned long long)g_draw_seq,
                 att, wr, fs->rf.color_known ? "known" : "not recorded", fs->rf.may_discard, fs->rf.writes_smask, S.ds.dt, S.ds.dw, sw); } }
    if (g_fb_depth == 1 || g_fb_depth == 100 || g_fb_depth % 100000 == 0) MLOG("same-pass depth sampling: draw %llu (shader %s) samples its pass's depth attachment ser=%llu (%lux%lu format %lu); the pass ends and it reads a copy (%llu so far)",
        (unsigned long long)g_draw_seq, fs->key, (unsigned long long)ser, (unsigned long)base.width, (unsigned long)base.height, (unsigned long)base.pixelFormat, (unsigned long long)g_fb_depth);
    PD("N %llu same-pass depth sampling: depth attachment ser=%llu sampled at slot %d; the pass ends and this draw reads a copy", g_stat_pass, (unsigned long long)ser, reg);
}
static int fb_depth_alias_match(int tid, uint64_t ser, const alias_key *sampled) {
    const tex_t *datt = R.rt.depth;
    if (!datt) return 0;
    if (datt->serial == ser) return 1;
    if (!sampled->pool || sampled->pool != (uint64_t)(uintptr_t)datt->pool || sampled->off != datt->off) return 0;
    alias_key dak; alias_key_of(&dak, datt);
    if (memcmp(sampled, &dak, sizeof dak)) return 0;
    id<MTLTexture> ds = tex_mtl(datt);
    rmu_lock(); void *tv = NULL; tex_fast_rid(tid, &tv); id<MTLTexture> t = (__bridge id<MTLTexture>)tv; rmu_unlock();
    return ds && t && (ds.parentTexture ?: ds) == (t.parentTexture ?: t);
}
static void fb_prepare_draw(NvProg *pr, uint8_t prep, int prim, int omit_depth);
static void fb_prepare(NvProg *pr, uint8_t prep) { fb_prepare_draw(pr, prep, -1, 0); }
static void fb_prepare_draw(NvProg *pr, uint8_t prep, int prim, int omit_depth) {
    g_draw_seq++; g_fb_n = 0; g_fbt.on = 0; g_fbt.fn = nil; g_fb_want_load = 0;
    {   // a draw that may write depth / stencil changes what the copy holds AFTER this draw finishes (its own sampling still reads the copy from before this draw)
        static int strict = -1; if (strict < 0) strict = getenv("DM_NVN_DSNAP_STRICT") != NULL;
        if (g_dsnap_after_valid) {
            dsnap_stale_tex_mode(&g_dsnap_after_t, g_dsnap_after_dw || strict, g_dsnap_after_st || strict, 1);
            g_dsnap_after_valid = g_dsnap_after_dw = g_dsnap_after_st = 0;
        }
        // Stencil writes only matter to a copy read through a stencil view: the copy is a separate texture, and a depth view of it holds the depth plane, which a
        //   stencil write does not touch (a deferred lighting pass draws one light volume per draw with stencil test on and depth writes off, each sampling the depth:
        //   staling on any stencil write mask ended the pass and copied the whole depth for every light, 139 times a frame in one title). Writes are counted as the
        //   stencil ops really changing a value (nvn_stencil_writes, as udc_note_draw's wwhy 5). DM_NVN_DSNAP_STRICT=1: the old rule (any stencil write mask)
        int dw = nvn_depth_writes(S.ds);
        int wst = strict ? S.ds.st && (S.st_wmask[0] || S.st_wmask[1]) : nvn_stencil_writes(S.ds, S.st_vmask, S.st_wmask);
        if (R.rt.depth && (dw || wst)) {
            g_dsnap_after_t = *R.rt.depth; g_dsnap_after_valid = 1; g_dsnap_after_dw = dw; g_dsnap_after_st = wst;
        } }
    if (!g_enc) memset(g_fb_dirty, 0, sizeof g_fb_dirty);   // no pass open: the last one ended and its writes are in memory (g_fb_dirty is only reset when a pass opens; a stale 1 sent the first self-sampling draw of the next pass to ④)
    if (g_fbc.forcing) { g_fbt.on = 1; memcpy(g_fbt.fx, g_fbc.fx, sizeof g_fbt.fx); g_fbt.fbmask = g_fbc.fbmask; memcpy(g_fbt.lmap, g_fbc.lmap, 8); g_fbt.fn = g_fbc.fn; return; }   // 双画检查的第二遍：强制 ⑤
    if (g_fb_rebind) { args_dirty_all(); g_fb_rebind = 0; }   // the previous draw had a substituted binding: re-encode with the original bindings this time
    if (prep & PREP_TEX3D) tex3d_prepare(pr);   // #674: 3D copies of the 2D textures this draw's shaders read through 3D slots
    if (!pr || !pr->sh[1] || (!R.rt.n && !R.rt.depth) || g_fz.active || g_defer_replaying) return;
    __unsafe_unretained NvShader *fs = pr->sh[1]; if (g_fb_off) return;   // the program holds it
    if (!fs->fb_tex) shader_bind_index(fs);
    if (!(fs->fb_tex & (2 | 4))) return;
    // Fast single-lock pre-scan: take g_rmu ONCE per draw (instead of once per texture binding) and only compute alias_key_of when a bound texture actually shares a serial or (pool, off) with a current attachment.
    struct { int idx, tid; uint64_t ser; alias_key sampled; } hits[32]; int nhits = 0;
    const tex_t *datt = omit_depth ? NULL : R.rt.depth; uint64_t dser = datt ? datt->serial : 0;
    uint64_t dp = datt ? (uint64_t)(uintptr_t)datt->pool : 0, dof = datt ? datt->off : 0;
    if (fs->fb_tex & 2) {
        rmu_lock();
        bind_walk w = {fs->fb_slots, 64};
        for (int i; nhits < 32 && (i = bind_next(&w)) < fs->rf.nb;) {
            const nvn_rbind *b = &fs->rf.b[i]; if (b->kind != NVN_RB_TEX || b->reg >= NTEX) continue;
            int tid = (int)(tex_slot_h(S.tex[1], S.img[1], b->reg) & 0xfffff);
            if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) continue;
            const tex_t *st = &g_treg[tid].t; uint64_t ser = st->serial; if (!ser) continue;
            uint64_t sp = (uint64_t)(uintptr_t)st->pool, so = st->off;
            int match = (dser && (dser == ser || (dp && dp == sp && dof == so)));
            if (!match) {
                for (int k = 0; k < R.rt.n && k < 8; k++) { const tex_t *att = R.rt.color[k]; if (!att) continue;
                    if (att->serial == ser || (sp && sp == (uint64_t)(uintptr_t)att->pool && so == att->off)) { match = 1; break; } }
            }
            if (!match) continue;
            hits[nhits].idx = i; hits[nhits].tid = tid; hits[nhits].ser = ser; alias_key_of(&hits[nhits].sampled, st); nhits++;
        }
        rmu_unlock();
    }
    int want_texu = datt && (fs->fb_tex & 4);
    if (!nhits && !want_texu) return;
    int listed = nhits ? fb_want(fs->key) : 0;
    id<MTLTexture> cbase[4] = {nil}, csnap[4] = {nil}; NSUInteger ckey[4][4]; int ncopy = 0, settled = 0;   // ④ copies of this draw by real subresource (base, levels, slices); clears landed
    // Bindless textures in a uniform buffer are absent from the slot table.
    // Resolve the same IDs encode_args will bind, and isolate the pass depth.
    if (want_texu) for (int i = 0; i < fs->rf.nb && g_fb_n < FB_SUB_MAX; i++) {
        const nvn_rbind *b = &fs->rf.b[i]; if (b->kind != NVN_RB_TEXU) continue;
        int n = b->n ? b->n : 1;
        for (int k = 0; k < n && g_fb_n < FB_SUB_MAX; k++) {
            uint32_t h = b->n ? ubo_handle(1, b->reg, 8 * k) : ubo_packed(1, b);
            if (g_handle_read_failed) break;
            int tid = ubo_tex_id(h); uint64_t ser = 0; alias_key sampled; int ok = 0;
            rmu_lock();
            if (tid >= 0 && tid < g_ntreg && g_treg[tid].ok) { ser = g_treg[tid].t.serial; alias_key_of(&sampled, &g_treg[tid].t); ok = 1; }
            rmu_unlock();
            if (ser && ok && fb_depth_alias_match(tid, ser, &sampled)) fb_prepare_depth_tid(pr, tid, ser, fs, b->reg, 1, &settled);
        }
    }
    // 贴图槽表是 0..NTEX-1（256）：原先只查 128 号以下，从 128 号以上读自己附件的绘制（#839：一款动作游戏的 FXAA 从 128 号槽读正在写的场景图）不换快照、原地边读边写，
    //   Metal 下读到写到一半的块，NaN / Inf 进场景，经泛光扩散、色调映射查表后整屏发绿带黑块
    for (int hi = 0; hi < nhits && g_fb_n < FB_SUB_MAX; hi++) { const nvn_rbind *b = &fs->rf.b[hits[hi].idx];
        int tid = hits[hi].tid; uint64_t ser = hits[hi].ser; alias_key sampled = hits[hi].sampled;
        // #387 the pass's own depth attachment sampled in the same pass. NVN reads the depth buffer as it is in memory (legal, and unchanged while depth writes are off);
        //   Metal leaves sampling a texture that is an attachment of the open pass undefined: a long pass stores tiles back mid-pass (partial renders) while later draws read them.
        //   The colour checks below never looked at the depth attachment, so these draws read it in place (Diablo III's street-lamp halos, 1600x900 Depth32Float_Stencil8:
        //   tile-shaped black blocks that moved between replays, gone once the pass was split). Same as a colour attachment's snapshot: end the pass, copy the sampled view, read the copy
        if (datt && g_fb_n < FB_SUB_MAX && fb_depth_alias_match(tid, ser, &sampled)) {
            fb_prepare_depth_tid(pr, tid, ser, fs, b->reg, 0, &settled);
            continue;
        }
        for (int k = 0; k < R.rt.n && k < 8 && g_fb_n < FB_SUB_MAX; k++) {
            const tex_t *attachment = R.rt.color[k]; if (!attachment) continue;
            int alias = attachment->serial != ser; id<MTLTexture> attachment_storage = nil;
            if (alias) {
                // Serial numbers name NVN objects, not storage. Reject unrelated pool ranges
                // cheaply, then use the same layout key as the shared-texture table.
                if (!sampled.pool || sampled.pool != (uint64_t)(uintptr_t)attachment->pool || sampled.off != attachment->off) continue;
                alias_key attached; alias_key_of(&attached, attachment); if (memcmp(&sampled, &attached, sizeof sampled)) continue;
                attachment_storage = tex_mtl(attachment);
            }
            uint64_t aser; int lv, sl; rt_sub(&R.rt, k, &aser, &lv, &sl);
            rmu_lock(); void *tv = NULL; tex_fast_rid(tid, &tv); id<MTLTexture> t = (__bridge id<MTLTexture>)tv; rmu_unlock();
            if (!t) continue;
            int dup = 0; for (int q = 0; q < g_fb_n; q++) dup |= g_fb_src[q] == t; if (dup) continue;
            id<MTLTexture> base = t.parentTexture ? t.parentTexture : t; NSUInteger tl = t.parentTexture ? t.parentRelativeLevel : 0, ts = t.parentTexture ? t.parentRelativeSlice : 0;
            // Packaged textures may have identical descriptors but independent host copies.
            // Only an actual shared root can be feedback through a different serial.
            if (alias && (!attachment_storage || (attachment_storage.parentTexture ?: attachment_storage) != base)) continue;
            if (tl + t.mipmapLevelCount <= (NSUInteger)lv || tl > (NSUInteger)lv) continue;   // the sampled levels do not include the attachment's level (mip generation etc.): not feedback
            MTLTextureType tt = t.textureType, vt = (MTLTextureType)b->dtt;
            // The same for layers: a view that holds only some of the base's slices and not the one being drawn (Breath of the Wild 9a08f70c2775ebe7 samples
            // layers 0-5 of a 2D array while drawing layer 6 of it) samples no texel this draw writes - not feedback, and the red line below was reporting it
            if (tt == MTLTextureType2D || tt == MTLTextureType2DArray) { NSUInteger nv = tt == MTLTextureType2D ? 1 : (NSUInteger)t.arrayLength;
                if ((NSUInteger)sl < ts || (NSUInteger)sl >= ts + nv) continue; }
            g_fb_hits++;
            // ① a mip chain step (Super Mario Odyssey ba12a528caca7398, its bloom: samples a view of levels 0-1 while drawing level 1): the Switch reads the levels below the one being
            //   drawn, so the view is narrowed to them (same base level: the shader's LOD means the same) — a view, no copy, the pass stays open
            //   Same for 2D arrays and 3D textures (Odyssey 05896129adcb7c5e: levels 0-1 of a 3D texture while drawing level 1): the view keeps its type and all its slices; a 2D array
            //   the shader declares as a cube / cube array (Mario Wonder 87d7d85e75a62a08: prefilters a cube array level by level, drawing one face of level 1 while sampling levels 0-7)
            //   gets the declared type directly, so the slot needs no type bridge (tex_fit) after the substitution
            int cube = tt == MTLTextureType2DArray && (vt == MTLTextureTypeCube || vt == MTLTextureTypeCubeArray) && t.arrayLength % 6 == 0 && (vt == MTLTextureTypeCubeArray || t.arrayLength == 6);
            // ⓪ the draw's sampler pins one level (fb_pinned_level; upstream reference implementation, MIT, 56e4577b): a view of that level alone, whichever side of the attachment it
            //   lies on. ① below keeps only the levels under the attachment's: an upsample pass reads the level above (level n drawn from n + 1), which that view clamped to n - 1, a
            //   sharper level the chain then added back up, and rendering the view's base level ① makes no view at all, so it read the attachment's own level (Donkey Kong Bananza's
            //   bloom chains, 576x324 R11G11B10F, 5 levels: the stage intro's neon letters came out fat and filled)
            int pin = t.mipmapLevelCount > 1 ? fb_pinned_level(fs, b->reg, (int)(tex_slot_h(S.tex[1], S.img[1], b->reg) >> 20)) : -1;
            if (pin >= 0 && (NSUInteger)pin >= t.mipmapLevelCount) pin = (int)t.mipmapLevelCount - 1;   // past the view's levels: its last one, where the sampler's clamp ends
            if (pin >= 0 && tl + (NSUInteger)pin != (NSUInteger)lv && (tt == MTLTextureType2D || tt == MTLTextureType2DArray || tt == MTLTextureType3D) && (vt == tt || cube)
                && t.sampleCount == 1 && !base.parentTexture && (tt != MTLTextureType2D || ts == (NSUInteger)sl)) {
                id<MTLTexture> use = fb_narrow_view(base, t, vt, tl + (NSUInteger)pin, 1, tt == MTLTextureType3D ? 0 : ts, 0);
                if (!use) { RED_ONCE(133, "same-pass feedback sampling: cannot make the view of level %lu the sampler pins (shader %s); left as is", (unsigned long)(tl + (NSUInteger)pin), fs->key); continue; }
                if (g_fb_use[g_fb_n] && g_fb_use[g_fb_n] != use) defer_obj_unref(g_fb_use[g_fb_n]);
                g_fb_src[g_fb_n] = t; g_fb_use[g_fb_n] = use; g_fb_rid[g_fb_n] = use.gpuResourceID._impl; g_fb_n++; g_fb_l1++;
                if (g_fb_pin++ == 0) MLOG("same-pass feedback sampling: first pinned-level view (frame %llu, shader %s slot %d renders level %d of a view of levels %lu+%lu; its sampler pins level %lu, which it samples alone)",
                                          (unsigned long long)atomic_load(&g_cur_frame), fs->key, b->reg, lv, (unsigned long)tl, (unsigned long)t.mipmapLevelCount, (unsigned long)(tl + (NSUInteger)pin));
                PD("N %llu same-pass feedback sampling: attachment %d ser=%llu draws level %d; the sampler pins level %lu, sampled alone", g_stat_pass + !g_enc, k, (unsigned long long)ser, lv, (unsigned long)(tl + (NSUInteger)pin));
                continue; }
            if ((tt == MTLTextureType2D || tt == MTLTextureType2DArray || tt == MTLTextureType3D) && (vt == tt || cube) && t.sampleCount == 1 && t.mipmapLevelCount > 1 && (NSUInteger)lv > tl && !base.parentTexture
                && (tt != MTLTextureType2D || ts == (NSUInteger)sl)) {
                id<MTLTexture> use = fb_narrow_view(base, t, vt, tl, (NSUInteger)lv - tl, tt == MTLTextureType3D ? 0 : ts, 0);
                if (!use) { RED_ONCE(133, "same-pass feedback sampling: cannot narrow the view (levels %lu+%lu, attachment level %d, shader %s); left as is", (unsigned long)tl, (unsigned long)t.mipmapLevelCount, lv, fs->key); continue; }
                if (g_fb_use[g_fb_n] && g_fb_use[g_fb_n] != use) defer_obj_unref(g_fb_use[g_fb_n]);
                g_fb_src[g_fb_n] = t; g_fb_use[g_fb_n] = use; g_fb_rid[g_fb_n] = use.gpuResourceID._impl; g_fb_n++;
                if (++g_fb_l1 == 1) MLOG("same-pass feedback sampling: first narrowed view (frame %llu, shader %s slot %d samples levels %lu+%lu of attachment %d ser=%llu, which draws level %d)",
                                         (unsigned long long)atomic_load(&g_cur_frame), fs->key, b->reg, (unsigned long)tl, (unsigned long)t.mipmapLevelCount, k, (unsigned long long)ser, lv);
                PD("N %llu same-pass feedback sampling: attachment %d ser=%llu draws level %d; the sampled view is narrowed to levels %lu+%d", g_stat_pass + !g_enc, k, (unsigned long long)ser, lv, (unsigned long)tl, lv - (int)tl);
                continue; }
            // ①b the level being drawn is in the view, but the layer being drawn is the view's last block (Mario Wonder 1e723ca2d350980e: filters cube 0 of a 2-cube array into cube 1,
            //   drawing face 0 of cube 1 while the view holds both cubes): drop that block; the blocks before it keep their indices (a cube array counts in blocks of 6), no copy
            if (tt == MTLTextureType2DArray && (vt == tt || cube) && t.sampleCount == 1 && !base.parentTexture && (NSUInteger)sl >= ts) {
                NSUInteger unit = vt == tt ? 1 : 6, wb = ((NSUInteger)sl - ts) / unit, nb = t.arrayLength / unit;
                if (wb > 0 && wb == nb - 1) {
                    id<MTLTexture> use = fb_narrow_view(base, t, vt, tl, t.mipmapLevelCount, ts, wb * unit);
                    if (!use) { RED_ONCE(133, "same-pass feedback sampling: cannot narrow the view (layers %lu+%lu, attachment layer %d, shader %s); left as is", (unsigned long)ts, (unsigned long)t.arrayLength, sl, fs->key); continue; }
                    if (g_fb_use[g_fb_n] && g_fb_use[g_fb_n] != use) defer_obj_unref(g_fb_use[g_fb_n]);
                    g_fb_src[g_fb_n] = t; g_fb_use[g_fb_n] = use; g_fb_rid[g_fb_n] = use.gpuResourceID._impl; g_fb_n++;
                    g_fb_l1++; if (g_fb_l1b++ == 0) MLOG("same-pass feedback sampling: first layer-narrowed view (frame %llu, shader %s slot %d samples layers %lu+%lu of attachment %d ser=%llu, which draws layer %d: layers %lu+%lu read)",
                                                 (unsigned long long)atomic_load(&g_cur_frame), fs->key, b->reg, (unsigned long)ts, (unsigned long)t.arrayLength, k, (unsigned long long)ser, sl, (unsigned long)ts, (unsigned long)(wb * unit));
                    PD("N %llu same-pass feedback sampling: attachment %d ser=%llu draws layer %d; the sampled view is narrowed to layers %lu+%lu", g_stat_pass + !g_enc, k, (unsigned long long)ser, sl, (unsigned long)ts, (unsigned long)(wb * unit));
                    continue; } }
            // A clear still waiting (this draw's own targets' load-action clears, or lazy clears of earlier targets) has not reached memory yet: land it first, then the layers below
            // see memory as the Switch does (② would read what was there before the clear, ④ would copy it: xy0v0 ae42eb856 measured (0,0,0) for a pending clear color)
            if (!settled) { int pend = g_nlc || R.clear_d || R.clear_s; for (int c = 0; c < 8; c++) pend |= R.clear_c[c];
                settled = 1; if (pend) { lc_land(); rp_flush(); memset(g_fb_dirty, 0, sizeof g_fb_dirty); } }
            int self_write = listed || ((fs->rf.color_mask >> k & 1) && ((S.chmask.mask >> (4 * k)) & 0xf));
            // ② unchanged memory is safe to sample only if this draw does not also write that slot (the diagnostic override restores the old self-read).
            if (!g_fb_dirty[k] && !listed && (g_fb_selfread || !self_write)) { g_fb_l2++; continue; }
            // ⑤ read the tile instead of sampling the attachment, whenever the tile holds exactly the content from before this draw:
            //   - the open pass drew it (dirty): the tile has those draws' writes, memory does not;
            //   - the open pass loaded it and has not drawn it yet: the tile is memory;
            //   - the pass is not open yet (the first draw of the pass): it is opened with this slot loaded (g_fb_want_load; no don't-care load, no covered-load skip), the tile is memory.
            //   The last two used to go to ④ (#307 Breath of the Wild: the first self-sampling draw of each pass copied a 1600x900 attachment, ~8 copies / ~50 MB a frame; iPhone
            //   energy per frame +5-26% when hot). Reading the tile costs one load instead of a copy, a snapshot and its sampling, and the pass is not split
            if (!listed && g_fb_dirty[k] && g_enc && fb_tile_try(pr, fs, k, b->reg, t, 0, prim)) { PD("N %llu same-pass feedback sampling: attachment %d ser=%llu was drawn in this pass; this draw reads it on-chip (slot %d), the pass stays open", g_stat_pass, k, (unsigned long long)ser, b->reg); continue; }
            if (!listed && !g_fb_dirty[k] && g_enc && (g_fb_loaded >> k & 1) && fb_tile_try(pr, fs, k, b->reg, t, 0, prim)) { g_fb_l5ld++; PD("N %llu same-pass feedback sampling: attachment %d ser=%llu was loaded and not yet drawn in this pass; this draw reads it on-chip (slot %d)", g_stat_pass, k, (unsigned long long)ser, b->reg); continue; }
            //   (not with a deferred replay pending: it runs other draws' fb_prepare after the pass opens; not inside a pass merge)
            if (!listed && !g_fb_dirty[k] && !g_enc && !g_defer_replaying && !g_defer_natq && !g_fz.active && fb_tile_try(pr, fs, k, b->reg, t, 1, prim)) { g_fb_want_load |= (uint8_t)(1u << k); g_fb_l5ld++; PD("N %llu same-pass feedback sampling: attachment %d ser=%llu, pass not open yet: opened with it loaded, this draw reads it on-chip (slot %d)", g_stat_pass + 1, k, (unsigned long long)ser, b->reg); continue; }
            // ③ ending the pass makes prior writes visible, but does not isolate a self-writing draw in the next pass.
            if (!listed && (!self_write || g_fb_selfread)) {
                if (g_enc) { rp_end(); PD("N %llu same-pass feedback sampling: attachment %d ser=%llu was drawn in this pass%s; the pass ends before this draw samples it", g_stat_pass, k, (unsigned long long)ser, self_write ? " (self-write)" : ""); }
                memset(g_fb_dirty, 0, sizeof g_fb_dirty); g_fb_l3++; continue; }
            // ④ this draw writes the slot it samples: copy the whole sampled view (every level and layer of it) into a snapshot of the same
            //   shape and sample that. Any 2D / 2D array view works, including one the shader declares as a cube / cube array and one that holds several mip levels
            //   (Breath of the Wild 9a08f70c2775ebe7: a 4-level 2D array sampled while drawing layer 6 of it): the levels the pass does not write are copied unchanged,
            //   so a LOD read means the same in the snapshot. Non-root views (a view of a view), multisample and 3D are reported once and left as they are
            {   // 走到 ④ 的这一笔：⑤ 为什么没试 / 没成（诊断计数，300 帧统计行列出）
                int why = listed ? FB4_LISTED : (!g_enc ? (g_defer_replaying || g_defer_natq || g_fz.active ? FB4_PRE_BLOCKED : FB4_PRE_REFUSED)
                        : g_fb_dirty[k] ? FB4_DIRTY_REFUSED : (g_fb_loaded >> k & 1) ? FB4_LOADED_REFUSED : FB4_NOT_LOADED);
                g_fb4[why]++; }
            if ((tt != MTLTextureType2D && !(tt == MTLTextureType2DArray && (vt == tt || cube))) || t.sampleCount != 1 || base.parentTexture) {
                RED_ONCE(80, "same-pass feedback sampling: the sampled view cannot be copied whole (type %lu levels %lu+%lu layer %lu, attachment level %d layer %d, shader %s); left as is", (unsigned long)t.textureType, (unsigned long)tl, (unsigned long)t.mipmapLevelCount, (unsigned long)ts, lv, sl, fs->key);
                continue; }
            NSUInteger nl = t.mipmapLevelCount, nsh = tt == MTLTextureType2D ? 1 : (NSUInteger)t.arrayLength;
            {   // A whole-view copy costs about 1.34 x level 0 x layers; a view far larger than the attachment being drawn is left as it is (reported once)
                uint64_t mb = 0; for (NSUInteger l = 0; l < nl; l++) mb += (uint64_t)mip_extent(base.width, tl + l) * mip_extent(base.height, tl + l) * nsh * (uint64_t)MAX(mtl_pf_bytes(base.pixelFormat), 1u);
                if (mb > 64u << 20) { RED_ONCE(127, "same-pass feedback sampling: the sampled view is too large to copy whole (%.1f MB, type %lu levels %lu layers %lu, shader %s); left as is", mb / 1048576.0, (unsigned long)t.textureType, (unsigned long)nl, (unsigned long)nsh, fs->key); continue; } }
            // The snapshot is always 2D / 2D array storage, as every cube texture is (tex_desc): a cube / cube array view is made from it by fb_narrow_view
            int q = 0; while (q < ncopy && !(cbase[q] == base && ckey[q][0] == tl && ckey[q][1] == nl && ckey[q][2] == ts && ckey[q][3] == nsh)) q++;   // views of one real subresource share one copy
            id<MTLTexture> snap = q < ncopy ? csnap[q] : nil; int fresh = !snap;
            if (!snap && ncopy == 4) { RED_ONCE(222, "same-pass feedback sampling: a draw samples more than 4 of the subresources it writes (shader %s); the rest are left as is", fs->key); continue; }   // fb_snap_shape 只有 4 格
            if (!snap) {   // first view of this subresource in the draw: copy it (copies of other subresources go to other slots)
                snap = fb_snap_shape(tt == MTLTextureType2D ? MTLTextureType2D : MTLTextureType2DArray, base.pixelFormat, base.width, base.height, tl, nl, nsh, ncopy); if (!snap) continue;
                if (g_enc) rp_end();
                id<MTL4ComputeCommandEncoder> e = blit();
                for (NSUInteger l = 0; l < nl; l++) {
                    NSUInteger w = mip_extent(base.width, tl + l), h = mip_extent(base.height, tl + l);
                    for (NSUInteger s = 0; s < nsh; s++) enc_b_copy_texture(e, base, ts + s, tl + l, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, 1), snap, s, l, MTLOriginMake(0, 0, 0));
                    g_fb_bytes += (uint64_t)w * h * nsh * (uint64_t)MAX(mtl_pf_bytes(base.pixelFormat), 1u); }
                cbase[ncopy] = base; csnap[ncopy] = snap; ckey[ncopy][0] = tl; ckey[ncopy][1] = nl; ckey[ncopy][2] = ts; ckey[ncopy][3] = nsh; ncopy++; g_fb_count++; }   // g_fb_count: ④ copies (one per real subresource and draw)
            MTLTextureType stp = tt == MTLTextureType2D ? MTLTextureType2D : vt;   // the view the draw needs (cube / cube array on the snapshot's 2D array storage)
            id<MTLTexture> use = fb_narrow_view(snap, t, stp, 0, nl, 0, nsh);
            if (!use) { RED_ONCE(81, "same-pass feedback sampling: cannot create the snapshot view (format %lu type %lu); left as is", (unsigned long)t.pixelFormat, (unsigned long)stp); continue; }
            if (g_fb_use[g_fb_n] && g_fb_use[g_fb_n] != use) defer_obj_unref(g_fb_use[g_fb_n]);
            g_fb_src[g_fb_n] = t; g_fb_use[g_fb_n] = use; g_fb_rid[g_fb_n] = use.gpuResourceID._impl; g_fb_n++;
            if (fresh && (g_fb_count == 1 || g_fb_count == 10 || g_fb_count == 1000 || g_fb_count % 100000 == 0))
                MLOG("same-pass feedback sampling: snapshot #%llu (frame %llu pass %llu, shader %s slot %d samples attachment %d ser=%llu %lux%lu levels %lu layers %lu format %lu)", (unsigned long long)g_fb_count, (unsigned long long)atomic_load(&g_cur_frame), g_stat_pass + !g_enc,
                     fs->key, b->reg, k, (unsigned long long)ser, (unsigned long)mip_extent(base.width, tl), (unsigned long)mip_extent(base.height, tl), (unsigned long)nl, (unsigned long)nsh, (unsigned long)base.pixelFormat);
            PD("N %llu same-pass feedback sampling: attachment %d ser=%llu level %d layer %d copied into a snapshot; this draw samples the snapshot", g_stat_pass + !g_enc, k, (unsigned long long)ser, lv, sl);
        } }
    if (g_fb_n == FB_SUB_MAX) RED_ONCE(223, "same-pass feedback sampling: a draw used all %d substitutions (shader %s); any further binding is left as is", FB_SUB_MAX, fs->key);
    if (g_fb_n) { g_fb_seq = g_draw_seq; args_dirty_all(); g_fb_rebind = 1; }
}
