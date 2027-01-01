// Clears inside an open pass: partial channel masks, scissors, depth / stencil.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Clears a load action cannot express ----------
// A colour clear issued inside an open render pass, with a partial channel mask or with a scissor smaller than the target, and a depth / stencil clear with a scissor inside an
// open pass (Tears of the Kingdom issues all of them) are drawn as one triangle over the whole pass in the render encoder. It writes the clear value into the masked channels of
// that attachment, or the depth / the stencil bits of the clear's write mask, inside the scissor, with the depth test ALWAYS and no visibility counting. The value is read from
// the frame arena through the triangle's own argument tables (the draws' g_vt / g_ft are put back after it), so the pipelines depend only on the pass formats, the slot and the
// mask. Clears the load action expresses keep it. Adapted from MacNativeGames' clear_quad / clear_ds_quad (github.com/ly05010419/MacNativeGames, MIT).
// vertex clr_vs (the triangle, depth from buffer 0) and fragment clr_fs_<kind>_<slot> (colour slot `slot` of type float / uint / int from buffer 0): one fixed library for the 24 clears and the panel backing
//   (registered helper, nvn_helper.h: offline library in the pack, otherwise built in the background at session start, not on the submit thread)
#define CLR_FS(ty, k, s) "struct O" #k "_" #s " { " #ty "4 c [[color(" #s ")]]; };\nfragment O" #k "_" #s " clr_fs_" #k "_" #s "(device const " #ty "4 *v [[buffer(0)]]) { O" #k "_" #s " o; o.c = v[0]; return o; }\n"
#define CLR_FS8(ty, k) CLR_FS(ty, k, 0) CLR_FS(ty, k, 1) CLR_FS(ty, k, 2) CLR_FS(ty, k, 3) CLR_FS(ty, k, 4) CLR_FS(ty, k, 5) CLR_FS(ty, k, 6) CLR_FS(ty, k, 7)
static const char k_clr_msl[] = "#include <metal_stdlib>\nusing namespace metal;\nstruct V { float4 p [[position]]; };\n"
    "vertex V clr_vs(uint i [[vertex_id]], device const float *z [[buffer(0)]]) { V o; o.p = float4(float2(float((i << 1) & 2), float(i & 2)) * 2.0 - 1.0, z[0], 1.0); return o; }\n"
    CLR_FS8(float, 0) CLR_FS8(uint, 1) CLR_FS8(int, 2)
    "fragment float4 panel_backing(V i [[stage_in]], device const float4 *v [[buffer(0)]],"
    " texture2d<float, access::read> back [[texture(0)]]) { "
    "float a=smoothstep(v[0].x,v[0].y,abs(v[0].z-i.p.x)); "
    "return float4(back.read(uint2(i.p.xy)).rgb,1.0f-a); }\n";
#undef CLR_FS8
#undef CLR_FS
S2A_HELPER(h_clr, "clr", k_clr_msl);
static id<MTLLibrary> clr_lib(void) {
    static int failed; if (failed) return nil;
    NSError *e = nil; id<MTLLibrary> lib = s2a_helper_lib(&h_clr, g_dev, &e);
    if (!lib) { failed = 1; MLOG("【红】 clear-triangle shader library failed: %s", e.localizedDescription.UTF8String); }
    return lib;
}
typedef struct { int32_t slot, kind, mask; uint32_t cfmt[8], dfmt, sfmt, samples, dim; } clr_key;   // slot -1: a depth / stencil clear (no fragment function)
static id<MTLRenderPipelineState> clr_pso(const clr_key *k) {
    static NSMutableDictionary<NSData *, id<MTLRenderPipelineState>> *cache; if (!cache) cache = [NSMutableDictionary dictionary];
    NSData *kd = [NSData dataWithBytes:k length:sizeof *k]; id<MTLRenderPipelineState> ps = cache[kd]; if (ps) return ps;
    id<MTLLibrary> lib = clr_lib(); if (!lib) return nil;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"clr_vs"];
    if (k->slot >= 0) {
        NSString *name = k->dim == 2 ? @"panel_backing" : [NSString stringWithFormat:@"clr_fs_%d_%d", k->kind, k->slot];
        d.fragmentFunction = [lib newFunctionWithName:name];
        if (!d.fragmentFunction) { MLOG("【红】 clear-triangle function unavailable: %s", name.UTF8String); return nil; }
    }
    for (int i = 0; i < 8; i++) if (k->cfmt[i]) { d.colorAttachments[i].pixelFormat = (MTLPixelFormat)k->cfmt[i]; d.colorAttachments[i].writeMask = MTLColorWriteMaskNone; }   // the other attachments stay as they are
    if (k->slot >= 0) d.colorAttachments[k->slot].writeMask = mtl_color_write_mask((MTLPixelFormat)k->cfmt[k->slot], (uint32_t)k->mask);
    if (k->dim) {
        MTLRenderPipelineColorAttachmentDescriptor *ca=d.colorAttachments[0];
        ca.blendingEnabled=YES;
        ca.sourceRGBBlendFactor=k->dim==2 ? MTLBlendFactorSourceAlpha : MTLBlendFactorZero;
        ca.destinationRGBBlendFactor=MTLBlendFactorOneMinusSourceAlpha;
    }
    d.depthAttachmentPixelFormat = (MTLPixelFormat)k->dfmt; d.stencilAttachmentPixelFormat = (MTLPixelFormat)k->sfmt; d.rasterSampleCount = k->samples ? k->samples : 1;
    NSError *e = nil; ps = px_rps(d, &e);
    if (!ps) { static int n; if (n++ < 4) MLOG("【红】 cannot create the clear-triangle pipeline (slot %d color format %u depth %u stencil %u samples %u): %s; this clear is skipped", k->slot, k->slot >= 0 ? k->cfmt[k->slot] : 0, k->dfmt, k->sfmt, k->samples, e.localizedDescription.UTF8String); return nil; }
    cache[kd] = ps; return ps;
}
static id<MTLDepthStencilState> clr_dss(int dw, unsigned sm) {   // depth ALWAYS, written when dw; stencil ALWAYS → REPLACE through write mask sm (no stencil test when 0)
    static id<MTLDepthStencilState> c[2][256];
    if (c[dw][sm]) return c[dw][sm];
    MTLDepthStencilDescriptor *d = [MTLDepthStencilDescriptor new]; d.depthCompareFunction = MTLCompareFunctionAlways; d.depthWriteEnabled = dw != 0;
    if (sm) { MTLStencilDescriptor *st = [MTLStencilDescriptor new]; st.stencilCompareFunction = MTLCompareFunctionAlways; st.stencilFailureOperation = st.depthFailureOperation = MTLStencilOperationKeep;
        st.depthStencilPassOperation = MTLStencilOperationReplace; st.readMask = 0xff; st.writeMask = sm; d.frontFaceStencil = d.backFaceStencil = st; }
    return c[dw][sm] = [g_dev newDepthStencilStateWithDescriptor:d];
}
// S2Arm widen: a scissored clear's x range on attachment t in its storage (Ryujinx scales a clear's scissor by the target's scale, DrawManager.Clear; the generic mode maps it
// as ScaleK, WidenRenderer.Clear): the game's x through s2a_widen_map_x, which leaves a target that is not widened as it is.
//   On level lv the x is in that level's texels: mapped in level-0 texels, the start rounded down and the end up, so a whole game level is the whole widened level
//   (11-02 Mario Party: a bloom mip chain cleared and drawn level by level, 288 of 352 columns on level 1; the right strip of every level kept old memory, sampled as coloured blocks)
static void wd_clear_x(const tex_t *t, unsigned lv, long *x0, long *x1) {
    if (g_wd <= 0 || !t) return;
    long u = 1L << lv, a = s2a_widen_map_x((uint32_t)t->serial, (int)(*x0 * u)), b = s2a_widen_map_x((uint32_t)t->serial, (int)(*x1 * u));
    *x0 = a / u; *x1 = (b + u - 1) / u;
}
// The same for y on a target the narrower screen made taller (core height ÷ game height, as copy_t2t maps a copy's rows): the start rounds down, the end up, so every row the game's
//   rectangle touches is cleared. Before this only x was mapped and a scissored clear of a taller target left its added bands above and below with old content (audit P1-79)
static void wd_clear_y(const tex_t *t, long *y0, long *y1) {
    if (g_wd <= 0 || !t || !t->d.height) return;
    hl_mutex_lock(&g_wd_mu); long gh = (long)t->d.height, th = (long)wd_tex_h(t); pthread_mutex_unlock(&g_wd_mu);
    if (th <= gh) return;
    *y0 = *y0 * th / gh; *y1 = (*y1 * th + gh - 1) / gh;
}
static unsigned rt_level(const tex_t *t) {   // the mip level the open pass renders attachment t at
    if (t && t == R.rt.depth) return R.rt.has_dview && R.rt.dview.set_levels ? R.rt.dview.base_level : 0;
    for (int i = 0; i < R.rt.n && i < 8; i++) if (t && R.rt.color[i] == t) return R.rt.has_cview[i] && R.rt.cview[i].set_levels ? R.rt.cview[i].base_level : 0;
    return 0;
}
static int clr_scissor(MTLScissorRect *sc, const tex_t *t) {   // the clear's scissor in the open pass on attachment t, clamped as for draws; 0 = empty
    NSUInteger tw = g_pass.tw, th = g_pass.th; *sc = (MTLScissorRect){0, 0, tw, th};
    if (!R.has_sc) return tw && th;
    long x0 = R.sc.x < 0 ? 0 : R.sc.x, y0 = R.sc.y < 0 ? 0 : R.sc.y, x1 = (long)R.sc.x + R.sc.w, y1 = (long)R.sc.y + R.sc.h;
    wd_clear_x(t, rt_level(t), &x0, &x1); wd_clear_y(t, &y0, &y1);
    if (!rs_xy_one(g_pass.rs)) { long w_ = x1 - x0, h_ = y1 - y0; rs_rect(g_pass.rs, &x0, &y0, &w_, &h_); x1 = x0 + w_; y1 = y0 + h_; }   // S2Arm internal resolution: canvas → storage
    if (x1 > (long)tw) x1 = (long)tw; if (y1 > (long)th) y1 = (long)th;
    if (x1 <= x0 || y1 <= y0) return 0;
    *sc = (MTLScissorRect){(NSUInteger)x0, (NSUInteger)y0, (NSUInteger)(x1 - x0), (NSUInteger)(y1 - y0)}; return 1;
}
static void clr_strip(id en, id<MTLRenderPipelineState> ps, id<MTLDepthStencilState> ds, MTLScissorRect sc, NSUInteger width, NSUInteger height, const uint32_t val[4], float z, uint32_t sref, id<MTLTexture> back) {
    static id vt, ft;
    if (!ft) { NSError *e = nil;
        vt = rec_table(tab_new(1, 0, 0, &e)); ft = vt ? rec_table(tab_new(1, 0, 0, &e)) : nil;
        if (!ft) { vt = nil; static int n; if (!n++) MLOG("【红】 cannot create the clear-triangle argument table: %s; this clear is skipped", e.localizedDescription.UTF8String); return; } }
    id<MTLBuffer> b; size_t o = arena_alloc(32, &b); uint8_t *p = (uint8_t *)b.contents + o; memcpy(p, val, 16); memcpy(p + 16, &z, 4);   // colour at 0, depth at 16
    static id strip;
    if (back) {
        if (!strip) {
            NSError *error=nil;
            strip=rec_table(tab_new(1,1,0,&error));
            if (!strip) return;
        }
        tab_tex(strip,back,0);
    }
    id frag=back?strip:ft;
    tab_buf(frag, b, o, 0); tab_buf(vt, b, o + 16, 0);
    enc_r_table(en, vt, MTLRenderStageVertex); enc_r_table(en, frag, MTLRenderStageFragment);
    enc_r_pso(en, ps); g_enc_pso = nil; enc_r_dss(en, ds); g_enc_dss = nil;   // the next draw sets its own again
    if (g_enc_vis) { enc_r_visibility(en, MTLVisibilityResultModeDisabled, 0); g_enc_vis = 0; }   // not counted by an occlusion query; the next counted draw turns counting back on
    enc_r_viewport(en, (MTLViewport){0, 0, (double)width, (double)height, 0, 1}); enc_r_scissor(en, sc);
    enc_r_cull(en, MTLCullModeNone); enc_r_fill(en, MTLTriangleFillModeFill); enc_r_depth_bias(en, 0, 0, 0); enc_r_depth_clip(en, YES); enc_r_stencil_ref(en, sref, sref); g_ed.ok = 0;
    // 11-07 鬼灭快速移动地面黑洞：这次编码的写由调用方记——遍内的跟着 clr_note（只记清到的那张），clear_tex_tri 是自己的遍。走 udc_encode 的保守分支会把本遍
    //   每张附件都记「写过」，前瞻证明不写、没读入的（lskip）随之遍末写回未定义的片上内容（满屏起页清条带在 draw() 精确记账之前，正好落在这条分支）
    g_udc_precise = 1;
    enc_r_draw(en, MTLPrimitiveTypeTriangle, 0, 3);
    enc_r_table(en, g_vt, MTLRenderStageVertex); enc_r_table(en, g_ft, MTLRenderStageFragment);
}
static void clr_tri(id<MTL4RenderCommandEncoder> en, id<MTLRenderPipelineState> ps, id<MTLDepthStencilState> ds, MTLScissorRect sc, NSUInteger width, NSUInteger height, const uint32_t val[4], float z, uint32_t sref) {
    clr_strip(en,ps,ds,sc,width,height,val,z,sref,nil);
}
static void clear_tex_tri(const p_clear_tex *c, id<MTLTexture> t, unsigned level, unsigned layer) {
    NSUInteger w = MAX(t.width >> level, 1u), h = MAX(t.height >> level, 1u);
    int nz = c->r.depth ? c->r.depth : 1;
    clr_key k = {0}; k.kind = pf_int_kind(t.pixelFormat); k.mask = c->mask & 0xf; k.cfmt[0] = (uint32_t)t.pixelFormat; k.samples = 1;
    id<MTLRenderPipelineState> ps = clr_pso(&k); id<MTLDepthStencilState> ds = clr_dss(0, 0); if (!ps || !ds) return;
    uint32_t v[4];
    for (int i = 0; i < 4; i++) {
        double n = c->value_type == CLEAR_TEX_UINT ? (double)c->c.u[i] : c->value_type == CLEAR_TEX_INT ? (double)c->c.i[i] : (double)c->c.f[i];   // #323 的三种清除值（float / int / uint），double 精确表示全部 32 位整数
        if (k.kind == 1) v[i] = !(n > 0) ? 0 : n >= UINT32_MAX ? UINT32_MAX : (uint32_t)n;
        else if (k.kind == 2) { int32_t si = !(n == n) ? 0 : n >= INT32_MAX ? INT32_MAX : n <= INT32_MIN ? INT32_MIN : (int32_t)n; memcpy(&v[i], &si, 4); }
        else { float f = (float)n; memcpy(&v[i], &f, 4); }
    }
    if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    MTLScissorRect sc = {(NSUInteger)c->r.xoffset, (NSUInteger)c->r.yoffset, (NSUInteger)c->r.width, (NSUInteger)c->r.height};
    for (int z = 0; z < nz; z++) {
        MTL4RenderPassDescriptor *rp = pass_desc(); MTLRenderPassColorAttachmentDescriptor *a = rp.colorAttachments[0];
        a.texture = t; a.level = level; a.slice = layer + c->r.zoffset + z; a.loadAction = MTLLoadActionLoad; a.storeAction = MTLStoreActionStore;
        ser_gate(); id<MTL4RenderCommandEncoder> en = enc_r_begin(rp);
        clr_tri(en, ps, ds, sc, w, h, v, 0, 0); enc_r_end(en);
    }
    args_dirty_all(); g_pso_dirty = g_dss_dirty = 1;
}
static void clr_note(int slot, int depth, int stencil) {   // as udc_note_draw for a draw: the attachment was written (zero-source skip, unwritten-attachment store)
    if (slot >= 0 && R.rt.color[slot]) { zskip_del(R.rt.color[slot]->serial); g_zskip_cand_ok[slot] = 0; }
    for (int i = 0; i < g_nsd; i++) { sd_att *t = &g_sd[i];
        if ((t->depth == 0 && slot >= 0 && t->idx == slot) || (t->depth == 1 && depth) || (t->depth == 2 && stencil)) { if (t->lskip && !t->wrote) noload_witness(i, 2, 2); t->wrote = 1; t->wwhy = 2; } }
}
// A tiled surface may not contain an outer tile beyond the original
// overscan. Where the producer stops early, reveal the existing backing
// layer through a short ramp on alpha. Never stretch the last tile.
static void panel_finish_coverage(void) {
    typeof(g_tile_coverage) c=g_tile_coverage;
    g_tile_coverage.pass=0;
    if (c.pass!=g_pass.serial || c.draws<2 || !g_pass.cfmt[0] || g_pass.hd || g_pass.hs ||
        c.expanded!=g_pass.tw || !rs_xy_one(g_pass.rs) || g_pass.samples!=1 ||
        pf_int_kind((MTLPixelFormat)g_pass.cfmt[0])!=0 || !g_panel_underlay ||
        g_panel.frame!=g_wd_frame || g_panel_underlay.width!=c.expanded ||
        g_panel_underlay.height!=g_pass.th) return;
    unsigned cut[2]={0};
    unsigned span[2]={nvn_panel_backing_span(g_columns.w,c.w,c.expanded,-c.left,&cut[0]),
                      nvn_panel_backing_span(g_columns.w,c.w,c.expanded,c.right,&cut[1])};
    if (!(span[0] || span[1])) return;
    clr_key k={0}; k.mask=7;k.dim=2;k.samples=1;
    memcpy(k.cfmt,g_pass.cfmt,sizeof k.cfmt);
    id<MTLRenderPipelineState> ps=clr_pso(&k);
    id<MTLDepthStencilState> ds=clr_dss(0,0);
    if (!ps || !ds) return;
    if (g_panel_debug && !(g_wd_frame%120))
        MLOG("[panel] coverage strips %u %u on %u -> %u",span[0],span[1],c.w,c.expanded);
    for (int j=0;j<2;++j) if (span[j]) {
        float data[4]={(float)cut[j],(float)span[j],j?(float)c.expanded:0,0};
        uint32_t v[4]; memcpy(v,data,sizeof v);
        MTLScissorRect sc={j?c.expanded-span[j]:0,0,span[j],g_pass.th};
        clr_strip(g_enc,ps,ds,sc,g_pass.tw,g_pass.th,v,0,0,g_panel_underlay);
    }
    // This attachment already received the tile draws in this pass.
}
static uint64_t g_clr_tri[2];   // clears drawn as a triangle: colour, depth / stencil
static void clear_color_tri(const p_clear_color *c) {
    int slot = c->index, mask = c->mask & 0xf;
    if (!mask || slot < 0 || slot >= 8 || slot >= R.rt.n || !R.rt.color[slot]) return;
    mtk_pass_before_plain();
    id<MTL4RenderCommandEncoder> en = rp_begin();   // a clear outside a pass opens it as a draw would (pending clears land first)
    if (en && !g_pass.cfmt[slot] && g_enc_mode) { rp_end(); en = rp_begin(); }   // opened without this attachment (clear-only / TBDR modes): reopen with all of them
    if (!en) return;
    int at = slot;
    if (!g_pass.cfmt[at] && rt_dup_slot(&R.rt, slot))   // a slot attached twice is attached only once (rt_dup_slot): clear the first one
        for (int j = 0; j < slot; j++) { const tex_t *a = R.rt.color[j], *b = R.rt.color[slot]; if (!a || a->serial != b->serial || !g_pass.cfmt[j]) continue;
            const view_t *va = &R.rt.cview[j], *vb = &R.rt.cview[slot]; int ha = R.rt.has_cview[j], hb = R.rt.has_cview[slot];
            if ((ha && va->set_levels ? va->base_level : 0) == (hb && vb->set_levels ? vb->base_level : 0) && (ha && va->set_layers ? va->min_layer : 0) == (hb && vb->set_layers ? vb->min_layer : 0)) { at = j; break; } }
    if (!g_pass.cfmt[at]) { PD("c %llu color-clear triangle skipped: slot %d is not in this pass", g_stat_pass, slot); return; }
    MTLScissorRect sc; if (!clr_scissor(&sc, R.rt.color[slot])) { PD("c %llu color-clear triangle skipped: empty scissor slot %d", g_stat_pass, slot); return; }
    int kind = pf_int_kind((MTLPixelFormat)g_pass.cfmt[at]);
    clr_key k; memset(&k, 0, sizeof k); k.slot = at; k.kind = kind; k.mask = mask; memcpy(k.cfmt, g_pass.cfmt, sizeof k.cfmt); k.dfmt = g_pass.dfmt; k.sfmt = g_pass.sfmt; k.samples = g_pass.samples;
    id<MTLRenderPipelineState> ps = clr_pso(&k); id<MTLDepthStencilState> ds = clr_dss(0, 0); if (!ps || !ds) return;
    float rgba[4] = {c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3]};
    if (kind == 0 && g_wd > 0) {   // S2Arm widen: a scissored clear of the pure-2D world target also gets the sentinel alpha (fallback side-coverage sampling, widen_glue.inc wd_p2_clear_tri)
        const tex_t *t = R.rt.color[slot]; long gx0 = 0, gx1 = (long)t->d.width;
        if (R.has_sc) { gx0 = R.sc.x < 0 ? 0 : R.sc.x; gx1 = (long)R.sc.x + R.sc.w; if (gx1 > (long)t->d.width) gx1 = (long)t->d.width; }
        long cx0 = gx0, cx1 = gx1; wd_clear_x(t, rt_level(t), &cx0, &cx1);
        wd_p2_clear_tri(t, rgba, mask, sc, gx1 - gx0, cx1 - cx0);
    }
    uint32_t v[4];
    for (int i = 0; i < 4; i++) { float f = rgba[i]; int32_t si;   // integer attachments take the value converted, as a load-action clear does
        if (kind == 1) v[i] = f > 0 ? (f < 4294967040.f ? (uint32_t)f : 0xffffffffu) : 0;
        else if (kind == 2) { si = !(f == f) ? 0 : f >= 2147483520.f ? INT32_MAX : f <= -2147483648.f ? INT32_MIN : (int32_t)f; memcpy(&v[i], &si, 4); }
        else memcpy(&v[i], &f, 4); }
    mtk_pass_mark_plain();
    clr_tri(en, ps, ds, sc, g_pass.tw, g_pass.th, v, 0, 0); clr_note(at, 0, 0);
    {   // 同一张贴图另有一个槽经影子挂着（rtdup_attach）：清的是那张贴图，两处都清，影子与原槽在这几个通道上保持一致
        int root = at < 8 && g_rtdup[at].on ? g_rtdup[at].j : at;
        if (g_rtdup_n) for (int s2 = 0; s2 < R.rt.n && s2 < 8; s2++) if (s2 != at && g_pass.cfmt[s2] && (s2 == root || (g_rtdup[s2].on && g_rtdup[s2].j == root)) && pf_int_kind((MTLPixelFormat)g_pass.cfmt[s2]) == kind) {
            clr_key k2 = k; k2.slot = s2; id<MTLRenderPipelineState> ps2 = clr_pso(&k2); if (!ps2) continue;
            clr_tri(en, ps2, ds, sc, g_pass.tw, g_pass.th, v, 0, 0); clr_note(s2, 0, 0); }
    }
    if (!g_clr_tri[0]++) MLOG("mid-pass / partial-mask / partial-scissor color clear: drawn as a full-pass triangle (first case pass %llu slot %d mask %#x scissor %lu,%lu %lux%lu)", g_stat_pass, at, mask,
                              (unsigned long)sc.x, (unsigned long)sc.y, (unsigned long)sc.width, (unsigned long)sc.height);
    PD("c %llu color clear drawn as a triangle slot%d ser=%llu mask=%#x scissor=%lu,%lu,%lu,%lu color=%g,%g,%g,%g", g_stat_pass, at, (unsigned long long)R.rt.color[at]->serial, mask,
       (unsigned long)sc.x, (unsigned long)sc.y, (unsigned long)sc.width, (unsigned long)sc.height, c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3]);
}
// S2Arm widen: a 16:9 page starts at this draw (s2a_widen_page_sides): colour target 0's two side strips, full height, cleared to 0 before the draw, as the generic mode's ClearCols
static void wd_page_clear(id<MTL4RenderCommandEncoder> en) {
    int dim=g_panel_dim;g_panel_dim=0;
    int rows = g_wd_row_on; g_wd_side_on = g_wd_row_on = 0;   // 10-28 B06：窄屏加高的目标另清上下两条（行，整宽）
    if (!en || !g_pass.cfmt[0]) { RED_ONCE(110, "widen page side strips not cleared: colour target 0 is not in this pass"); return; }
    clr_key k; memset(&k, 0, sizeof k); k.slot = 0; k.kind = pf_int_kind((MTLPixelFormat)g_pass.cfmt[0]); k.mask = 0xf; memcpy(k.cfmt, g_pass.cfmt, sizeof k.cfmt); k.dfmt = g_pass.dfmt; k.sfmt = g_pass.sfmt; k.samples = g_pass.samples;
    if (dim) {
        if (k.kind) return;
        k.dim=1; k.mask=7;
    }
    id<MTLRenderPipelineState> ps = clr_pso(&k); id<MTLDepthStencilState> ds = clr_dss(0, 0); if (!ps || !ds) return;
    uint32_t v[4] = {0};
    if (k.dim) { float alpha=.45f; memcpy(&v[3],&alpha,sizeof alpha); }
    for (int i = 0; i < 4; i += 2) {
        long x0 = g_wd_sides[i] < 0 ? 0 : g_wd_sides[i], x1 = g_wd_sides[i + 1];
        if (!rs_xy_one(g_pass.rs)) { long y_ = 0, w_ = x1 - x0, h_ = 1; rs_rect(g_pass.rs, &x0, &y_, &w_, &h_); x1 = x0 + w_; }   // S2Arm internal resolution: the core's canvas columns → storage
        if (x1 > (long)g_pass.tw) x1 = (long)g_pass.tw;
        if (x1 > x0) clr_tri(en, ps, ds, (MTLScissorRect){(NSUInteger)x0, 0, (NSUInteger)(x1 - x0), g_pass.th}, g_pass.tw, g_pass.th, v, 0, 0);
    }
    for (int i = 0; rows && i < 4; i += 2) {
        long y0 = g_wd_rows[i] < 0 ? 0 : g_wd_rows[i], y1 = g_wd_rows[i + 1];
        if (!rs_xy_one(g_pass.rs)) { long x_ = 0, w_ = 1, h_ = y1 - y0; rs_rect(g_pass.rs, &x_, &y0, &w_, &h_); y1 = y0 + h_; }   // S2Arm internal resolution: canvas rows → storage
        if (y1 > (long)g_pass.th) y1 = (long)g_pass.th;
        if (y1 > y0) clr_tri(en, ps, ds, (MTLScissorRect){0, (NSUInteger)y0, g_pass.tw, (NSUInteger)(y1 - y0)}, g_pass.tw, g_pass.th, v, 0, 0);
    }
    clr_note(0, 0, 0);
}
// S2Arm widen: seed a widened snapshot target from its widened source inside the already-open render pass (no rp_end / blit / ubd_flush).
//   Source and target share the canvas, not always the storage: with internal resolution (S2A_RES_SCALE 1.5) the swapchain target is 1920×1350 while the
//   snapshot source 976 stays 1280×900 (12-23 Frostpunk Duo save, day 16). Each target pixel reads the source texel at the same canvas position (nearest).
static void wd_preblit_draw(id en, id<MTLTexture> sm) {
    if (!en || !sm || !g_pass.cfmt[0] || pf_int_kind((MTLPixelFormat)g_pass.cfmt[0]) != 0 || fmt_int_or_ds(sm.pixelFormat)) return;
    static id<MTLFunction> vf, ff; static id tab; static NSMutableDictionary<NSData *, id<MTLRenderPipelineState>> *psos; static int failed;
    if (failed) return;
    if (!vf) {
        static const char *src =
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "struct wd_pb_v { float4 p [[position]]; float2 uv; };\n"
            "vertex wd_pb_v wd_pb_vs(uint id [[vertex_id]]) { float2 q = float2(id == 1 ? 3.f : -1.f, id == 2 ? 3.f : -1.f); wd_pb_v o; o.p = float4(q, 0.f, 1.f); o.uv = float2(q.x * .5f + .5f, .5f - q.y * .5f); return o; }\n"
            "fragment float4 wd_pb_fs(wd_pb_v i [[stage_in]], texture2d<float> t [[texture(0)]]) { uint2 s = uint2(t.get_width(), t.get_height()); return t.read(min(uint2(i.uv * float2(s)), s - 1)); }\n";
        NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:@(src) options:nil error:&e];
        vf = [lib newFunctionWithName:@"wd_pb_vs"]; ff = [lib newFunctionWithName:@"wd_pb_fs"];
        tab = vf && ff ? rec_table(tab_new(0, 1, 0, &e)) : nil;
        if (!tab) { failed = 1; MLOG("【红】 widen preblit: cannot build shader/table: %s", e.localizedDescription.UTF8String); return; }
        psos = [NSMutableDictionary dictionary];
    }
    clr_key k; memset(&k, 0, sizeof k); k.slot = 0; k.kind = 0; k.mask = 0xf; memcpy(k.cfmt, g_pass.cfmt, sizeof k.cfmt); k.dfmt = g_pass.dfmt; k.sfmt = g_pass.sfmt; k.samples = g_pass.samples;
    NSData *kd = [NSData dataWithBytes:&k length:sizeof k];
    id<MTLRenderPipelineState> ps = psos[kd];
    if (!ps) {
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = vf; d.fragmentFunction = ff; d.rasterSampleCount = g_pass.samples ? g_pass.samples : 1;
        for (int i = 0; i < 8; i++) if (g_pass.cfmt[i]) { d.colorAttachments[i].pixelFormat = (MTLPixelFormat)g_pass.cfmt[i]; d.colorAttachments[i].writeMask = i == 0 ? MTLColorWriteMaskAll : MTLColorWriteMaskNone; }
        if (g_pass.dfmt) d.depthAttachmentPixelFormat = (MTLPixelFormat)g_pass.dfmt;
        if (g_pass.sfmt) d.stencilAttachmentPixelFormat = (MTLPixelFormat)g_pass.sfmt;
        NSError *e = nil; ps = px_rps(d, &e);
        if (!ps) return;
        psos[kd] = ps;
    }
    id<MTLDepthStencilState> ds = clr_dss(0, 0); if (!ds) return;
    tab_tex(tab, sm, 0);
    enc_r_table(en, tab, MTLRenderStageFragment);
    enc_r_pso(en, ps); g_enc_pso = nil; enc_r_dss(en, ds); g_enc_dss = nil;
    if (g_enc_vis) { enc_r_visibility(en, MTLVisibilityResultModeDisabled, 0); g_enc_vis = 0; }
    enc_r_viewport(en, (MTLViewport){0, 0, (double)g_pass.tw, (double)g_pass.th, 0, 1});
    enc_r_scissor(en, (MTLScissorRect){0, 0, g_pass.tw, g_pass.th});
    enc_r_cull(en, MTLCullModeNone); enc_r_fill(en, MTLTriangleFillModeFill); enc_r_depth_bias(en, 0, 0, 0); enc_r_depth_clip(en, YES);
    g_ed.ok = 0;
    g_udc_precise = 1;
    enc_r_draw(en, MTLPrimitiveTypeTriangle, 0, 3);
    enc_r_table(en, g_ft, MTLRenderStageFragment);
    clr_note(0, 0, 0);
}
// S2Arm widen: write the fallback sentinel (black, alpha WD_P2_DA) into the two side bands of colour target 0 (widen_glue.inc wd_p2_want_self), as wd_page_clear does its strips
static void wd_p2_self_clear(id en, const uint32_t r5[5]) {
    if (!en || !g_pass.cfmt[0] || pf_int_kind((MTLPixelFormat)g_pass.cfmt[0]) != 0) return;
    clr_key k; memset(&k, 0, sizeof k); k.slot = 0; k.kind = 0; k.mask = 0xf; memcpy(k.cfmt, g_pass.cfmt, sizeof k.cfmt); k.dfmt = g_pass.dfmt; k.sfmt = g_pass.sfmt; k.samples = g_pass.samples;
    id<MTLRenderPipelineState> ps = clr_pso(&k); id<MTLDepthStencilState> ds = clr_dss(0, 0); if (!ps || !ds) return;
    float f[4] = {0, 0, 0, (float)WD_P2_DA}; uint32_t v[4]; memcpy(v, f, sizeof v);
    uint32_t xs[2] = {r5[0], r5[0] + r5[1] - r5[4]};
    for (int i = 0; i < 2; i++) { NSUInteger x = xs[i], w = r5[4], y = r5[2], h = r5[3];
        if (x >= g_pass.tw || y >= g_pass.th) continue; if (x + w > g_pass.tw) w = g_pass.tw - x; if (y + h > g_pass.th) h = g_pass.th - y;
        clr_tri(en, ps, ds, (MTLScissorRect){x, y, w, h}, g_pass.tw, g_pass.th, v, 0, 0); }
    clr_note(0, 0, 0);
}
static void clear_ds_tri(const p_clear_ds *c) {
    unsigned want_s = (unsigned)c->stencil_mask & 0xff;
    if (!c->depth_mask && !want_s) return;
    mtk_pass_before_plain();
    id<MTL4RenderCommandEncoder> en = rp_begin();
    if (en && g_enc_mode && ((c->depth_mask && !g_pass.hd) || (want_s && !g_pass.hs))) { rp_end(); en = rp_begin(); }   // opened without the depth or stencil plane (TBDR lookahead): reopen with all attachments
    if (!en) return;
    int dw = c->depth_mask && g_pass.hd; unsigned sm = g_pass.hs ? want_s : 0;
    if (!dw && !sm) return;
    MTLScissorRect sc; if (!clr_scissor(&sc, R.rt.depth)) { PD("c %llu depth-stencil clear triangle skipped: empty scissor", g_stat_pass); return; }
    clr_key k; memset(&k, 0, sizeof k); k.slot = -1; memcpy(k.cfmt, g_pass.cfmt, sizeof k.cfmt); k.dfmt = g_pass.dfmt; k.sfmt = g_pass.sfmt; k.samples = g_pass.samples;
    id<MTLRenderPipelineState> ps = clr_pso(&k); id<MTLDepthStencilState> ds = clr_dss(dw, sm); if (!ps || !ds) return;
    float z = c->depth > 0 ? (c->depth < 1 ? c->depth : 1) : 0;   // as clearDepth: within [0, 1] (NaN → 0)
    const uint32_t v[4] = {0};
    mtk_pass_mark_plain();
    clr_tri(en, ps, ds, sc, g_pass.tw, g_pass.th, v, z, (uint32_t)c->stencil & 0xff); clr_note(-1, dw, sm != 0);
    if (!g_clr_tri[1]++) MLOG("mid-pass scissored depth-stencil clear: drawn as a full-pass triangle (first case pass %llu depth %d stencil mask %#x scissor %lu,%lu %lux%lu)", g_stat_pass, dw, sm,
                              (unsigned long)sc.x, (unsigned long)sc.y, (unsigned long)sc.width, (unsigned long)sc.height);
    PD("c %llu depth-stencil clear drawn as a triangle ser=%llu depth=%g(%d) stencil=%d mask=%#x scissor=%lu,%lu,%lu,%lu", g_stat_pass, R.rt.depth ? (unsigned long long)R.rt.depth->serial : 0ull, z, dw, c->stencil, sm,
       (unsigned long)sc.x, (unsigned long)sc.y, (unsigned long)sc.width, (unsigned long)sc.height);
}

static void xq_unwind_push(const uint8_t *p);   // nvn_xqueue.inc
