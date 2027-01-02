// Texture / sampler ID → object: registration, the view cache, format and type fits, buffer textures.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Descriptor pool: texture ID / sampler ID → object ----------
// At registration the whole texture object is snapshotted (NVN semantics: the descriptor has been written into the pool); view: the MTLTexture for that ID (a view or the base texture, held via CFBridgingRetain) and the serial-table / guest-write generations at the time it was obtained
typedef struct { tex_t t; int ok; view_t v; int has_v; void *view; uint64_t view_id, view_rid, view_ser, view_dirty, view_ep; int view_pkg;   // view_pkg: CPU-written (packaged); only those depend on guest writes (view_dirty)
                 uint32_t view_pf; uint8_t view_tt;                         // view's pixel format / texture type, read once when it is set (the P1-20 probe compares them per binding without a message send)
                 uint8_t was_seen;                                         // recently read before re-registration (keeps priority on immediate reload)
                 uint8_t view_tbu;                                          // view is a texture buffer at a pool offset off the linear-texture alignment (the only kind tba_copy copies), read once when it is set
                 void *alt, *alt_of; uint64_t alt_rid; uint8_t alt_type;   // alt: compatible view used when the shader's declared type differs from view (tex_fit), alt_of = the view it was built from
                 void *t3, *t3_of; uint64_t t3_rid, t3_made;                 // t3: a 3D texture of its own holding a copy, for 3D slots holding this 2D texture (tex3d_prepare, #674); t3_of = the view copied, t3_made = frame of the copy + 1.
                 //   Its own slot, not alt (#2685): a texture read both through a 3D slot and as another type made each draw throw away the other's object, so the 3D copy was made again,
                 //   with a copy that ended the render pass, about 1,800 times a frame on a map page (a 4x4 placeholder; 6,000 render passes a frame, 1–5 s a frame)
                 void *ar, *ar_of; uint64_t ar_rid;                         // ar: the alpha-from-red view for the profile's alpha_from_red shaders (tex_alpha_red), ar_of = the view it was built from
                 void *im, *im_of; uint64_t im_rid; uint8_t im_buf;                         // im: the view an image slot reads in the shader's pixel class (img_fit), im_of = the view it was built from; im_buf: im is a texture-buffer view (made over the pool buffer, res_add'ed), set where im is made
                 uint8_t tt1, gone, cached;   // tt1: Metal texture type + 1 a pool walk found here (0 = not looked; pool_gpu skips the ID in tables of another type); gone: its memory pool was finalized (treg_drop_pool_views), until registered again; cached: may hold a view (the suffix of the serial chain)
                 int ser_next, ser_prev;   // ID + 1 links. The head stores the negated tail link in ser_prev.
                 uint64_t used;
                 uint64_t rd_ns;   // when a shader last read this ID through a pool table (pool_seen_scan: the read bitmap is taken and cleared at each submission)
                 uint32_t hot_f;   // frame + 1 in which was_seen was spent on making this texture (0: not): registered again before a marked frame could show a read, it keeps the priority (pool_mark_blind)
                 uint8_t px; } treg_t;   // px: 1 = its table entries hold a tail-mip stand-in (tex_idle_reclaim), 2 = a shader read the stand-in (a miss) and the texture is being made again   // used: g_fence + 1 when a binding last resolved this ID (tex_fast / tex_fast_rid / tex_by_id_ptr); tex_idle_reclaim lets go of the textures idle longest
static treg_t *g_treg; static int g_ntreg;
// Texture serial → the IDs registered with it (ok): the first ID + 1 here, the rest chained through ser_next / ser_prev. Exactly the IDs with ok set (linked where ok and t change:
//   nvn_be_reg_tex, nvn_be_unreg_tex_range). A finalized texture's IDs are found by its serial (treg_sweep_gone, alias_dead_views): those passes walked the whole registry, about
//   33,000 IDs in Ocarina of Time, at every submission where a texture had been finalized (11-07 E1 on device: 11% of its submit CPU, 39% of Donkey Kong's). Under g_rmu
static nvn_hmap g_treg_ser = {.klen = 8};
static uint64_t g_treg_ser_walk;   // IDs looked at by serial (treg_sweep_gone, alias_dead_views): the work grows with the finalized textures' IDs, not with the registry (t_nvn_treg_sweep)
// Under g_rmu keep the IDs that may own cached views at the end of each serial chain.
// The head stores -(tail ID + 1) in its unused prev link. Forward walks still see every
// registration in the chain. A sweep starts at the tail and stops at the first untouched ID.
// Dropping a view in other walks can leave an empty candidate until the next sweep or
// re-registration. Clearing its flag in the middle would hide earlier owners from the sweep.
static void treg_ser_link(int id_) {
    treg_t *r = &g_treg[id_];
    int link = id_ + 1;
    int h = (int)(uintptr_t)nvn_hm_put(&g_treg_ser, &r->t.serial, (void *)(uintptr_t)link);
    r->ser_prev = h ? g_treg[h - 1].ser_prev : -link;
    r->ser_next = h;
    if (h) g_treg[h - 1].ser_prev = link;
}
static void treg_ser_unlink(int id_) {
    treg_t *r = &g_treg[id_];
    int prev = r->ser_prev, next = r->ser_next;
    if (next) g_treg[next - 1].ser_prev = prev;
    if (prev < 0) {
        if (next) nvn_hm_put(&g_treg_ser, &r->t.serial, (void *)(uintptr_t)next);
        else nvn_hm_del(&g_treg_ser, &r->t.serial);
    } else {
        g_treg[prev - 1].ser_next = next;
        if (!next) {
            int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &r->t.serial);
            g_treg[h - 1].ser_prev = -prev;
        }
    }
    r->ser_next = r->ser_prev = 0;
    r->cached = 0;
}
// Read once under g_rmu. DM_NVN_TREG_CACHED_IDS=0 keeps the full walk for same-build comparisons.
static int treg_cache_on(void) {
    static int enabled = -1;
    if (enabled < 0) { const char *v = getenv("DM_NVN_TREG_CACHED_IDS"); enabled = !(v && !strcmp(v, "0")); }
    return enabled;
}
static void treg_note_cached(treg_t *r) {
    if (!r->ok || r->cached || !treg_cache_on()) return;
    r->cached = 1;
    int next = r->ser_next;
    if (!next || g_treg[next - 1].cached) return;   // already at the suffix boundary
    int link = (int)(r - g_treg) + 1, prev = r->ser_prev, tail;
    if (prev < 0) {
        tail = -prev;
        nvn_hm_put(&g_treg_ser, &r->t.serial, (void *)(uintptr_t)next);
        g_treg[next - 1].ser_prev = -link;
    } else {
        int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &r->t.serial);
        tail = -g_treg[h - 1].ser_prev;
        g_treg[h - 1].ser_prev = -link;
        g_treg[prev - 1].ser_next = next;
        g_treg[next - 1].ser_prev = prev;
    }
    g_treg[tail - 1].ser_next = link;
    r->ser_prev = tail;
    r->ser_next = 0;
}
static void *treg_retain_view(treg_t *r, id view) {
    if (view) treg_note_cached(r);
    return (void *)CFBridgingRetain(view);
}
static int serial_pool_named(uint64_t ser) {   // g_rmu held: a live registration (storage not finalized, gone = 0) names this serial
    for (int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &ser); h; h = g_treg[h - 1].ser_next) if (!g_treg[h - 1].gone) return 1;
    return 0;
}
static void pool_held_check(uint64_t ser) {   // no lock held: a pool-held finalized serial no live registration names any more goes for good
    if (!ser) return;
    hl_mutex_lock(&g_smu); int held = nvn_hm_get(&g_pool_held, &ser) != NULL; pthread_mutex_unlock(&g_smu);
    if (!held) return;
    rmu_lock(); int named = serial_pool_named(ser); rmu_unlock();
    if (named) return;
    hl_mutex_lock(&g_smu); nvn_hm_del(&g_pool_held, &ser); pthread_mutex_unlock(&g_smu);
    tex_final_drop(ser);
}
// Lock-free copy of texture ID → serial (the replay hot path only needs the serial: store lookahead index, binding set of the clear-only hoist): texture IDs are 20 bits, fixed 1M entries (BSS, only touched pages are used),
// release write at registration, relaxed atomic read on the reader side, without entering g_rmu (the former h_ser locked and unlocked on every lookup, thousands of times per frame in the camp)
static _Atomic uint64_t g_tser[1 << 20];
static samp_par *g_sreg; static uint8_t *g_sreg_ok; static void **g_sview; static uint64_t *g_srid; static int g_nsreg; static uint64_t g_samp_rereg;   // g_sview: sampler ID → MTLSamplerState (retained)
static void **g_sbview; static uint64_t *g_sbrid;   // 2 per sampler ID: the same sampler with a transparent black / opaque white border (samp_border_rid; the custom border emulation)
// Memory pool Finalize: for texture IDs whose registered texture lives on this pool, drop the cached MTLTexture (view or base texture). The cache used to be released only when the ID was registered again,
// so a linear texture built directly on a pool kept the whole pool buffer alive (6 to 17 finalized 16 MB pool buffers stayed alive in Engage's title demo). If the ID is still used, the next lookup rebuilds it on the slow path
// alt is a view of the base texture (tex_fit); t3 a 3D texture of its own holding a copy (tex3d_prepare, #674): the copy is in the residency set and leaves it here
static void treg_drop_alt(treg_t *r) { if (r->alt) { defer_obj_unref((__bridge id)r->alt); CFRelease(r->alt); r->alt = r->alt_of = NULL; r->alt_rid = 0; } }
static void treg_drop_t3(treg_t *r) { if (r->t3) { defer_obj_release((__bridge id)r->t3); CFRelease(r->t3); r->t3 = r->t3_of = NULL; r->t3_rid = r->t3_made = 0; } }
static void treg_drop_im(treg_t *r) {
    if (!r->im) return;
    // A texture view retains its base and the base keeps the residency: only my reference goes. A texture-buffer view (img_fit / tex_float_fit on a buffer texture) is its own
    //   resident object over the pool buffer (res_add), retired like tbl_view's: released after the submissions that used it. im_of is an unretained identity, never dereferenced
    //   Which of the two is noted where im is made (im_buf), not asked of the object here (the caches can hold other objects: tests put plain placeholders there)
    id old = (__bridge id)r->im;
    if (r->im_buf) defer_obj_release(old); else defer_obj_unref(old); CFRelease(r->im); r->im = r->im_of = NULL; r->im_rid = 0; r->im_buf = 0;
}
static void treg_drop_ar(treg_t *r) { if (r->ar) { defer_obj_unref((__bridge id)r->ar); CFRelease(r->ar); r->ar = r->ar_of = NULL; r->ar_rid = 0; }
                                     treg_drop_im(r); }   // and the image class view (img_fit)
static void treg_drop_views(treg_t *r) {   // every view the ID caches (view, alt, ar, im): each retains its base texture; and the 3D copy (t3) of what it held
    if (r->view) { defer_obj_unref((__bridge id)r->view); CFRelease(r->view); r->view = NULL; r->view_id = r->view_rid = 0; }
    treg_drop_alt(r); treg_drop_t3(r);
    treg_drop_ar(r);
}
// Texture views by texture serial and view parameters, beside the per-ID view: KTGL (Age of Calamity) registers a texture into the next ID of a ring before every bind (about 21,000
// registrations a frame in battle after the first cutscene, 5 in 6 of them a different texture than the ID held), so the per-ID view was rebuilt for nearly every bind: half the
// registrations ended in a new Metal texture view, 45% of the replay's time. A hit is checked against the current base texture (re-uploads and format-view upgrades replace it).
// Only live textures are cached; entries go when the texture is finalized (nvn_be_tex_release) or its pool is (treg_drop_pool_views), and all of them past VC_MAX textures. Under g_rmu
typedef struct { uint32_t pf, l0, nl, s0, ns; uint8_t tt, sw[4], pad[3]; } vc_key;
enum { VC_WAYS = 16, VC_MAX = 16384 };
typedef struct { const void *pool; unsigned next; vc_key k[VC_WAYS]; void *view[VC_WAYS];   // view: retained
                 void *rows, *rows_of; uint64_t rows_rid, rows_n; int rows_exact; } vc_set;   // rows: a texture buffer as 2D rows (tbuf_as_2d; retained, resident), rows_of / rows_n: the buffer texture it was made from and its element count; rows_exact: the exact layout (f1d 2)
static nvn_hmap g_vc = {.klen = 8};   // texture serial → vc_set
static uint64_t g_vc_hit, g_vc_new;
static void vc_rows_drop(vc_set *s) { if (s->rows) { defer_obj_release((__bridge id)s->rows); CFRelease(s->rows); s->rows = s->rows_of = NULL; s->rows_rid = s->rows_n = 0; s->rows_exact = 0; } }
static void vc_set_free(void *p) {
    vc_set *s = p;
    for (int i = 0; i < VC_WAYS; i++) if (s->view[i]) { defer_obj_unref((__bridge id)s->view[i]); CFRelease(s->view[i]); }
    vc_rows_drop(s);
    free(s);
}
static id<MTLTexture> vc_get(uint64_t ser, const vc_key *k, id<MTLTexture> base) {
    vc_set *s = nvn_hm_get(&g_vc, &ser); if (!s) return nil;
    for (int i = 0; i < VC_WAYS; i++) if (s->view[i] && !memcmp(&s->k[i], k, sizeof *k)) {
        id<MTLTexture> v = (__bridge id<MTLTexture>)s->view[i];
        if (v.parentTexture == base) { g_vc_hit++; return v; }
        defer_obj_unref(v); CFRelease(s->view[i]); s->view[i] = NULL; return nil;   // made from a base texture since replaced
    }
    return nil;
}
static vc_set *vc_set_for(uint64_t ser, const void *pool) {   // the texture's entry, made if needed; NULL for a texture already finalized (resolved through g_ghost): nothing would drop the entry
    hl_mutex_lock(&g_smu); int live = nvn_hm_get(&g_tex_live, &ser) != NULL; pthread_mutex_unlock(&g_smu);
    if (!live) return NULL;
    vc_set *s = nvn_hm_get(&g_vc, &ser);
    if (!s) {
        if (g_vc.n >= VC_MAX) nvn_hm_clear(&g_vc, vc_set_free);
        if (!(s = calloc(1, sizeof *s))) return NULL;
        s->pool = pool; nvn_hm_put(&g_vc, &ser, s);
    }
    return s;
}
static void vc_put(uint64_t ser, const void *pool, const vc_key *k, id<MTLTexture> v) {
    vc_set *s = vc_set_for(ser, pool); if (!s) return;
    unsigned i = VC_WAYS;
    for (unsigned j = 0; j < VC_WAYS; j++) if (!s->view[j]) { i = j; break; }
    if (i == VC_WAYS) i = s->next++ % VC_WAYS;
    if (s->view[i]) { defer_obj_unref((__bridge id)s->view[i]); CFRelease(s->view[i]); }
    s->k[i] = *k; s->view[i] = (void *)CFBridgingRetain(v); g_vc_new++;
}
// Serials of textures finalized since the last sweep (treg_sweep_gone). An ID registered with a texture keeps its cached views after the texture is finalized; until the ID was registered
// again or its pool finalized they pinned the texture and its storage: Splatoon 3 held 1.0–1.4 GB of finalized textures this way until a scene change, and an iPhone run was terminated at 8 GB
static uint64_t *g_gone; static uint32_t g_gone_n, g_gone_cap;
void mtl_vc_drop(uint64_t ser) {
    rmu_lock();
    vc_set *s = nvn_hm_del(&g_vc, &ser); if (s) vc_set_free(s);
    if (g_gone_n == g_gone_cap) { uint32_t c = g_gone_cap ? 2 * g_gone_cap : 256; uint64_t *n = realloc(g_gone, c * sizeof *n); if (n) { g_gone = n; g_gone_cap = c; } }
    if (g_gone_n < g_gone_cap) g_gone[g_gone_n++] = ser;
    rmu_unlock();
}
// At the start of a submission drop cached views of finalized textures. An ID used again
// rebuilds its views on the slow path, as after its pool is finalized.
void treg_sweep_gone(void) {
    rmu_lock();
    int indexed = treg_cache_on();
    for (uint32_t k = 0; k < g_gone_n; k++) {
        int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &g_gone[k]);
        if (!h) continue;
        if (!indexed || g_treg[h - 1].cached) {
            // A marked head means the whole list has been touched. Use the forward walk.
            for (; h; h = g_treg[h - 1].ser_next) {
                treg_t *r = &g_treg[h - 1]; g_treg_ser_walk++;
                if (indexed) r->cached = 0;
                if (r->view || r->alt || r->t3 || r->ar || r->im) treg_drop_views(r);
            }
        } else {
            for (h = -g_treg[h - 1].ser_prev; h > 0 && g_treg[h - 1].cached; h = g_treg[h - 1].ser_prev) {
                treg_t *r = &g_treg[h - 1]; g_treg_ser_walk++;
                r->cached = 0;
                treg_drop_views(r);
            }
        }
    }
    g_gone_n = 0;
    rmu_unlock();
}
static void treg_add_held(CFMutableSetRef held) {   // caller holds g_rmu and g_smu: textures still pinned by a registered texture ID's cached view or recently resolved ID
    for (int i = 0; i < g_ntreg; i++) {
        const treg_t *r = &g_treg[i];
        if (!r->ok || r->gone) continue;
        if (r->view) {
            CFSetAddValue(held, r->view);
            id<MTLTexture> p = ((__bridge id<MTLTexture>)r->view).parentTexture;
            if (p) CFSetAddValue(held, (__bridge const void *)p);
            id pk = pkg_tex_of((__bridge id)(p ? (__bridge void *)p : r->view));
            if (pk) CFSetAddValue(held, (__bridge const void *)pk);
        } else if (r->used && g_fence + 1 - r->used < ALIAS_IDLE) {
            alias_key ak; alias_key_of(&ak, &r->t);
            void *v = nvn_hm_get(&g_alias, &ak);
            if (v) { CFSetAddValue(held, v); id pk = pkg_tex_of((__bridge id)v); if (pk) CFSetAddValue(held, (__bridge const void *)pk); }
        }
    }
}
void mtl_vc_stats(unsigned *n, uint64_t *hit, uint64_t *made) { rmu_lock(); *n = g_vc.n; *hit = g_vc_hit; *made = g_vc_new; rmu_unlock(); }
static void vc_drop_pool(const void *pool) {   // caller holds g_rmu
    for (uint32_t i = 0; i < g_vc.cap;) {   // a deletion shifts later entries back into slot i: look at it again
        vc_set *s = nvn_hm_val_at(&g_vc, i);
        if (s && s->pool == pool) { uint64_t ser; memcpy(&ser, nvn_hm_key_at_c(&g_vc, i), 8); nvn_hm_del(&g_vc, &ser); vc_set_free(s); }
        else i++;
    }
}
// A texture buffer bound to a slot whose 1D integer fetches the translator made 2D reads of rows of NVN_TBUF_ROW texels (nvn_refl f1d; Program.cs RecordTexelFetch1D): a linear 2D texture of
// such rows over the same pool memory, so the shader reads the buffer. Maxwell reads 1D textures and texture buffers with the same instruction and the descriptor decides; without a type
// answer the translator read them as 2D, and Age of Calamity's light and decal lists (and Three Houses' lighting) read the dummy texture, zeros. Kept with the texture's views (vc_set),
// checked against the buffer texture it was made from. Caller holds g_rmu
static uint64_t g_tb2_binds, g_tb2_made, g_tb2_fail, g_tb2_tail;
// exact (nvn_refl f1d 2, Ampere's wrapped fetch): rows sized to the element count (nvn_tbuf_rows_exact: W * H = n), the shader takes W and H from this form and reads 0 past W * H, as the
//   hardware's fetch past a buffer; no such form (an element count with too few factors of two) → the fixed rows, the tail past the buffer readable (counted, first case red)
// 不对齐池偏移的缓冲纹理：对齐副本上的 2D 行视图（见 tbuf_as_2d）。取不到副本（GPU 本次提交里写过这段、超出影子上限、内存不可读）照旧回 nil（这一槽读 0）并点名
static uint64_t g_tb2_shadow, g_tb2_shadow_fail;
static id<MTLBuffer> arena_find(const uint8_t *p, NSUInteger *off, NSUInteger *len);   // 帧暂存块里 p 所在的缓冲（定义在 NvArena 之后）
// #309 (second half) aligned copies made on the GPU timeline. The CPU copy below (ubp_get) refuses what it cannot see at this point: more than 64 KiB, or bytes the GPU wrote
//   earlier in this submission (a lighting list of 1,052,640 R32UI, 4 MiB, written by a compute pass, at a pool offset 32 bytes off the 64 iPhone needs: the copy was refused and
//   the slot read 0 again, the same flicker). Before a draw / dispatch that reads such a buffer texture as 2D rows, tba_prepare ends the open render pass and has the GPU copy
//   the bytes into the frame arena (256-byte aligned), after every earlier GPU write in queue order; the view is made on the copy. A copy holds until the next buffer write outside
//   a render pass or the next submission (g_wr_epoch / g_arena_gen, as the indirect-draw conversions)
typedef struct { uint64_t ser, off; MTLPixelFormat pf; __unsafe_unretained id<MTLBuffer> src; __strong id<MTLBuffer> buf; size_t boff, len; __strong id<MTLTexture> v1; uint64_t v1rid; } tba_ent;   // v1: the 1D texture-buffer view on the copy (tbuf_bind_aligned), made once
enum { TBA_MAX = 32 };
static tba_ent g_tba[TBA_MAX]; static int g_tba_n; static uint64_t g_tba_epoch, g_tba_sub, g_tba_copies, g_tba_bytes, g_tba_splits;
static void tba_valid(void) {
    if (g_tba_epoch == g_wr_epoch && g_tba_sub == g_arena_gen) return;
    for (int i = 0; i < g_tba_n; i++) { g_tba[i].buf = nil; if (g_tba[i].v1) { defer_obj_release(g_tba[i].v1); g_tba[i].v1 = nil; } }
    g_tba_n = 0; g_tba_epoch = g_wr_epoch; g_tba_sub = g_arena_gen;
}
static const tba_ent *tba_find(uint64_t ser, id<MTLTexture> t, NSUInteger sourceOff) {
    tba_valid();
    for (int i = 0; i < g_tba_n; i++) if (g_tba[i].ser == ser && g_tba[i].src == t.buffer && g_tba[i].off == sourceOff && g_tba[i].pf == t.pixelFormat) return &g_tba[i];
    return NULL;
}
// The 2D-row geometry tbuf_as_2d uses (shared with tba_prepare so the copy covers exactly what the view reads); 0 = no 2D-row form
static int tbuf_geom(const tex_t *tt, id<MTLTexture> t, int exact, uint32_t *w, uint32_t *h, uint32_t *row) {
    int bw, bh; uint32_t bpb = (uint32_t)nvn_fmt_bpb(tt->d.format, &bw, &bh); NSUInteger al = linear_align(t.pixelFormat);
    if (!t.buffer || bw != 1 || bh != 1) return 0;
    if (exact && nvn_tbuf_rows_exact(t.width, bpb, (uint32_t)al, w, h, row)) return 1;
    return nvn_tbuf_rows(t.width, bpb, (uint32_t)al, w, h, row);
}
static id<MTLTexture> tbuf_rows_shadow(int tid, id<MTLTexture> t, const tex_t *tt, NSUInteger sourceOff, uint32_t w, uint32_t h, uint32_t row, uint64_t *rid) {
    const tba_ent *ge = tba_find(tt->serial, t, sourceOff);
    if (ge) {   // copied on the GPU before this draw / dispatch (tba_prepare)
        while (h > 1 && (uint64_t)row * h > ge->len) h--;
        MTLTextureDescriptor *gd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:w height:h mipmapped:NO];
        gd.resourceOptions = ge->buf.resourceOptions; gd.usage = MTLTextureUsageShaderRead;
        id<MTLTexture> gv = [ge->buf newTextureWithDescriptor:gd offset:ge->boff bytesPerRow:row];
        if (gv) { defer_obj_release(gv); *rid = gv.gpuResourceID._impl; g_tb2_binds++; return gv; }
        if (!g_tb2_shadow_fail++) MLOG("【红】 cannot create the 2D-row view of a GPU-copied texture buffer: %ux%u format %lu row %u at arena offset %lu", w, h, (unsigned long)t.pixelFormat, row, (unsigned long)ge->boff);
        return nil;
    }
    id<MTLBuffer> buf = t.buffer; uint64_t avail = buf.length > sourceOff ? buf.length - sourceOff : 0, want = (uint64_t)row * h;
    uint64_t len = want < avail ? want : avail;   // 末行越过池缓冲的部分本来就是未定义读，副本只取池里有的
    uint64_t lo = (uint64_t)(uintptr_t)tt->mem, g = 0; const uint8_t *c = NULL;
    if (!len || !tt->mem || !ubp_get(lo, lo + len, &g, &c)) {
        if (!g_tb2_shadow_fail++) MLOG("【红】 texture buffer (texture ID %d, %lu elements at pool offset %lu) is not aligned for a 2D-row view and its bytes cannot be read at this point (GPU writes in this submission / too large): the slot reads 0", tid, (unsigned long)t.width, (unsigned long)sourceOff);
        return nil;
    }
    ubq_gpu(g_ubp_q);   // 副本的拷贝在 GPU 读之前做完
    NSUInteger off = 0, alen = 0; id<MTLBuffer> ab = arena_find(c, &off, &alen);
    if (!ab) { if (!g_tb2_shadow_fail++) MLOG("【红】 texture buffer shadow (texture ID %d) is not in a frame arena: the slot reads 0", tid); return nil; }
    if (off % linear_align(t.pixelFormat)) { if (!g_tb2_shadow_fail++) MLOG("【红】 texture buffer shadow (texture ID %d) at scratch offset %lu is not aligned: the slot reads 0", tid, (unsigned long)off); return nil; }   // 暂存块按 256 字节分配，不该发生
    while (h > 1 && (uint64_t)row * h > alen - off) h--;   // 末行越过暂存块：同池缓冲的末行，越界读本来就是未定义
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:w height:h mipmapped:NO];
    d.resourceOptions = ab.resourceOptions; d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> v = [ab newTextureWithDescriptor:d offset:off bytesPerRow:row];
    if (!v) { if (!g_tb2_shadow_fail++) MLOG("【红】 cannot create the 2D-row view of a texture buffer shadow: %ux%u format %lu row %u at scratch offset %lu", w, h, (unsigned long)t.pixelFormat, row, (unsigned long)off); return nil; }
    if (!g_tb2_shadow++) MLOG("texture buffer at an unaligned pool offset (%lu, alignment %lu) read by wrapped 1D fetches: bound as %ux%u rows of an aligned copy (texture ID %d; first case)", (unsigned long)sourceOff, (unsigned long)linear_align(t.pixelFormat), w, h, tid);
    defer_obj_release(v);   // 视图随本次提交释放（副本本身在帧暂存里）
    *rid = v.gpuResourceID._impl; g_tb2_binds++;
    return v;
}
// #798: a buffer texture read as a texture buffer (1D) at a pool offset below the linear-texture alignment: the in-place view reads from the offset rounded down, so it is bound
//   as a texture buffer over its aligned GPU copy (tba_copy, made before this draw / dispatch by tba_prepare). No copy (the table full) → the in-place view, counted, first case red.
//   Caller holds g_rmu
static uint64_t g_tb1_aligned, g_tb1_miss;
static id<MTLTexture> tbuf_bind_aligned(int tid, id<MTLTexture> t, uint64_t *rid) {
    if (!t || t.textureType != MTLTextureTypeTextureBuffer || tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) return t;
    NSUInteger sourceOff = tbuf_origin(t);
    if (!(sourceOff % tbuf_alignment(t.pixelFormat))) return t;
    const tex_t *tt = &g_treg[tid].t; tba_ent *ge = (tba_ent *)tba_find(tt->serial, t, sourceOff); int bw, bh, bpb = nvn_fmt_bpb(tt->d.format, &bw, &bh);
    if (ge && ge->v1) { *rid = ge->v1rid; return ge->v1; }
    if (ge && bpb) {
        NSUInteger n = MIN(t.width, ge->len / (NSUInteger)bpb), al = tbuf_alignment(t.pixelFormat), row = (n * (NSUInteger)bpb + al - 1) / al * al;
        MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:t.pixelFormat width:n resourceOptions:ge->buf.resourceOptions usage:MTLTextureUsageShaderRead];
        id<MTLTexture> v = n ? [ge->buf newTextureWithDescriptor:d offset:ge->boff bytesPerRow:row] : nil;
        if (v) { ge->v1 = v; ge->v1rid = *rid = v.gpuResourceID._impl; if (!g_tb1_aligned++) MLOG("texture buffer at an unaligned pool offset (%lu, alignment %lu): bound over its aligned GPU copy (texture ID %d, %lu elements; first case)", (unsigned long)sourceOff, (unsigned long)al, tid, (unsigned long)n); return v; }
    }
    if (!g_tb1_miss++) MLOG("【红】 texture buffer at an unaligned pool offset (%lu, alignment %lu, texture ID %d) has no aligned copy: bound in place, it reads from the offset rounded down", (unsigned long)sourceOff, (unsigned long)tbuf_alignment(t.pixelFormat), tid);
    return t;
}
// #798 偏移表（gal_spvx.c spv_tbias，nvn_refl.h TBLEAD）：着色器给这个纹素缓冲配了前导项时，视图从向下取整到线性贴图对齐的边界开、多出 lead 个元素（lead = 低于对齐的那段字节 ÷ 元素字节数），
//   着色器取数下标加 lead、取宽度减 lead，原地读池里的字节（同一次提交里 GPU 先写的也看得见，不拷贝、不拆遍）。对齐的偏移 lead = 0、照旧原地视图。
//   视图按（缓冲、偏移、格式、元素数）缓存 64 个，换掉的随提交释放。Caller holds g_rmu
static struct { __unsafe_unretained id<MTLBuffer> buf; NSUInteger off, n; MTLPixelFormat pf; __strong id<MTLTexture> v; uint64_t rid; } g_tbl_v[64]; static int g_tbl_next; static uint64_t g_tbl_made;
static id<MTLTexture> tbl_view(int tid, id<MTLTexture> t, uint32_t *lead, uint64_t *rid) {
    *lead = 0;
    if (!t || t.textureType != MTLTextureTypeTextureBuffer || !t.buffer || tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) return t;
    NSUInteger sourceOff = tbuf_origin(t);
    NSUInteger al = tbuf_alignment(t.pixelFormat), r = sourceOff % al; int bw, bh, bpb = nvn_fmt_bpb(g_treg[tid].t.d.format, &bw, &bh);
    if (!r || bpb <= 0 || r % (NSUInteger)bpb) return t;
    for (int i = 0; i < 64; i++) if (g_tbl_v[i].v && g_tbl_v[i].buf == t.buffer && g_tbl_v[i].off == sourceOff && g_tbl_v[i].pf == t.pixelFormat && g_tbl_v[i].n == t.width) {
        *lead = (uint32_t)(r / (NSUInteger)bpb); *rid = g_tbl_v[i].rid; return g_tbl_v[i].v; }
    NSUInteger n = t.width + r / (NSUInteger)bpb, row = (n * (NSUInteger)bpb + al - 1) / al * al;
    MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:t.pixelFormat width:n resourceOptions:t.buffer.resourceOptions usage:t.usage];
    id<MTLTexture> v = [t.buffer newTextureWithDescriptor:d offset:sourceOff - r bytesPerRow:row];
    if (!v) { RED_ONCE(194, "cannot create the aligned lead view of texel buffer ser=%llu (%lu + %lu elements at pool offset %lu)", (unsigned long long)g_treg[tid].t.serial, (unsigned long)t.width, (unsigned long)(r / (NSUInteger)bpb), (unsigned long)(sourceOff - r)); return t; }
    int k = g_tbl_next++ % 64; if (g_tbl_v[k].v) defer_obj_release(g_tbl_v[k].v);
    g_tbl_v[k].buf = t.buffer; g_tbl_v[k].off = sourceOff; g_tbl_v[k].pf = t.pixelFormat; g_tbl_v[k].n = t.width; g_tbl_v[k].v = v; g_tbl_v[k].rid = v.gpuResourceID._impl;
    if (!g_tbl_made++) MLOG("texel buffer at an unaligned pool offset (%lu, alignment %lu): viewed from %lu with %lu lead elements, the shader moves its reads by them (texture ID %d; first case)",
        (unsigned long)sourceOff, (unsigned long)al, (unsigned long)(sourceOff - r), (unsigned long)(r / (NSUInteger)bpb), tid);
    *lead = (uint32_t)(r / (NSUInteger)bpb); *rid = g_tbl_v[k].rid; return v;
}
static uint32_t tbl_lead_of(NvShader *sh, int stage, const nvn_rbind *b);   // 前导项所属纹素缓冲此刻的前导数（定义在 tba_prepare 前）
// 前导数的常量表：uint[i] = i（i < 256），前导项的参数块指针指向第 lead 格；建一次、常驻
static id<MTLBuffer> g_tbl_tab;
static uint64_t tbl_tab_gpu(void) {
    if (!g_tbl_tab) { uint32_t v[256]; for (int i = 0; i < 256; i++) v[i] = (uint32_t)i;
        g_tbl_tab = [g_dev newBufferWithBytes:v length:sizeof v options:MTLResourceStorageModeShared]; if (g_tbl_tab) res_add(g_tbl_tab); }
    return g_tbl_tab ? g_tbl_tab.gpuAddress : 0;
}
static id<MTLTexture> tbuf_as_2d(int tid, id<MTLTexture> t, int exact, uint64_t *rid) {
    if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) return nil;
    const tex_t *tt = &g_treg[tid].t; uint64_t ser = tt->serial;
    vc_set *s = nvn_hm_get(&g_vc, &ser);
    NSUInteger sourceOff = tbuf_origin(t);
    if (s && s->rows && s->rows_of == (__bridge void *)t) {   // rows_of is not retained: a texture made since at the same address must also match the buffer the rows hold, their offset, format and element count
        id<MTLTexture> rv = (__bridge id<MTLTexture>)s->rows;
        if (rv.buffer == t.buffer && rv.bufferOffset == sourceOff && rv.pixelFormat == t.pixelFormat && s->rows_n == t.width && s->rows_exact == exact) { g_tb2_binds++; *rid = s->rows_rid; return rv; }
    }
    id<MTLBuffer> buf = t.buffer; int bw, bh; uint32_t bpb = (uint32_t)nvn_fmt_bpb(tt->d.format, &bw, &bh), w, h, row;
    NSUInteger al = linear_align(t.pixelFormat);   // DM_NVN_LINEAR_ALIGN 可抬高（Mac 上按 iPhone 的 64 字节复现）
    int ex = exact && bw == 1 && bh == 1 && nvn_tbuf_rows_exact(t.width, bpb, (uint32_t)al, &w, &h, &row);
    if (exact && !ex && bw == 1 && bh == 1 && !g_tb2_inexact++)
        MLOG("【红】 texture buffer of %lu elements (texture ID %d) has no exact 2D-row form for a wrapped 1D fetch (too few factors of two): bound as fixed rows, the tail past the buffer reads what follows it", (unsigned long)t.width, tid);
    if (!buf || bw != 1 || bh != 1 || (!ex && !nvn_tbuf_rows(t.width, bpb, (uint32_t)al, &w, &h, &row))) {
        if (!g_tb2_fail++) MLOG("【红】 texture buffer (texture ID %d, %lu elements of format %#x at pool offset %lu) has no 2D-row form for a wrapped 1D fetch: the slot reads 0", tid, (unsigned long)t.width, tt->d.format, (unsigned long)sourceOff);
        return nil;
    }
    // 池内偏移不满足线性贴图对齐（iPhone 64 字节、Mac 16）：不能在池缓冲上原地建 2D 视图。11-09 #309 火焰纹章 风花雪月：光照列表两份副本相距 32 字节，
    //   一份落在不对齐的偏移上，原先回 nil、这一槽读 0，iPhone 上光照逐帧亮暗交替（Mac 对齐只要 16，没事）。改为取「提交的这个位置上 GPU 会读到的字节」
    //   （ubp_get：内存 + 本遍推迟的统一缓冲更新，GPU 自己的拷贝 / 填充认不出就拒绝）的对齐副本（帧暂存，256 字节对齐），在副本上建视图；副本随本次提交释放
    if (sourceOff % al) return tbuf_rows_shadow(tid, t, tt, sourceOff, w, h, row, rid);
    while (h > 1 && sourceOff + (uint64_t)row * h > buf.length) h--;   // a last row running past the pool buffer: reads beyond it are undefined anyway
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:t.pixelFormat width:w height:h mipmapped:NO];
    d.resourceOptions = buf.resourceOptions; d.usage = MTLTextureUsageShaderRead;
    id<MTLTexture> v = [buf newTextureWithDescriptor:d offset:sourceOff bytesPerRow:row];
    if (!v) { if (!g_tb2_fail++) MLOG("【红】 cannot create the 2D-row form of a texture buffer: %ux%u format %lu row %u bytes at pool offset %lu", w, h, (unsigned long)t.pixelFormat, row, (unsigned long)sourceOff); return nil; }
    if (!g_tb2_made++) MLOG("texture buffer read by wrapped 1D fetches: bound as %ux%u rows of %u bytes (texture ID %d, %lu elements; first case)", w, h, row, tid, (unsigned long)t.width);
    // A last row only partly the buffer's (more than one row, element count not a multiple of NVN_TBUF_ROW): a fetch at an index from the element count up to the row's end reads the
    //   memory after the buffer, where the hardware's buffer fetch reads 0 (a texture buffer read past its width on Metal gives 0 too: tests/ampere_isa tbuf_oob). Counted and the first cases named
    if (!ex && h > 1 && t.width % NVN_TBUF_ROW && g_tb2_tail++ < 8)
        MLOG("texture buffer read by wrapped 1D fetches has a partial last row: %lu elements, rows %ux%u (texture ID %d): indices %lu..%lu read past the buffer", (unsigned long)t.width, w, h, tid,
             (unsigned long)t.width, (unsigned long)((uint64_t)h * NVN_TBUF_ROW - 1));
    res_add(v);
    *rid = v.gpuResourceID._impl; g_tb2_binds++;
    if ((s = vc_set_for(ser, tt->pool))) { vc_rows_drop(s); s->rows = (void *)CFBridgingRetain(v); s->rows_of = (__bridge void *)t; s->rows_rid = *rid; s->rows_n = t.width; s->rows_exact = exact; }
    else defer_obj_release(v);   // a finalized texture's last reads: released once this submission is done
    return v;
}
void mtl_tb2_stats(uint64_t *binds, uint64_t *made, uint64_t *fail, uint64_t *tail) { *binds = g_tb2_binds; *made = g_tb2_made; *fail = g_tb2_fail; *tail = g_tb2_tail; }
// Textures dropped as overwritten (alias_take_over) are still retained by the texture-ID views made from them (each view retains its base): drop those views and the serial's
//   view-cache set, so the memory goes once the GPU is done (11-05 Ocarina of Time Mac run: without this 597 MB of evicted depth textures stayed alive through views alone).
//   The IDs resolve again on their next use (g_ser_gen moved at the eviction). Submit thread, at the end of the submission; takes g_rmu then g_smu as everywhere else
static void pool_evict_id(int id_); static void pool_seen_clear(int id_); static int pool_proxy_id(int id_, void *ov, void *pv); static void pool_px_handoff(id<MTLTexture> px); static void *proxy_view_of(void *ovp, id<MTLTexture> px, uint32_t pb);   // pool tables below; the stand-ins below
// 换存储后（swap_drop_views_locked 记下的序号）：视图缓存（g_vc）与贴图 ID 缓存（g_treg 的 view / alt / ar / im）里根存储是旧存储的视图丢掉，
//   旧存储不再被拉住；从新存储做的照留。ID 缓存的主视图是旧存储的，派生的 alt / ar / im 一起丢、这个 ID 下次按新存储再解析（pool_dirty）。
//   old 只比地址、不解引用：仍被视图拉住的旧存储地址不会被复用；已放掉的旧存储下没有视图可比。提交线程、提交末尾，先 g_rmu 后 g_smu 同各处
static id<MTLTexture> swap_root(void *v) { id o = (__bridge id)v; if (![o conformsToProtocol:@protocol(MTLTexture)]) return nil; id<MTLTexture> t = o; while (t.parentTexture) t = t.parentTexture; return t; }   // 缓存里可能是单测放的占位对象：不是贴图的不比
static void swap_dead_views(void) {
    hl_mutex_lock(&g_smu); uint32_t n = g_swap_dead_n; swap_dead_t *d = n ? malloc(n * sizeof *d) : NULL; if (d) memcpy(d, g_swap_dead, n * sizeof *d); else n = 0; g_swap_dead_n = 0; pthread_mutex_unlock(&g_smu);
    if (!n) return;
    rmu_lock();
    for (uint32_t k = 0; k < n; k++) {
        const void *old = d[k].old; int hit = 0;
        vc_set *s = nvn_hm_get(&g_vc, &d[k].ser);
        for (int i = 0; s && i < VC_WAYS; i++) if (s->view[i] && (__bridge const void *)swap_root(s->view[i]) == old) { defer_obj_unref((__bridge id)s->view[i]); CFRelease(s->view[i]); s->view[i] = NULL; hit = 1; }
        for (int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &d[k].ser); h; h = g_treg[h - 1].ser_next) {
            treg_t *r = &g_treg[h - 1]; g_treg_ser_walk++;
            if (r->view && (__bridge const void *)swap_root(r->view) == old) { treg_drop_views(r); pool_dirty(0, h - 1); hit = 1; continue; }
            if (r->alt && (__bridge const void *)swap_root(r->alt) == old) { treg_drop_alt(r); hit = 1; }
            if (r->ar && (__bridge const void *)swap_root(r->ar) == old) { treg_drop_ar(r); hit = 1; }
            if (r->im && !r->im_buf && (__bridge const void *)swap_root(r->im) == old) { treg_drop_im(r); hit = 1; }
        }
        if (hit) g_swap_views_dropped++;
    }
    rmu_unlock();
    free(d);
}
static void alias_dead_views(void) {
    swap_dead_views();   // 换存储后从旧存储做的视图（swap_drop_views_locked）
    hl_mutex_lock(&g_smu); uint32_t hn = g_held_dead_n; held_dead_t *held = hn ? malloc(hn * sizeof *held) : NULL; if (held) memcpy(held, g_held_dead, hn * sizeof *held); else hn = 0; g_held_dead_n = 0; pthread_mutex_unlock(&g_smu);
    if (hn) {   // pool-held / table-named textures idle reclaim let go: their IDs' entries read the tail-mip stand-in (tex_idle_reclaim proxy_make), else the dummy, until a shader reads one
        //   again (the read bit cleared, pool_seen_word then makes it anew)
        rmu_lock();
        for (uint32_t k = 0; k < hn; k++) { vc_set *v = nvn_hm_get(&g_vc, &held[k].ser); if (v) { nvn_hm_del(&g_vc, &held[k].ser); vc_set_free(v); } }
        for (uint32_t k = 0; k < hn; k++) {
            id<MTLTexture> px = held[k].px ? (__bridge id<MTLTexture>)held[k].px : nil; uint32_t pb = px ? (uint32_t)(((__bridge id<MTLTexture>)held[k].src).mipmapLevelCount - px.mipmapLevelCount) : 0;
            for (int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &held[k].ser); h; h = g_treg[h - 1].ser_next) {
                treg_t *r = &g_treg[h - 1]; g_treg_ser_walk++;
                void *ov = r->view, *pv = px && ov && (__bridge const void *)swap_root(ov) == held[k].src ? proxy_view_of(ov, px, pb) : NULL;
                if (ov) CFRetain(ov);   // compared with the entries after treg_drop_views let go of the ID's hold
                treg_drop_views(r); pool_seen_clear(h - 1);
                if (!pv || !pool_proxy_id(h - 1, ov, pv)) pool_evict_id(h - 1);
                if (pv) CFRelease(pv);
                if (ov) CFRelease(ov);
            }
            if (held[k].px) pool_px_handoff((__bridge_transfer id)held[k].px);   // the entries' views hold it now
            CFRelease(held[k].src);
        }
        rmu_unlock();
        free(held);
    }
    hl_mutex_lock(&g_smu); uint32_t n = g_alias_dead_n; uint64_t *ser = n ? malloc(n * sizeof *ser) : NULL; if (ser) memcpy(ser, g_alias_dead_ser, n * sizeof *ser); else n = 0; g_alias_dead_n = 0; pthread_mutex_unlock(&g_smu);
    if (!n) return;
    rmu_lock();
    for (uint32_t k = 0; k < n; k++) { vc_set *v = nvn_hm_get(&g_vc, &ser[k]); if (v) { nvn_hm_del(&g_vc, &ser[k]); vc_set_free(v); } }
    for (uint32_t k = 0; k < n; k++)
        for (int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &ser[k]); h; h = g_treg[h - 1].ser_next) { g_treg_ser_walk++; treg_drop_views(&g_treg[h - 1]); pool_dirty(0, h - 1); }
    rmu_unlock();
    free(ser);
}
// #1386 (S2Arm 11-18): live texture objects the game keeps but no longer draws with. Each live object holds a private Metal texture until the game finalizes it; a streaming
//   open world keeps thousands of objects alive, so the host copies only grew (D-53JX, Ocarina of Time on iOS 0.5.8: 151 textures / 345 MB at frame 600 → 3419 / 3129 MB at frame
//   80700, 1403 MB left to the memory limit; on an 8 GB phone the same growth eats the page cache the file-backed guest memory needs, #1623). On the Switch a texture object is a
//   descriptor over guest memory and costs nothing more.
// 判据（什么时候收、收谁、收多少）与安卓回放层共用一份：nvn_tex_reclaim.h；这里只写 iOS 怎么认候选、怎么放：
//   什么时候：每 TEX_RECLAIM_EVERY 次提交看一次；主机贴图在账（g_by_serial 里贴图的 allocatedSize 之和）超过预算（物理内存 × tex_budget_pm ‰）就收，
//     余量（mem_avail）低于 tex_reclaim_low 只是让它收得更多。余量不知道的（Mac）不收。
//   收谁：内容还在游戏内存里的（没被 GPU 写过：gpw_stale），不是显示 / 视频解码，最近一次被用（绑定解析 used，按提交号查 g_fence_ns）和最近一次被池读
//     （rd_ns，着色器的已读位图每次提交取走清零）都早于 g_tex_idle_ms 毫秒的，最久没用的先收。组表不再一律钉住：组表里的（tex_pinned）也收，
//     只是不整张放而换成尾段替身（proxy_make：最长边 ≤ NVN_RECLAIM_PROXY_EDGE 的那一级起，GPU 从原贴图拷，真内容），表项改指替身（alias_dead_views、pool_proxy_id）；
//     要原尺寸读的（着色器 dm_pool_mark_x 置过位：.read / 取尺寸 / 写，pool_exact）、图像表里的、没有尾段的、视图够不到尾段的不收。
//   收了以后：不在组表里的同 alias_take_over 放法，下次取用按游戏内存重建；替身被着色器读到算缺页（pool_seen_scan），这一 ID 当作新读的、按游戏内存整张重建
//     （pool_seen_word），那几帧读替身：糊，不黑不花。
//   常驻计数行（nvn_reclaim_line，两端同格式）每 NVN_RECLAIM_LOG_EVERY 次提交一行。提交线程、alias_dead_views 之前
#include "nvn_tex_reclaim.h"
enum { TEX_RECLAIM_EVERY = NVN_RECLAIM_EVERY, FENCE_NS_RING = 16384 };
static uint64_t g_tex_idle_ms = NVN_RECLAIM_IDLE_MS;   // tests lower it
static int g_tex_budget_pm = -1;   // ‰ of physical memory (DM_NVN_TEX_BUDGET_PERMILLE; tests set it); -1 = not read yet
static uint64_t g_reclaim_clock, g_mem_total_fake;   // tests pin the clock (ns) and the physical memory; 0 = the real ones
static uint64_t g_fence_ns[FENCE_NS_RING];   // when each submission was committed (nvn_be_sub_commit): used is a submission number, idleness a time
static int g_pool_look;   // > 0 inside a pool table lookup: not a use (a table names the texture whether or not a shader reads it; rd_ns says when one did)
static nvn_reclaim_stat g_rcs; static uint64_t g_px_live;   // the resident count line; IDs whose entries hold a stand-in now
static uint64_t g_reclaim_n, g_reclaim_b, g_reclaim_runs, g_reclaim_next, g_reclaim_gpw_ever;   // g_reclaim_gpw_ever: let go though the GPU once wrote a whole level (audit)
static uint64_t g_reclaim_gpu_kept;   // idle candidates kept because their content is the GPU's (nvn_be_tex_gpu_owned) while no write over their storage is on record: in total
static int tex_pinned(void *o); static int pool_exact(int id_); static int pool_rw_covers(int id_);
static uint64_t reclaim_now(void) { return g_reclaim_clock ? g_reclaim_clock : clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }
static uint64_t fence_ns(uint64_t f) {   // when submission f (a used stamp: the open one at the time) was committed; not yet: now; past the ring: long ago; 0: never
    if (!f) return 0;
    if (f > g_fence) return reclaim_now();
    if (g_fence - f >= FENCE_NS_RING) return 1;
    uint64_t t = g_fence_ns[f % FENCE_NS_RING]; return t ? t : 1;
}
static uint64_t mem_total(void) { return g_mem_total_fake ? g_mem_total_fake : (uint64_t)NSProcessInfo.processInfo.physicalMemory; }
static int tex_budget_pm(void) { if (g_tex_budget_pm < 0) { const char *e = getenv("DM_NVN_TEX_BUDGET_PERMILLE"); int v = e && *e ? atoi(e) : NVN_RECLAIM_BUDGET_PERMILLE; g_tex_budget_pm = v < 0 ? 0 : v; } return g_tex_budget_pm; }
static uint64_t tex_reclaim_low(void) { static int64_t v = -1; if (v < 0) { const char *e = getenv("DM_NVN_RECLAIM_MB"); int64_t m = e && *e ? (int64_t)atoll(e) : NVN_RECLAIM_LOW_MB; v = (m < 0 ? 0 : m) << 20; } return (uint64_t)v; }
static NSUInteger tex_slices(id<MTLTexture> t) { MTLTextureType y = t.textureType; return y == MTLTextureType3D ? 1 : t.arrayLength * (y == MTLTextureTypeCube || y == MTLTextureTypeCubeArray ? 6 : 1); }
// The stand-in: levels pb.. of s in a texture of their own, copied on the GPU in this submission (s stays alive behind it: it is released behind this submission). nil: not made
static id<MTLTexture> proxy_make(id<MTLTexture> s, uint32_t pb) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = s.textureType; d.pixelFormat = s.pixelFormat; d.arrayLength = s.arrayLength; d.sampleCount = 1;
    d.width = MAX(s.width >> pb, 1u); d.height = MAX(s.height >> pb, 1u); d.depth = s.textureType == MTLTextureType3D ? MAX(s.depth >> pb, 1u) : s.depth;
    d.mipmapLevelCount = s.mipmapLevelCount - pb; d.storageMode = MTLStorageModePrivate; d.hazardTrackingMode = s.hazardTrackingMode; d.usage = s.usage;
    id<MTLTexture> p = [g_dev newTextureWithDescriptor:d];
    if (!p) { RED_ONCE(218, "texture stand-in not made: %lux%lux%lu format %lu from level %u", (unsigned long)s.width, (unsigned long)s.height, (unsigned long)s.depth, (unsigned long)s.pixelFormat, pb); return nil; }
    res_add(p);
    id b = blit(); NSUInteger sl = tex_slices(s);
    for (NSUInteger l = 0; l < d.mipmapLevelCount; l++) {
        NSUInteger w = MAX(s.width >> (l + pb), 1u), h = MAX(s.height >> (l + pb), 1u), z = s.textureType == MTLTextureType3D ? MAX(s.depth >> (l + pb), 1u) : 1;
        for (NSUInteger k = 0; k < sl; k++) enc_b_copy_texture(b, s, k, l + pb, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, z), p, k, l, MTLOriginMake(0, 0, 0));
    }
    return p;
}
// The stand-in's view for an ID whose table entries hold view ov (a view of the texture the stand-in replaces): the same format, type, slices and swizzle, its levels shifted by pb
//   (those under pb dropped). NULL: no level of ov is in the stand-in. Retained
static void *proxy_view_of(void *ovp, id<MTLTexture> px, uint32_t pb) {
    id<MTLTexture> ov = (__bridge id<MTLTexture>)ovp;
    NSUInteger l0 = ov.parentTexture ? ov.parentRelativeLevel : 0, ln = ov.mipmapLevelCount, s0 = ov.parentTexture ? ov.parentRelativeSlice : 0;
    if (l0 + ln <= pb) return NULL;
    NSUInteger a = l0 > pb ? l0 - pb : 0, e = l0 + ln - pb;
    id<MTLTexture> v = [px newTextureViewWithPixelFormat:ov.pixelFormat textureType:ov.textureType levels:NSMakeRange(a, e - a) slices:NSMakeRange(s0, tex_slices(ov)) swizzle:ov.swizzle];
    return v ? (__bridge_retained void *)v : NULL;
}
static uint64_t cost_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW); }   // 回收自身的耗时 / 持锁：真钟（单测钉住的是 reclaim_now）
static uint64_t g_held_scan_bytes, g_held_mismatch;   // 上一次全扫算出的在账；全扫与增量账对不上的次数（各打一行【红】，前 8 次）
// 全扫一遍活表算在账（与 tex_idle_reclaim 全扫同口径），调用方持 g_smu。只给核对 / 单测对拍用
__attribute__((unused)) static uint64_t held_scan_locked(void) {
    uint64_t held = 0;
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        void *v = nvn_hm_val_at(&g_by_serial, i); if (!v) continue;
        __unsafe_unretained id o = (__bridge id)v; id<MTLTexture> tx = [o isKindOfClass:[NvPkg class]] ? ((NvPkg *)o)->tex : [o conformsToProtocol:@protocol(MTLTexture)] ? (id<MTLTexture>)o : nil;
        if (tx && !tx.buffer) held += tx.allocatedSize;
    }
    return held;
}
static void tex_idle_reclaim_run(uint64_t av, uint64_t lo, uint64_t held, uint64_t want, uint64_t *lock_ns);
static void tex_idle_reclaim(void) {
    if (g_fence < g_reclaim_next) return;
    g_reclaim_next = g_fence + TEX_RECLAIM_EVERY;
    const uint64_t t0 = cost_now();
    uint64_t av = 0, lo = tex_reclaim_low(); if (!mem_avail(&av)) return;   // unknown headroom (the Mac): not reclaimed
    const uint64_t total = mem_total(), budget = nvn_reclaim_budget(total, tex_budget_pm());
    uint64_t lock_ns = 0, l0 = cost_now();
    hl_mutex_lock(&g_smu); const uint64_t held = g_held_bytes; pthread_mutex_unlock(&g_smu);   // 在账：增量记的（见 g_held_bytes），不扫表
    lock_ns += cost_now() - l0;
    const uint64_t want = MAX(nvn_reclaim_over(held, budget), nvn_reclaim_want(av, lo));
    g_rcs.budget = budget; g_rcs.held = held; g_rcs.avail = av; g_rcs.total = total;
    if (want) tex_idle_reclaim_run(av, lo, held, want, &lock_ns);   // 真要放才全扫（超预算 / 余量低）；不压内存时到此为止，同 main 只读余量
    nvn_reclaim_cost(&g_rcs, cost_now() - t0, lock_ns, want != 0);
}
// 真要放：全扫活表找候选（全扫顺带核对增量在账）、按最久没用排、放到够。held / want 是 tex_idle_reclaim 按增量在账算好的
static void tex_idle_reclaim_run(uint64_t av, uint64_t lo, uint64_t held, uint64_t want, uint64_t *lock_ns) {
    const uint64_t now = reclaim_now(), budget = g_rcs.budget;
    typedef struct { nvn_reclaim_cand r; const uint8_t *mem; uint64_t size; uint32_t w, h, d, lv, tg, fmt, fl, pb; void *tx; } cand_t;   // r：共用排序键（最近一次用的时刻、序号、字节、对象）；mem..fl：审计行用；pb：替身起始级（0 = 整张放）；tx：贴图（retained）
    uint32_t n = 0, cap = 0; cand_t *c = NULL; uint64_t scanned = 0, exact = 0, no_proxy = 0, pinned = 0, on[3] = {0}, ob[3] = {0};
    uint64_t l0 = cost_now();
    rmu_lock(); hl_mutex_lock(&g_smu);
    // Keep the full accounting check independent of the incremental ledger. Both
    // it and candidate selection use this same locked snapshot of the live table.
    int collect = want != 0;
    const Class program = [NvProg class], package = [NvPkg class];
    Class direct = Nil;
    for (uint32_t i = 0; i < g_by_serial.cap; i++) {
        void *v = nvn_hm_val_at(&g_by_serial, i); if (!v) continue;
        // g_by_serial contains NvProg, NvPkg or a Metal texture. The live table
        // and package keep the texture alive under g_smu until we retain a candidate.
        __unsafe_unretained id o = (__bridge id)v;
        const Class cls = object_getClass(o);
        if (cls == program) continue;
        if (cls != package && cls != direct) {
            // Only cache classes that declare conformance. Forwarders can answer per object.
            if (![o conformsToProtocol:@protocol(MTLTexture)]) continue;
            for (Class c = cls; c; c = class_getSuperclass(c))
                if (class_conformsToProtocol(c, @protocol(MTLTexture))) { direct = cls; break; }
        }
        __unsafe_unretained id<MTLTexture> tx = cls == package ? ((NvPkg *)o)->tex : (id<MTLTexture>)o;
        if (!tx || tx.buffer) continue;
        const uint64_t bytes = tx.allocatedSize;
        scanned += bytes;
        uint64_t ser; memcpy(&ser, nvn_hm_key_at_c(&g_by_serial, i), sizeof ser);
        const int h = (int)(uintptr_t)nvn_hm_get(&g_treg_ser, &ser); const tex_t *t = h ? &g_treg[h - 1].t : NULL;
        const int why = !h ? 1 : !t->mem || !t->L.size ? 2 : (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) ? 3 : 0;
        if (why) { on[why - 1]++; ob[why - 1] += bytes; continue; }
        if (!collect) continue;

        // All registered views share the serial. A single recent use excludes
        // the whole texture, without taking the pin lock or reading table masks.
        uint64_t last = 0;
        int link = h;
        for (; link; link = g_treg[link - 1].ser_next) {
            const treg_t *r = &g_treg[link - 1];
            const uint64_t used = fence_ns(r->used);
            last = MAX(last, MAX(used, r->rd_ns));
            if (!nvn_reclaim_idle_ns(now, last, g_tex_idle_ms)) break;
        }
        if (link) continue;
        uint32_t pb = 0;
        if (tex_pinned((__bridge void *)tx)) {
            int rw = 0, ex = 0, far = 1;
            pb = nvn_reclaim_proxy_base((uint32_t)tx.width, (uint32_t)tx.height,
                    tx.textureType == MTLTextureType3D ? (uint32_t)tx.depth : 1,
                    (uint32_t)tx.mipmapLevelCount, NVN_RECLAIM_PROXY_EDGE);
            for (int k = h; k; k = g_treg[k - 1].ser_next) {
                const treg_t *r = &g_treg[k - 1];
                rw |= pool_rw_covers(k - 1); ex |= pool_exact(k - 1);
                if (r->view) {
                    id<MTLTexture> rv = (__bridge id<MTLTexture>)r->view;
                    NSUInteger first = rv.parentTexture ? rv.parentRelativeLevel : 0;
                    far &= swap_root(r->view) == tx && first + rv.mipmapLevelCount > pb;
                }
            }
            if (rw) { pinned++; continue; }
            if (ex) { exact++; continue; }
            if (!pb || !far || tx.sampleCount > 1) { no_proxy++; continue; }
        }
        if (n == cap) {
            uint32_t next = cap ? cap * 2 : 256;
            cand_t *g = next > cap ? realloc(c, next * sizeof *c) : NULL;
            // As before, keep the collected prefix on allocation failure.
            // Accounting must still cover the rest of the live table.
            if (!g) { collect = 0; continue; }
            c = g; cap = next;
        }
        c[n++] = (cand_t){{last, ser, bytes, v}, t->mem, t->L.size, t->d.width, t->d.height, t->d.depth, t->d.levels, (uint32_t)t->d.target, (uint32_t)t->d.format, (uint32_t)t->d.flags, pb, (void *)CFBridgingRetain(tx)};
    }
    nvn_reclaim_other(&g_rcs, (const char *const[]){"没登记编号", "没有游戏内存", "显示 / 视频解码"}, on, ob, 3);
    g_held_scan_bytes = scanned;
    if (scanned != g_held_bytes && g_held_mismatch++ < 8)   // 增量账与全扫对不上：哪条进出活表的路没经 rev_add / del_ptr_locked
        MLOG("【红】texture ledger: incremental %llu bytes, a full scan of the live table %llu bytes (%lld apart); held by the ledger serials %u, live serials %u",
             (unsigned long long)g_held_bytes, (unsigned long long)scanned, (long long)(g_held_bytes - scanned), g_held_ser.n, g_by_serial.n);
    pthread_mutex_unlock(&g_smu); rmu_unlock();
    *lock_ns += cost_now() - l0;
    uint32_t m = 0;
    // Outside the locks: the write ledger has its own. A texture whose content is the GPU's is never let go: rebuilt from guest memory it would show older bytes.
    //   Both counts: a GPU write over its storage that nothing rewrote since (gpw_stale), and the texture's own GPU content (nvn_be_tex_gpu_owned), which also covers
    //   a write where the ledger keeps no GOBs (a virtual / sparse pool, no pool: gpw_own size 0): gpw_stale alone finds no write over such a texture's storage
    for (uint32_t j = 0; j < n; j++) {
        uint64_t *runs = NULL, b = 0; int w = gpw_stale(c[j].mem, c[j].size, &runs, &b); free(runs);
        if (!w && nvn_be_tex_gpu_owned(c[j].r.key)) { w = 1; g_reclaim_gpu_kept++; }
        if (w == 0) c[m++] = c[j]; else CFRelease(c[j].tx);
    }
    uint64_t freed = 0, cnt = 0, nproxy = 0;
    g_rcs.unmarked = 0;
    g_rcs.exact = exact; g_rcs.no_proxy = no_proxy; g_rcs.pinned = pinned;   // what the last look for candidates left
    nvn_reclaim_cand *rc = m ? malloc(m * sizeof *rc) : NULL; uint32_t mr = rc ? m : 0;
    for (uint32_t j = 0; j < mr; j++) { rc[j] = c[j].r; rc[j].o = &c[j]; }   // 排序只动共用键，审计字段经 o 取回
    nvn_reclaim_sort(rc, mr);   // least recently used first
    for (uint32_t q = 0; freed < want && q < mr; q++) {
        const cand_t x = *(const cand_t *)rc[q].o;
        id<MTLTexture> px = x.pb ? proxy_make((__bridge id<MTLTexture>)x.tx, x.pb) : nil;   // outside the locks (a copy encoder may open)
        if (x.pb && !px) { g_rcs.no_proxy++; continue; }
        const uint64_t lq = cost_now();
        hl_mutex_lock(&g_smu);
        id o = hm_get_id(&g_by_serial, &x.r.key);
        if ((__bridge void *)o != x.r.o) { pthread_mutex_unlock(&g_smu); *lock_ns += cost_now() - lq; if (px) defer_obj_release(px); continue; }   // replaced or finalized meanwhile
        {   // 审计（12-07 无声坏图：只在压内存放贴图的局里出直边色块）：放掉的每张贴图记身份；曾整级被 GPU 写过（g_gpw_ser 有它）却判「游戏内存里有内容」的，
            //   重建会读到游戏内存里的旧字节——这是「日志不报的坏图」的一条路，标【红】。前 32 张与之后 2 的幂次各一行
            static uint64_t seen; const uint64_t k = ++seen;
            hl_mutex_lock(&g_gpw_mu); const int ever = nvn_hm_get(&g_gpw_ser, &x.r.key) != NULL; pthread_mutex_unlock(&g_gpw_mu);
            if (ever) g_reclaim_gpw_ever++;
            if (ever || k <= 32 || !(k & (k - 1))) {
                const uint64_t age = nvn_reclaim_idle_age_ns(now, x.r.used);   // x.r.used 是最近一次用的时刻（纳秒），与判定同一个取法
                MLOG("%sidle texture let go #%llu: ser=%llu %ux%ux%u levels %u target %u format %#x flags %#x storage %p +%llu, %s, idle %s%llu ms%s",
                     ever ? "【红】" : "", (unsigned long long)k, (unsigned long long)x.r.key, x.w, x.h, x.d, x.lv, x.tg, x.fmt, x.fl, (const void *)x.mem, (unsigned long long)x.size, [o isKindOfClass:[NvPkg class]] ? "packaged" : "live",
                     age == UINT64_MAX ? "never read, " : "", (unsigned long long)(age == UINT64_MAX ? 0 : age / 1000000ull), ever ? " — the GPU wrote a whole level of it once and no write is on record now: rebuilt from guest memory it may show old bytes" : "");
            }
        }
        if (alias_has(o) || tbuf_view_has(o)) defer_obj_unref(o); else defer_obj_release(o); ser_map_del_locked(SR_LIVE, &g_by_serial, x.r.key); drop_note(x.r.key, DR_RECLAIM);   // as serial_del (deferred, borrow-safe): a shared texture stays in the sharing table (unreferenced now, alias_orphan_pass)
        const uint64_t pxb = px ? px.allocatedSize : 0;
        freed += x.r.bytes > pxb ? x.r.bytes - pxb : 0; cnt++; nproxy += px != nil;
        if (px || nvn_hm_get(&g_pool_held, &x.r.key)) {   // table entries change at the end of the submission: to the stand-in, else to the dummy; not looked up again (that made it again at once)
            if (g_held_dead_n == g_held_dead_cap) { uint32_t cc = g_held_dead_cap ? 2 * g_held_dead_cap : 64; held_dead_t *q2 = realloc(g_held_dead, cc * sizeof *q2); if (q2) { g_held_dead = q2; g_held_dead_cap = cc; } }
            if (g_held_dead_n < g_held_dead_cap) g_held_dead[g_held_dead_n++] = (held_dead_t){x.r.key, px ? (void *)CFBridgingRetain(px) : NULL, CFRetain(x.tx)};
            else if (px) defer_obj_release(px);
            g_held_reclaim_n++; g_held_reclaim_b += x.r.bytes;
        } else {
        if (g_alias_dead_n == g_alias_dead_cap) { uint32_t cc = g_alias_dead_cap ? 2 * g_alias_dead_cap : 64; uint64_t *q2 = realloc(g_alias_dead_ser, cc * sizeof *q2); if (q2) { g_alias_dead_ser = q2; g_alias_dead_cap = cc; } }
        if (g_alias_dead_n < g_alias_dead_cap) g_alias_dead_ser[g_alias_dead_n++] = x.r.key;
        }
        pthread_mutex_unlock(&g_smu); *lock_ns += cost_now() - lq;
    }
    if (cnt) { hl_mutex_lock(&g_smu); g_ser_gen++; pthread_mutex_unlock(&g_smu); g_reclaim_n += cnt; g_reclaim_b += freed; g_reclaim_runs++; }
    g_rcs.win_full += cnt - nproxy; g_rcs.win_proxy += nproxy; g_rcs.win_bytes += freed;
    for (uint32_t j = 0; j < m; j++) CFRelease(c[j].tx);
    free(rc); free(c);
    if (cnt) { pool_mark_event(NVN_PM_RECLAIMED); MLOG("idle textures let go: %llu (%llu as tail-mip stand-ins), %llu MB (held %llu MB over a budget of %llu MB, headroom %llu MB under %llu MB; %llu candidates); %llu, %llu MB in %llu runs so far; once GPU-written %llu; kept as GPU content %llu",
                  (unsigned long long)cnt, (unsigned long long)nproxy, (unsigned long long)(freed >> 20), (unsigned long long)(held >> 20), (unsigned long long)(budget >> 20), (unsigned long long)(av >> 20), (unsigned long long)(lo >> 20), (unsigned long long)n,
                  (unsigned long long)g_reclaim_n, (unsigned long long)(g_reclaim_b >> 20), (unsigned long long)g_reclaim_runs, (unsigned long long)g_reclaim_gpw_ever, (unsigned long long)g_reclaim_gpu_kept); }
}
static void tex_reclaim_commit(uint64_t fence) {   // submission fence committed now; every NVN_RECLAIM_LOG_EVERY the resident count line (nvn_reclaim_line, the Android replay layer prints the same)
    g_fence_ns[fence % FENCE_NS_RING] = reclaim_now();
    if (!nvn_reclaim_log_due(&g_rcs, fence) || !g_rcs.total) return;
    g_rcs.proxies = g_px_live; char line[720]; nvn_reclaim_line(line, sizeof line, &g_rcs, fence, tex_budget_pm()); MLOG("%s", line);
}
static void ptba_drop_tid(int tid);
static void ptba_drop_pool(const void *pool);
static void ptba_rebind_serial(int tid, uint64_t ser);
static void treg_drop_pool_views(const void *pool) {
    rmu_lock();
    vc_drop_pool(pool);
    ptba_drop_pool(pool);
    uint64_t *olds = NULL; int nolds = 0, cap = 0;   // a gone registration holds nothing: pool-held serials it named may go (pool_held_check)
    for (int i = 0; i < g_ntreg; i++)
        if (g_treg[i].ok && (const void *)g_treg[i].t.pool == pool) { treg_drop_views(&g_treg[i]); g_treg[i].gone = 1; pool_dirty(0, i);   // nothing may make its texture until the ID is registered again (pool_tex_obj)
            if (nolds == cap) { int c = cap ? 2 * cap : 64; uint64_t *q = realloc(olds, (size_t)c * sizeof *q); if (!q) continue; olds = q; cap = c; }
            olds[nolds++] = g_treg[i].t.serial; }
    rmu_unlock();
    for (int i = 0; i < nolds; i++) pool_held_check(olds[i]);
    free(olds);
}
// Texture ID 0 with nothing registered there: the zero handle a slot holds until the game binds it (a shader declares the slot, the game never binds it). Hardware reads the
// pool's first descriptor; Ryujinx finds it empty (address 0: TexturePool.GetInternal makes no texture) and the backend binds its all-zero dummy, with no error. So it reads 0 here
// too and is counted, not reported as a missed registration: as one, it took the only report of RED_ONCE(10) at the first such draw (11-04 The Witcher 3 and 6 games of the
// census, one line each), and every real missed registration after it went unreported. A game may register ID 0 itself later (Story of Seasons' depth buffer, t_nvn_tex_id0):
// nvn_be_reg_tex logs how many reads came first. Once registered, ID 0 is like any other ID (a dropped registration is reported). Both under g_rmu
static uint64_t g_stat_tex_null; static int g_tid0_reg;
// Which texture IDs shaders read through a pool (Dsh.cs PoolArrays POOL_MARK): a bitmap the shaders set, one bit an ID, which the host folds into g_seen_done at each submission
//   (pool_seen_scan). A handle read from game memory may name any registered texture and only the GPU knows which; without this every texture had to be made in case it is read
//   (upstream reference implementation (MIT) the reference port b1d7c707: Ocarina of Time registers about 33,000 IDs and reads about 300, about 1 GB). Under g_rmu
enum { POOL_SEEN_WORDS = (1u << 20) / 32 };
static __strong id<MTLBuffer> g_seen_buf; static uint32_t *g_seen_ptr; static uint32_t g_seen_done[POOL_SEEN_WORDS], g_seen_todo[POOL_SEEN_WORDS]; static uint64_t g_seen_sub = ~0ull;
static uint16_t g_seen_words[POOL_SEEN_WORDS]; static uint32_t g_seen_listed[POOL_SEEN_WORDS / 32], g_nseen_words;   // compact list of non-zero g_seen_done words for fast recheck scans
static inline int pool_seen(int id_) { return id_ >= 0 && id_ < (int)(POOL_SEEN_WORDS * 32) && (g_seen_done[(unsigned)id_ >> 5] >> (id_ & 31) & 1); }
static void pool_seen_clear_slices(int id_); static int pool_seen_any_slices(int id_);   // pool tables below
static uint64_t g_pool_hot_kept;   // registrations that kept the priority only because no marked frame had passed (pool tables line)
static int pool_seen_any(int id_) {
    if (id_ < 0 || id_ >= (int)(POOL_SEEN_WORDS * 32)) return 0;
    if (pool_seen(id_)) return 1;
    uint32_t b = 1u << (id_ & 31);
    if (g_seen_ptr && (atomic_load_explicit((_Atomic uint32_t *)g_seen_ptr + ((unsigned)id_ >> 5), memory_order_relaxed) & b)) return 1;
    return pool_seen_any_slices(id_);
}
static void pool_seen_clear(int id_) {   // an ID given another texture has not been read as that texture
    if (id_ < 0 || id_ >= (int)(POOL_SEEN_WORDS * 32)) return;
    if (id_ < g_ntreg && g_treg[id_].px) { if (g_treg[id_].px == 1) g_px_live--; g_treg[id_].px = 0; }
    uint32_t b = 1u << (id_ & 31);
    g_seen_done[(unsigned)id_ >> 5] &= ~b; g_seen_todo[(unsigned)id_ >> 5] &= ~b;
    if (g_seen_ptr) { atomic_fetch_and((_Atomic uint32_t *)g_seen_ptr + ((unsigned)id_ >> 5), ~b); pool_seen_clear_slices(id_); }
}
// 贴图池销毁时清它那段编号的登记（hle_nvn.c dpool_finalize）：只动已登记的项（不扩表），同 nvn_be_reg_tex(id, NULL, NULL) 的清法——丢缓存的视图、记登记代号
void nvn_be_unreg_tex_range(int base, int n) {
    if (base < 0 || n <= 0) return;
    rmu_lock();
    int end = base + n < g_ntreg ? base + n : g_ntreg, any = 0;
    uint64_t *olds = end > base ? malloc((size_t)(end - base) * sizeof *olds) : NULL; int nolds = 0;   // serials that may have lost their last registration (pool_held_check)
    for (int id_ = base; id_ < end; id_++) { treg_t *rr = &g_treg[id_]; if (!rr->ok && !rr->view && !rr->alt && !rr->t3 && !rr->ar && !rr->im) continue;
        if (rr->ok && olds) olds[nolds++] = rr->t.serial;
        ptba_drop_tid(id_); treg_drop_views(rr); if (rr->ok) treg_ser_unlink(id_); rr->ok = 0; rr->tt1 = rr->gone = rr->was_seen = 0; rr->hot_f = 0; pool_seen_clear(id_); pool_dirty(0, id_); any = 1;
        if (id_ < (1 << 20)) atomic_store_explicit(&g_tser[id_], 0, memory_order_release); }
    if (any) g_reg_gen++;
    rmu_unlock();
    for (int i = 0; i < nolds; i++) pool_held_check(olds[i]);
    free(olds);
}
void nvn_be_reg_tex(int tid, const tex_t *t, const view_t *v) {
    int id_ = tid; if (id_ < 0) return;
    rmu_lock();
    if (id_ >= g_ntreg) { int n = id_ + 1024;
        if (!GROW(g_treg, (size_t)n * sizeof *g_treg, "texture registration table")) { rmu_unlock(); return; }   // not registered: binds of this ID find nothing (draw skipped / dummy texture)
        memset(g_treg + g_ntreg, 0, (n - g_ntreg) * sizeof *g_treg); g_ntreg = n; }
    // Registering what the ID already holds changes nothing: its view and the registration generation stay (the lookup still checks the base texture). About 1 in 6 of the
    // registrations KTGL (Age of Calamity) makes before every bind repeat the ID's texture; the rest cycle textures through its IDs (the view cache below, vc_get)
    uint64_t null_reads = 0; if (!id_ && t && !g_tid0_reg) { g_tid0_reg = 1; null_reads = g_stat_tex_null; }   // ID 0 holds a texture from now on (tex_by_id)
    treg_t *rr = &g_treg[id_];
    int same = t && rr->ok && rr->has_v == (v != NULL) && !memcmp(&rr->t, t, sizeof *t) && (!v || !memcmp(&rr->v, v, sizeof *v));
    int same_tbuf = !same && t && rr->ok && !rr->gone && t->d.target == 10 && rr->t.d.target == 10 &&
                    rr->t.pool == t->pool && rr->t.off == t->off && rr->t.mem == t->mem &&
                    rr->t.set_swz == t->set_swz && (!t->set_swz || rr->t.swz == t->swz) &&
                    !memcmp(&rr->t.d, &t->d, sizeof t->d) &&
                    rr->has_v == (v != NULL) && (!v || !memcmp(&rr->v, v, sizeof *v));
    if (rr->gone) { rr->gone = 0; g_reg_gen++; pool_dirty(0, id_); pool_mark_event(NVN_PM_REMADE); }   // registered again (pool storage made anew), even with the same data
    uint64_t olds = 0;   // the serial this ID named before, if it changes: maybe its last registration (pool_held_check, below)
    if (same_tbuf) {
        olds = rr->t.serial;   // same buffer view under a new serial: the old serial may have lost its last registration as well
        int cached = rr->cached;
        treg_ser_unlink(id_);
        rr->t = *t;
        treg_ser_link(id_);
        if (cached) treg_note_cached(rr);   // the view follows the buffer to its new serial
        rr->used = g_fence + 1;
        if (id_ < (1 << 20)) atomic_store_explicit(&g_tser[id_], t->serial, memory_order_release);
        ptba_rebind_serial(id_, t->serial);
    } else if (!same) {
        int ws = (t != NULL) && (rr->was_seen || pool_seen_any(id_));
        if (t && !ws && rr->hot_f && pool_mark_blind(rr->hot_f - 1)) { ws = 1; g_pool_hot_kept++; }   // the marks were off since: a read would not have shown
        rr->was_seen = (uint8_t)ws; rr->hot_f = 0;
        g_reg_gen++; pool_seen_clear(id_); pool_dirty(0, id_); rr->tt1 = 0; pool_mark_event(NVN_PM_REGISTERED);
        ptba_drop_tid(id_); treg_drop_views(rr);
        if (rr->ok) { olds = rr->t.serial; treg_ser_unlink(id_); }
        rr->ok = t != NULL; if (t) rr->t = *t; rr->has_v = v != NULL; if (v) rr->v = *v;
        if (rr->ok) { treg_ser_link(id_); rr->used = g_fence + 1; }   // registering counts as a use: a texture made for it is not idle at once (tex_idle_reclaim)
        if (id_ < (1 << 20)) atomic_store_explicit(&g_tser[id_], t ? t->serial : 0, memory_order_release);
    }
    rmu_unlock();
    if (olds && (!t || t->serial != olds)) pool_held_check(olds);
    if (null_reads) MLOG("texture ID 0 registered (frame %llu) after %llu reads as an empty slot: those read 0, as hardware's first descriptor before it was written",
                         (unsigned long long)atomic_load(&g_cur_frame), (unsigned long long)null_reads);
    {   // DM_NVN_TREG_ID=n logs every registration of texture ID n: what it holds from then on, and when (the frame being recorded)
        static int want = -2; if (want == -2) { const char *e = getenv("DM_NVN_TREG_ID"); want = e ? atoi(e) : -1; }
        if (want == tid) MLOG("TREG id %d frame %llu %s ser=%llu %ux%u format=%#x target %d view %d", tid, (unsigned long long)atomic_load(&g_cur_frame), same ? "(the same)" : "→",
                              t ? (unsigned long long)t->serial : 0ull, t ? t->d.width : 0, t ? t->d.height : 0, t ? t->d.format : 0, t ? (int)t->d.target : -1, v != NULL);
    }
    {   // DM_NVN_TEXINFO=WxH also logs registrations of textures of that size: the channel swizzle from the builder and from the view.
        //   DM_NVN_TEXINFO=any (or 0x0) drops the size filter: every registration, all=1 on the line; the cap widens to the first 100 (then one every 600) so the log is not flooded
        static int ti = -1, any; static uint32_t tw, th; static uint64_t n;
        if (ti < 0) { const char *e = getenv("DM_NVN_TEXINFO"); ti = e && sscanf(e, "%ux%u", &tw, &th) == 2; if (e && (!strcmp(e, "any") || (ti && !tw && !th))) { ti = 1; any = 1; } }
        if (ti && t && (any || (t->d.width == tw && t->d.height == th)) && (n++ < (any ? 100u : 40u) || n % 600 == 0))
            MLOG("TEXINFO register all=%d id %d ser=%llu format=%#x %ux%ux%u levels %d creation swizzle %d:%d%d%d%d view %d view swizzle %d:%d%d%d%d view format %d:%#x view levels %d+%d",
                 any, tid, (unsigned long long)t->serial, t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels,
                 t->set_swz, t->swz & 7, t->swz >> 3 & 7, t->swz >> 6 & 7, t->swz >> 9 & 7, v != NULL, v ? v->set_swizzle : 0, v ? v->swz[0] : 0, v ? v->swz[1] : 0, v ? v->swz[2] : 0, v ? v->swz[3] : 0,
                 v ? v->set_format : 0, v ? v->format : 0, v ? v->base_level : 0, v ? v->nlevels : 0);
    }
}
static void samp_drop(const samp_par *p, int variant);   // sampler descriptions counted live (gap #14, below samp_by_id)
static int sampler_emulation(const samp_par *p, int native, nvn_se_ent *e) {
    return nvn_red_entry(native, p->reduction, p->minf, p->magf, p->ws, p->wt, p->wr,
                         p->cmp_mode, p->lod_min, p->lod_max, p->lod_bias, p->border, e);
}
void nvn_be_reg_samp(int sid, const samp_par *sp) {
    int id_ = sid; if (id_ < 0) return;
    rmu_lock();
    if (id_ >= g_nsreg) { int n = id_ + 256;
        if (!GROW(g_sreg, (size_t)n * sizeof *g_sreg, "sampler registration table") || !GROW(g_sreg_ok, (size_t)n, "sampler registration table") || !GROW(g_sview, (size_t)n * sizeof *g_sview, "sampler registration table")
            || !GROW(g_srid, (size_t)n * sizeof *g_srid, "sampler registration table") || !GROW(g_sbview, (size_t)n * 2 * sizeof *g_sbview, "sampler registration table")
            || !GROW(g_sbrid, (size_t)n * 2 * sizeof *g_sbrid, "sampler registration table")) { rmu_unlock(); return; }   // tables grown so far keep the old count (g_nsreg): not registered
        memset(g_sreg_ok + g_nsreg, 0, n - g_nsreg); memset(g_sview + g_nsreg, 0, (n - g_nsreg) * sizeof *g_sview); memset(g_srid + g_nsreg, 0, (n - g_nsreg) * sizeof *g_srid);
        memset(g_sbview + 2 * g_nsreg, 0, (size_t)(n - g_nsreg) * 2 * sizeof *g_sbview); memset(g_sbrid + 2 * g_nsreg, 0, (size_t)(n - g_nsreg) * 2 * sizeof *g_sbrid); g_nsreg = n; }
    if (g_sview[id_]) { CFRelease(g_sview[id_]); g_sview[id_] = NULL; g_srid[id_] = 0; samp_drop(&g_sreg[id_], 0); }
    for (int k = 0; k < 2; k++) if (g_sbview[2 * id_ + k]) { CFRelease(g_sbview[2 * id_ + k]); g_sbview[2 * id_ + k] = NULL; g_sbrid[2 * id_ + k] = 0; samp_drop(&g_sreg[id_], 2 + k); }
    nvn_se_ent e;
    unsigned need = 0;
    if (sampler_emulation(sp, 0, &e)) need |= SE_NEED_FALLBACK;
    if (sampler_emulation(sp, 1, &e)) need |= SE_NEED_NATIVE;
    if (need) atomic_fetch_or_explicit(&g_se_any, need, memory_order_release);
    g_reg_gen++;
    if (g_sreg_ok[id_] && memcmp(&g_sreg[id_], sp, sizeof *sp)) g_samp_rereg++;
    pool_dirty(1, id_);
    g_sreg[id_] = *sp; g_sreg_ok[id_] = (uint8_t)(SE_REGISTERED | need);
    rmu_unlock();
    {   // DM_NVN_SAMPINFO=N (diagnostic): the first N sampler registrations with their whole state (filters, wraps, LOD clamp / bias, anisotropy, compare, reduction)
        static int lim = -1; static _Atomic int n; if (lim < 0) { const char *e = getenv("DM_NVN_SAMPINFO"); lim = e ? atoi(e) : 0; }
        if (lim && atomic_fetch_add(&n, 1) < lim)
            MLOG("SAMPINFO id %d min %u mag %u wrap %u/%u/%u lod %.3f..%.3f bias %.3f aniso %.1f compare %u/%u reduction %u", sid, sp->minf, sp->magf, sp->ws, sp->wt, sp->wr,
                 sp->lod_min, sp->lod_max, sp->lod_bias, sp->aniso, sp->cmp_mode, sp->cmp_func, sp->reduction);
    }
}
// Every 300 frames when it moved: pool IDs registered again with a different state. A game's sampler cache keeps its IDs stable, so a steady count means the cache
// is thrashing and recorded draws may meet a replaced sampler (Super Mario Odyssey before the samp_t layout fix, #100)
static void samp_report(uint64_t frame) {
    static uint64_t r0;
    if (g_samp_rereg == r0) return;
    MLOG("sampler pool up to frame %llu: %llu IDs registered again with a different state", (unsigned long long)frame, (unsigned long long)(g_samp_rereg - r0));
    r0 = g_samp_rereg;
}
// Handles of deferred binds (BindTexturesDeferred) are read at execution: the record keeps the address of the handles (see hle_nvn.c); every reader of a bind record refreshes it first. Command memory is writable, so it is updated in place
// Bind*BuffersDeferred 的记录（stage 带 BIND_BUF_DEFER）：执行到这条时才读游戏那条 NVNbufferRange，读成普通记录交给后面（hle_nvn.c bind_bufs_deferred）
static inline const p_bind_buf *bb_fresh(const void *a, p_bind_buf *t) {
    const p_bind_buf *b = a; if (!(b->stage & BIND_BUF_DEFER)) return b;
    const NVNbufferRange *r = (const NVNbufferRange *)(uintptr_t)b->addr;
    *t = (p_bind_buf){b->stage & ~BIND_BUF_DEFER, b->index, r ? nvn_ga2ca(r->address) : 0, r ? r->size : 0}; return t;   // 游戏内存里的是 GPU 地址（hle_nvn.c GPU 地址空间）
}
static inline void bh_fresh(const p_bind_handles *b) {
    if (b->defer && b->src && b->n > 0 && b->n <= 32) {
        p_bind_pool_bases bases; memcpy(&bases, b->h + b->n, sizeof bases);
        uint64_t *h = (uint64_t *)b->h;
        memcpy(h, (const void *)(uintptr_t)b->src, 8 * (size_t)b->n);
        for (int i = 0; i < b->n; i++) {
            uint64_t tid = h[i] & 0xfffff, sid = h[i] >> 20;
            h[i] = (tid + (uint64_t)bases.tbase) | (sid ? sid + (uint64_t)bases.sbase : 0) << 20;   // texture ID 0 is the pool's first entry too (hle_nvn.c bind_handles)
        }
    }
}
static MTLTextureType ttype(int target, int fallback) {
    switch (target) { case 0: return MTLTextureType2D; case 1: case 7: return MTLTextureType2D; case 2: return MTLTextureType3D;   // 1D as one-row 2D (see where textures are created)
        case 3: return MTLTextureType2DArray; case 4: return MTLTextureType2DArray; case 5: return MTLTextureType2DMultisample;
        case 6: return MTLTextureType2DMultisampleArray; case 8: return MTLTextureTypeCube; case 9: return MTLTextureTypeCubeArray; }
    return (MTLTextureType)fallback;
}
// Out-of-pool texture ID = empty slot: the game itself uses GetSeparateTextureHandle(0xFFFFF) to get a handle and bind it to unused slots (measured call site main+0x1746820,
// texture pool capacity 15256) and never registers that ID. Read 0 per D3D / empty-slot semantics (the same all-zero dummy textures as unbound), no failure; unregistered IDs inside the pool are still reported a failure
static int g_tpool_n; static uint64_t g_stat_tex_oob;
// NVN window origin. In lower-left mode (GL convention, NVN's default) NDC y = -1 lands on a render target's first memory row and window y grows with the row; Metal puts NDC y = +1 on the first row.
// Viewport and scissor rectangles, fragment coordinates, copies and texture coordinates all address the same memory rows in both conventions, so only the direction inside the viewport differs:
// lower-left draws get a viewport of negative height (and the opposite front-face winding), and the window image, stored bottom-up, is flipped at present (and in raw screenshots).
// Link's Awakening keeps the default: read as upper-left, every texture it renders and samples came out consistently flipped and cancelled out, except where the game compensates for the
// convention itself (text rendered into textures for the title and the menus came out upside down, and a MIRROR_Y copy of the frame)
static _Atomic int g_origin_ll;
extern int s2a_nvn_rast_flip;   // hle_nvn.c nvnQueueInitialize: the submitting queue's front-face raster flip
// The presented window's own origin (set at each present from the window, hle_nvn.c win_t.present_ll): its image rows were laid out by the origin current when the window was
//   created, which stays its present flip even if the game changes the origin afterwards (drawing follows the change). -1 = no window has said (frame replay, GL): follow g_origin_ll
static _Atomic int g_present_ll = -1;
void nvn_be_set_present_lower_left(int on) { if (atomic_exchange(&g_present_ll, on) != on) MLOG("present flip: %s (the window's origin at WindowInitialize)", on ? "on (lower left)" : "off (upper left)"); }
static inline int present_ll(void) { int p = atomic_load_explicit(&g_present_ll, memory_order_relaxed); return p >= 0 ? p : atomic_load_explicit(&g_origin_ll, memory_order_relaxed); }
void nvn_be_set_origin_lower_left(int on) { if (atomic_exchange(&g_origin_ll, on) != on) MLOG("window origin: %s", on ? "lower left (GL: viewport flipped, winding reversed, present flipped)" : "upper left"); }
void nvn_be_set_tex_pool_n(int n) { g_tpool_n = n; }
// Borrowed (upstream (MIT) 7c7c45479): every texture it returns is the ID's view, which g_treg holds (rp->view, CFBridgingRetain). A view is let go only through defer_obj_unref
//   (treg_drop_views, the stale-view path below) at fence g_fence + 1, so it lives until the submission being encoded completes, whatever the game thread registers meanwhile.
//   A pointer, as prog_get_ptr: an object return paid an autorelease and a claim at every binding that missed the fast test of tex_fast / tex_fast_rid
static void *tex_by_id_ptr(int tid);
#define tex_by_id(tid) ((__bridge id<MTLTexture>)tex_by_id_ptr(tid))
static void *tex_by_id_ptr(int tid) {   // Caller holds g_rmu
    if (g_tpool_n && tid >= g_tpool_n) { if (!g_stat_tex_oob++) MLOG("texture ID %d outside the pool (capacity %d) treated as an empty slot: reads 0", tid, g_tpool_n); return NULL; }
    if (tid == 0 && !g_tid0_reg) { if (!g_stat_tex_null++) MLOG("texture ID 0 read with nothing registered there (a slot left at the zero handle): the empty descriptor, reads 0 (frame %llu, first case)", (unsigned long long)atomic_load(&g_cur_frame)); return NULL; }
    if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) { RED_ONCE(10, "texture ID %d not registered", tid); return NULL; }
    treg_t *rp = &g_treg[tid]; if (!g_pool_look) rp->used = g_fence + 1;
    uint64_t sg = g_ser_gen, dg = nvn_dirty_now();   // Take the generations first and then look up: if a change happens in between, the next time must take the slow path
    // A CPU-written texture checked in this check period (g_pkg_epoch: the submission, split at waits on another queue) is not checked again: every draw of a submission runs on the GPU
    //   after the submit and the replay runs inside the game's submit call, so one look at guest memory per period is what the GPU reads (11-02 Breath of the Wild outdoors: textures
    //   sharing pages with data rewritten every frame were re-protected and re-hashed per draw, about 64 times a frame, each followed by a write fault on the game thread; 249k
    //   checks, 0 changes). A write in the period leaves tex_mtl's own stamp behind, so the next period checks it
    if (rp->view && rp->view_ser == sg && (!rp->view_pkg || rp->view_dirty == dg || rp->view_ep == g_pkg_epoch)) return rp->view;
    id<MTLTexture> v = (__bridge id<MTLTexture>)rp->view;
    // Guest writes (nvn_dirty_now) matter only to CPU-written textures: a texture that becomes CPU-written later bumps g_ser_gen once (nvn_be_tex_cpu_written), which sends its ID through here again.
    // Before, every guest write to any protected page sent every texture ID, render targets included, down this path
    rp->view_pkg = (rp->t.has_layout || tex_cpu_written(rp->t.serial)) && rp->t.mem;
    if (v) {   // The serial table or guest memory has changed: check whether the base texture was re-uploaded and replaced; if so the view is invalidated
        id<MTLTexture> cur = tex_mtl(&rp->t);
        if (rp->t.d.target == 10 && cur) tbuf_view_pin(cur);
        // cur 为空 = 这个贴图号现在没有贴图（释放了没再建 / 建不出）：缓存的若正是底贴图本身，它也没有 parent，nil == nil 原先照样留着并标为有效，
        //   池表的快路径（tex_fast_rid）就把一张宿主已放掉、已出驻留集的贴图交给着色器采样 = GPU 缺页（照上游参考实现（MIT）0e4480d2）
        if (cur && (cur == v || v.parentTexture == cur)) { rp->view_ser = sg; rp->view_dirty = dg; rp->view_ep = g_pkg_epoch; return (__bridge void *)v; }
        defer_obj_unref(v); CFRelease(rp->view); rp->view = NULL; rp->view_rid = 0; v = nil;
    }
    treg_t r = *rp;
    id<MTLTexture> base = tex_mtl(&rp->t);
    if (!base) return NULL;
    if (rp->t.d.target == 10) tbuf_view_pin(base);
    v = base;
    // Channel swizzle: the view's if set, otherwise the one from texture building; identity builds no view (SMBW's font cache is (1 1 1 R): without the swizzle glyphs become white blocks).
    // Its channels name components of the NVN format, which the format's own mapping finds in Metal's (nvn_fmt_to_mtl: alpha 1 for RGBX and the like, red and blue swapped for the RGB565 family),
    // the view format's if Metal has it, else the texture's (GitHub PR #66: The Legend of Zelda: Echoes of Wisdom's hearts are an RGB565 mask, drawn as red rectangles without the swap).
    // The swap is for bits in the guest's order, so only for textures uploaded from guest memory or read from it in place: what Metal rendered or cleared into one has red where Metal puts it
    uint8_t sw[4] = {MTLTextureSwizzleRed, MTLTextureSwizzleGreen, MTLTextureSwizzleBlue, MTLTextureSwizzleAlpha}, fsw[4]; int need_sw = 0; uint32_t fpf = 0;
    if (!(r.has_v && r.v.set_format && nvn_fmt_to_mtl(r.v.format, &fpf, fsw) && fpf)) nvn_fmt_to_mtl(r.t.d.format, NULL, fsw);
    // Guest bit order: built on the pool buffer, packaged, or holding only what was taken from its storage (tex_init_fill; no GPU write on record over it, gpw_stale). Before 11-03 only the
    //   first two counted: Taiko no Tatsujin's RGBA4 avatar sprites, filled from their storage, lost the reversal and read r↔b (nvn_fmt_mtl.c EV). Metal-written content is in Metal's
    //   order: no swap, and for the reversed ones (fsw[0] = alpha) no reversal either
    if (fsw[0] != MTLTextureSwizzleRed && !tex_guest_order(&r.t, base)) { if (fsw[0] == MTLTextureSwizzleAlpha) { fsw[1] = MTLTextureSwizzleGreen; fsw[3] = MTLTextureSwizzleAlpha; } fsw[0] = MTLTextureSwizzleRed; fsw[2] = MTLTextureSwizzleBlue; }
    if (r.has_v && r.v.set_swizzle) memcpy(sw, r.v.swz, 4);
    else if (r.t.set_swz) for (int c = 0; c < 4; c++) sw[c] = (uint8_t)(r.t.swz >> (3 * c) & 7);
    for (int c = 0; c < 4; c++) {
        if (sw[c] > MTLTextureSwizzleAlpha) sw[c] = (uint8_t)(MTLTextureSwizzleRed + c);
        if (sw[c] >= MTLTextureSwizzleRed) sw[c] = fsw[sw[c] - MTLTextureSwizzleRed];
        if (sw[c] != MTLTextureSwizzleRed + c) need_sw = 1;
    }
    // Stencil mode (nvnTextureViewSetDepthStencilMode STENCIL): the view reads the stencil of a depth-stencil texture, through Metal's stencil-only format. The shader declares a float texture and
    // takes the raw bits (the translator has no integer texture type): a read of the integer view gives the stencil value in those bits. Pokémon Legends: Z-A's deferred lighting tests stencil bit 6
    // this way and discards; reading depth instead, the bit followed the depth value and the whole lit picture was striped
    // A texture built in stencil mode (nvnTextureBuilderSetDepthStencilMode, Unreal Engine 4.27's stencil shader resources) reads stencil the same way unless a view sets the mode
    int want_st = r.has_v && r.v.set_dsmode ? r.v.dsmode == NVN_TEXTURE_DEPTH_STENCIL_MODE_STENCIL : r.t.stencil;
    int stv = want_st && base.pixelFormat == MTLPixelFormatDepth32Float_Stencil8;
    // Metal's X32_Stencil8 with identity swizzle reads (stencil, 0, 0, 1); replicate stencil into all 4 channels (R, R, R, R) unless the texture or view explicitly set a swizzle (UE4 CustomStencil reads .g)
    if (stv && !(r.has_v && r.v.set_swizzle) && !r.t.set_swz) {
        for (int c = 0; c < 4; c++) sw[c] = MTLTextureSwizzleRed;
        need_sw = 1;
    }
    if (want_st && !stv)
        RED_ONCE(104, "stencil-mode texture view of Metal format %lu (texture ID %d): no stencil-only view, depth is read", (unsigned long)base.pixelFormat, tid);
    if ((r.has_v && (r.v.set_format || r.v.set_levels || r.v.set_layers || r.v.set_target)) || need_sw || stv) {
        if (!r.has_v) memset(&r.v, 0, sizeof r.v);
        uint32_t pf = (uint32_t)base.pixelFormat; uint8_t swz[4];
        if (r.v.set_format && !(nvn_fmt_to_mtl(r.v.format, &pf, swz) && pf)) pf = (uint32_t)base.pixelFormat;
        { uint32_t upf; int ubpp; if (r.v.set_format && fmt_unpack(r.v.format, &upf, &ubpp)) pf = upf; }   // a view in a format stored differently (fmt_unpack) is switched to that format like its base texture
        // A colour view of a depth texture (D-9EX6, iPhone17,2, 0100DBF01000A000: Depth32Float through R32Float, which Metal cannot cast and aborts on at frame 2): sample the depth
        //   format itself, which reads the very values the colour view names (nvn_pfview.h mtl_pfv_depth_read); pairs with no such equivalent are an empty slot below (mtl_view_fmt_ok)
        if (r.v.set_format && (uint32_t)mtl_pfv_depth_read(base.pixelFormat, (MTLPixelFormat)pf) != pf) {
            static _Atomic uint64_t n; uint64_t c = atomic_fetch_add(&n, 1) + 1;
            if (c == 1 || c == 100 || c % 100000 == 0) MLOG("colour view %u of a depth texture (format %lu, texture ID %d) sampled in the depth format itself: %llu so far",
                                                          pf, (unsigned long)base.pixelFormat, tid, (unsigned long long)c);
            pf = (uint32_t)base.pixelFormat; }
        if (stv) pf = MTLPixelFormatX32_Stencil8;
        if (r.v.set_format && nvn_fmt_bc(rp->t.d.format) && !nvn_fmt_bc(r.v.format)) {   // the raw blocks of a BC texture through an uncompressed view (see rt_view_fmt): Metal has no such view
            RED_ONCE(86, "Metal cannot create the raw-block view of a compressed texture (NVN format %#x → view %#x): treated as an empty slot", rp->t.d.format, r.v.format);
            return NULL;
        }
        if (r.v.set_format && !mtl_view_fmt_ok(base, (MTLPixelFormat)pf, __func__)) return NULL;   // before the upgrade below, which would copy the whole texture for a view that cannot exist: an empty slot, as above
        if (r.v.set_format && tex_need_pfv(base.pixelFormat, (MTLPixelFormat)pf) && !(base.usage & MTLTextureUsagePixelFormatView)) {
            base = tex_upgrade_pfv(&rp->t, base, (MTLPixelFormat)pf);
            sg = g_ser_gen;
        }
        tex_extent extent = tex_extent_at(&r.t, base, r.v.set_levels ? r.v.base_level : 0, r.v.set_layers ? r.v.min_layer : 0);
        NSUInteger l0 = extent.level, nl = r.v.set_levels && r.v.nlevels ? r.v.nlevels : extent.levels;
        if (l0 >= base.mipmapLevelCount) { RED_ONCE(109, "texture view id %d starts at mip %lu beyond %lu levels", tid, (unsigned long)l0, (unsigned long)base.mipmapLevelCount); return NULL; }
        // A level count past the texture's levels is cut to those it has, as deko3d's Tegra descriptor writer clips the maximum level (Echoes of Wisdom: levels 1 + 7 of a seven-level texture,
        // which Metal's validation refuses)
        if (nl > extent.levels) nl = extent.levels;
        NSUInteger s0 = extent.layer;
        NSUInteger ns = base.textureType == MTLTextureType3D ? 1 : (r.v.set_layers && r.v.nlayers ? r.v.nlayers : base.arrayLength * (base.textureType == MTLTextureTypeCube || base.textureType == MTLTextureTypeCubeArray ? 6 : 1) - s0);
        MTLTextureType tt = r.v.set_target ? ttype(r.v.target, base.textureType) : base.textureType;
        // A non-array cubemap always exposes six faces (Ryujinx TextureCreateInfo.GetLayers).
        if (tt == MTLTextureTypeCube) ns = 6;
        if (tt == MTLTextureType2D && ns > 1) ns = 1;
        // #199 a view whose target and layers do not fit the texture (FIFA 22 Legacy: a cube view over a one-layer 2D texture): Metal asserts and ends the process
        //   (newSliceRange.length(1) must be a multiple of (6)). Ryujinx binds nothing for a target of other dimensions (Texture.GetTargetTexture returns null), the slot reads 0: the same here
        {   NSUInteger total = base.textureType == MTLTextureType3D ? 1 : base.arrayLength * (base.textureType == MTLTextureTypeCube || base.textureType == MTLTextureTypeCubeArray ? 6 : 1);
            int layered = base.textureType == MTLTextureType2DArray || base.textureType == MTLTextureTypeCube || base.textureType == MTLTextureTypeCubeArray;
            int bad = !ns || s0 + ns > total || (tt == MTLTextureTypeCube && (ns != 6 || !layered)) || (tt == MTLTextureTypeCubeArray && (ns % 6 || !layered)) ||
                      ((tt == MTLTextureType3D) != (base.textureType == MTLTextureType3D));
            if (bad) { RED_ONCE(181, "texture view id %d: target %d over a texture of Metal type %lu with layers %lu+%lu of %lu, which Metal cannot view: treated as an empty slot (reads 0, as Ryujinx binds nothing; first case)",
                                tid, (int)r.v.target, (unsigned long)base.textureType, (unsigned long)s0, (unsigned long)ns, (unsigned long)total); return NULL; } }
        vc_key k; memset(&k, 0, sizeof k); k.pf = pf; k.tt = (uint8_t)tt; k.l0 = (uint32_t)l0; k.nl = (uint32_t)nl; k.s0 = (uint32_t)s0; k.ns = (uint32_t)ns; memcpy(k.sw, sw, 4);
        if (!(v = vc_get(rp->t.serial, &k, base))) {
            v = need_sw ? mtl_view_sw(base, (MTLPixelFormat)pf, tt, NSMakeRange(l0, nl), NSMakeRange(s0, ns), MTLTextureSwizzleChannelsMake(sw[0], sw[1], sw[2], sw[3]))
                        : mtl_view(base, (MTLPixelFormat)pf, tt, NSMakeRange(l0, nl), NSMakeRange(s0, ns));
            if (!v) { RED_ONCE(11, "cannot create texture view id %d", tid); v = base; }
            else vc_put(rp->t.serial, rp->t.pool, &k, v);
        }
    }
    rp->view = treg_retain_view(rp, v); rp->view_rid = v.gpuResourceID._impl; rp->view_pf = (uint32_t)v.pixelFormat; rp->view_tt = (uint8_t)v.textureType; rp->view_ser = sg;
    rp->view_tbu = v.textureType == MTLTextureTypeTextureBuffer && v.buffer && (tbuf_origin(v) % tbuf_alignment((uint32_t)v.pixelFormat)) != 0; rp->view_dirty = dg; rp->view_ep = g_pkg_epoch;
    return (__bridge void *)v;
}
// Hot-path object fetch: if the table entry is valid, return the table-held pointer directly (without ARC retain / autorelease), otherwise take the slow path to build / validate. Caller holds g_rmu.
static inline __attribute__((always_inline)) void *tex_fast(int tid) {
    if (tid >= 0 && tid < g_ntreg && g_treg[tid].ok && g_treg[tid].view && g_treg[tid].view_ser == g_ser_gen && (!g_treg[tid].view_pkg || g_treg[tid].view_dirty == nvn_dirty_now() || g_treg[tid].view_ep == g_pkg_epoch)) { if (!g_pool_look) g_treg[tid].used = g_fence + 1; return g_treg[tid].view; }
    return tex_by_id_ptr(tid);
}
// The texture type the shader declares differs from the one the descriptor gives: use a compatible view. Maxwell sample instructions carry their own dimension, and a non-array instruction reading a 2D array texture reads layer 0;
// on Metal a 2D array bound to a texture2d argument is a type mismatch with undefined reads (measured: one fixed value). Super Mario 3D World + Bowser's Fury creates its pre-lighting buffer as a one-layer 2D array
// and the deferred lighting shader samples it as 2D: the ambient light of the whole picture became one colour, washed out white. 2D, 2D array, cube and cube array are all layers (below); any other mismatch is reported once. Caller holds g_rmu
static id<MTLTexture> dummy_tex(int dtt, int dpf); static uint64_t g_dummy_tex_rid[16][4];
static id<MTLTexture> tex_fit(int tid, id<MTLTexture> t, MTLTextureType want, int dpf, uint64_t *rid) {   // dpf: the declared numeric class (the zero cube below is of it)
    MTLTextureType have = t.textureType; NSUInteger ns = 0;
    // 2D, 2D array, cube and cube array are all layers to Maxwell, which keeps a cube's faces as six of them; the declared type only says how many layers the view takes (upstream reference
    // implementation, MIT: on an M4 Pro a mismatched cube reads face 0 in every direction through a cube array argument and layer 0 at every index through a 2D array argument). A cube read
    // as 2D is face 0, as a non-array sample of a 2D array is layer 0; a cube read as a cube array is a one-cube cube array view, as Ryujinx does (Texture.GetTargetTexture: CubemapArray view
    // of depth 6; Splatoon 3 10-26 binds an NVN cube to a slot its shader declares a cube array). A Metal cube's arrayLength is 1 and a cube array's counts cubes
    NSUInteger layers = have == MTLTextureType2D ? 1 : have == MTLTextureType2DArray ? t.arrayLength : have == MTLTextureTypeCube || have == MTLTextureTypeCubeArray ? t.arrayLength * 6 : 0;
    if (layers && want != have) {
        if (want == MTLTextureType2D) ns = 1;
        else if (want == MTLTextureType2DArray) ns = layers;
        else if (want == MTLTextureTypeCube && layers >= 6) ns = 6;   // a cube array read as a cube: the first cube
        else if (want == MTLTextureTypeCubeArray && layers >= 6) ns = layers / 6 * 6;
    }
    if (want == MTLTextureType2DMultisample && have == MTLTextureType2DMultisampleArray) ns = 1;   // the rest of Ryujinx's same-dimension pairs (IsSameDimensionsTarget)
    else if (want == MTLTextureType2DMultisampleArray && have == MTLTextureType2DMultisample) ns = 1;
    // A one-layer 2D texture in a cube slot has no cube view (Pokémon Legends: Z-A binds one to a cube sampler on its character creation screen, a placeholder for an environment map): the zero cube,
    // a defined read, instead of a type mismatch whose reads are undefined. The same for a 2D array of fewer than 6 layers, which is how the host holds some 2D textures (Mario Kart 8 Deluxe binds
    // an NVN 2D texture, format 0x44, at slot 10 of two pixel shaders that declare a cube there, as a race loads). Ryujinx does the same without a report: a 2D texture has no cube target
    // (Texture.GetTargetTexture → IsSameDimensionsTarget false → null), so the slot reads as unbound. A legal binding the game makes, logged once, not reported as red
    if (!ns && (want == MTLTextureTypeCube || want == MTLTextureTypeCubeArray) && (have == MTLTextureType2D || (have == MTLTextureType2DArray && t.arrayLength < 6))) {
        { static int once; if (!once++) MLOG("shader declares a cube, texture is 2D (texture ID %d): bound as the zero cube, as Ryujinx binds no texture there", tid); }
        id<MTLTexture> z = dummy_tex((int)want, dpf); *rid = g_dummy_tex_rid[want & 15][dpf & 3]; return z; }   // of the declared class (a uint cube sampler got a float zero cube, PR #490)
    // #674: a 2D / 2D array texture read as 3D has no view; tex3d_prepare copied it into a 3D texture before this draw (nvn_tex3d_bridge.h). Not copied (a format
    //   a 3D texture cannot take): nil, the caller's zero texture and report as before
    if (!ns && want == MTLTextureType3D && tid >= 0 && tid < g_ntreg) { treg_t *r3 = &g_treg[tid];
        if (r3->t3 && r3->t3_made && r3->t3_of == (__bridge void *)t) { *rid = r3->t3_rid; return (__bridge id<MTLTexture>)r3->t3; }
        return nil; }
    if (!ns || tid < 0 || tid >= g_ntreg) return nil;   // no view bridges it: the caller reports it (tex_mis_note)
    treg_t *r = &g_treg[tid];
    if (r->alt && r->alt_of == (__bridge void *)t && r->alt_type == (uint8_t)want) { *rid = r->alt_rid; return (__bridge id<MTLTexture>)r->alt; }
    treg_drop_alt(r);
    // A view's level / slice ranges are relative to its source texture, so a view of t would start at t's own level 0 / layer 0: build it from t's parent at the offset t stands at
    // (a mip- or layer-offset view read through a type-compatible view would otherwise take the parent's first levels and layers). l0 / s0 are 0 and base is t when t is not a view
    id<MTLTexture> base = t.parentTexture ? t.parentTexture : t;
    NSUInteger l0 = t.parentTexture ? t.parentRelativeLevel : 0, s0 = t.parentTexture ? t.parentRelativeSlice : 0;
    id<MTLTexture> v = mtl_view_sw(base, t.pixelFormat, want, NSMakeRange(l0, t.mipmapLevelCount), NSMakeRange(s0, ns), t.swizzle);
    if (!v) { RED_ONCE(77, "cannot create a type-compatible texture view: %lu → %lu (texture ID %d)", (unsigned long)have, (unsigned long)want, tid); return nil; }
    r->alt = treg_retain_view(r, v); r->alt_of = (__bridge void *)t; r->alt_type = (uint8_t)want; r->alt_rid = v.gpuResourceID._impl;
    *rid = r->alt_rid; return v;
}
// tex_fit for an element of a handle array (TEXD, TEXU arrays): every element is declared as the type of the one the shader picks, and the others hold whatever the slots or handles do.
// A 2D texture in a cube array is one the shader does not pick there (Paper Mario: The Thousand-Year Door's cube samples pick slot 13 or 28, beside 2D textures in the others): nil, so the
// caller binds the zero cube as tex_fit would, without the type mismatch report
static id<MTLTexture> tex_fit_elem(int tid, id<MTLTexture> t, MTLTextureType want, uint64_t *rid) {
    if ((want == MTLTextureTypeCube || want == MTLTextureTypeCubeArray) && (t.textureType == MTLTextureType2D || (t.textureType == MTLTextureType2DArray && t.arrayLength < 6))) return nil;
    return tex_fit(tid, t, want, NVN_DPF_FLOAT, rid);
}
// A texture type mismatch no view bridges, reported once per shader and texture slot with what is bound: one report per run used to hide that Hyrule Warriors: Age of Calamity has
// thousands of shaders reading its light and decal lists, buffer textures, through slots translated as 2D. For a buffer texture: its element count and how far its offset in the
// pool buffer is from the alignment a linear texture there needs. The total goes on the memory stats line. Caller holds g_rmu
static uint64_t g_tex_mis_n, g_tex_mis_shown;
// The game's start-up placeholder in a slot of another dimension (one first-party title: texture ID 258 = serial 6, 4x4 RGBA8 2D, which it binds to slot 0 of every stage and leaves in
//   slots its model shader variants declare 3D): nothing a lookup got wrong, and reading 0 there is what Ryujinx does, so a plain line, not a red one (it kept showing up as a lead in
//   triage, 271 logs). Placeholder = created among the first textures (serial < 64) and at most 4x4x1 with one level. Pure, t_nvn_tex_mis_placeholder tests it
static int tex_mis_placeholder(uint64_t serial, unsigned long w, unsigned long h, unsigned long d, unsigned long layers, unsigned long levels) {
    return serial && serial < 64 && w <= 4 && h <= 4 && d <= 1 && layers <= 1 && levels <= 1;
}
// A 3D texture in a slot the shader declares 2D / 2D array: the game left another draw's 3D texture bound (one title's layout UI shader, 2cb15d249f23ab19, keeps an 8x8x8 R11G11B10F
//   3D texture, a colour-grading lookup table, in its third texture slot; the dialog window it draws is intact on screen). Metal has no 2D view of a 3D texture, so the slot reads 0;
//   Ryujinx binds nothing there either (Texture.GetTargetTexture: IsSameDimensionsTarget is false for 3D against 2D) and reads 0 too. A plain line naming that, not a red one, so red
//   stays for what needs looking at. Narrow on purpose: the other way round, a 2D texture read as 3D, the hardware samples the texture's own texels (#674, the tex3d bridge copies
//   them), so a 2D-in-3D slot left without the bridge stays red, as do buffer textures, 1D and multisample mismatches. Pure, t_nvn_tex_mis_placeholder tests it
static int tex_mis_3d_in_2d(unsigned long want, unsigned long have) {
    return have == MTLTextureType3D && (want == MTLTextureType2D || want == MTLTextureType2DArray);
}
uint64_t mtl_tex_mis_count(void) { return g_tex_mis_n; }
static void tex_mis_note(NvShader *sh, int stage, int slot, int tid, id<MTLTexture> t, MTLTextureType want, const char *outcome) {
    g_tex_mis_n++;
    if (slot < 0 || slot >= 256 || (sh->mis[slot >> 6] >> (slot & 63) & 1)) return;
    sh->mis[slot >> 6] |= 1ull << (slot & 63);
    if (g_tex_mis_shown++ >= 64) return;
    const tex_t *tt = tid >= 0 && tid < g_ntreg && g_treg[tid].ok ? &g_treg[tid].t : NULL;
    char bt[96] = "";
    if (t.textureType == MTLTextureTypeTextureBuffer) {
        NSUInteger off = tbuf_origin(t);
        snprintf(bt, sizeof bt, ", %lu elements at pool offset %lu, %lu past the buffer alignment",
                 (unsigned long)t.width, (unsigned long)off, (unsigned long)(off % tbuf_alignment((uint32_t)t.pixelFormat)));
    }
    int ph = tt && tex_mis_placeholder(tt->serial, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.depth, (unsigned long)t.arrayLength, (unsigned long)t.mipmapLevelCount);
    int d3 = tt && !ph && tex_mis_3d_in_2d((unsigned long)want, (unsigned long)t.textureType);
    // 尺寸与创建序号一并打出（11-19 定性：红行里约 56% 是开局占位小贴图；有一款游戏的 ID 263 不算占位、原因读不出——序号 ≥ 64 还是比 4x4 大，下一批诊断看这里）
    MLOG("%stexture type mismatch: shader %s (stage %d) declares slot %d as Metal type %lu, texture ID %d is type %lu (NVN target %d, format %#x, Metal format %lu, serial %llu, %lux%lux%lu, layers %lu, levels %lu%s); %s%s",
         ph || d3 ? "" : "【红】 ", sh->key, stage, slot, (unsigned long)want, tid, (unsigned long)t.textureType, tt ? (int)tt->d.target : -1, tt ? (unsigned)tt->d.format : 0u, (unsigned long)t.pixelFormat,
         tt ? (unsigned long long)tt->serial : 0ull, (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.depth, (unsigned long)t.arrayLength, (unsigned long)t.mipmapLevelCount, bt, outcome,
         ph ? " (the game's start-up placeholder texture)" : d3 ? " (游戏绑了不同维度的贴图：3D 贴图在声明 2D 的槽，Ryujinx 同样不绑、读 0；真机可能取第 0 层)" : "");
}
// Alpha from red: the fragment shaders the game profile's alpha_from_red lists read a single-channel render target whose channel mapping is exactly (R, 0, 0, 1) as (R, 0, 0, R).
// A workaround for NintendoWare layout captures (two first-party games): the game rebuilds each capture on the same storage with its own mapping ((1, 1, 1, R) for an A8 capture), which was lost while
// nvnTextureCompare ignored the mapping and left the creation-time (R, 0, 0, 1), alpha always 1 (hard-edged prompt boxes, white coin cards). Since that fix it no longer fires (docs/agents/04-graphics.md).
// Only render targets qualify (captures always are; asset and CPU-written textures are not). DM_NVN_ALPHA_RED=0 turns it off, <keys,...> replaces the list. Caller holds g_rmu
static char g_afr_keys[48][20]; static int g_afr_nk = -1;
static int afr_want(NvShader *sh) {
    if (!sh->afr) {
        if (g_afr_nk < 0) { g_afr_nk = 0; const char *e = getenv("DM_NVN_ALPHA_RED"), *src = e && *e ? e : DM_GAME_ALPHA_FROM_RED;
            if (strcmp(src, "0")) for (const char *q = src; *q && g_afr_nk < 48;) { size_t n = strcspn(q, ", "); if (n) { if (n > 16) n = 16; memcpy(g_afr_keys[g_afr_nk], q, n); g_afr_keys[g_afr_nk++][n] = 0; } q += n; q += strspn(q, ", "); }
            if (g_afr_nk) MLOG("single-channel texture alpha from red: %s%s", src, e && *e ? " (DM_NVN_ALPHA_RED)" : " (profile key alpha_from_red)"); }
        sh->afr = 1; for (int i = 0; i < g_afr_nk; i++) if (!strncmp(sh->key, g_afr_keys[i], strlen(g_afr_keys[i]))) sh->afr = 2;
    }
    return sh->afr == 2;
}
static id<MTLTexture> tex_alpha_red(int tid, id<MTLTexture> t, uint64_t *rid) {
    MTLPixelFormat pf = t.pixelFormat; MTLTextureSwizzleChannels sw = t.swizzle;
    if (pf != MTLPixelFormatR8Unorm && pf != MTLPixelFormatR16Unorm && pf != MTLPixelFormatR16Float && pf != MTLPixelFormatR32Float) return nil;
    if (sw.red != MTLTextureSwizzleRed || sw.green != MTLTextureSwizzleZero || sw.blue != MTLTextureSwizzleZero || sw.alpha != MTLTextureSwizzleOne || tid < 0 || tid >= g_ntreg) return nil;
    id<MTLTexture> base = t.parentTexture ? t.parentTexture : t;
    treg_t *r = &g_treg[tid];
    if ([tex_get(r->t.serial) isKindOfClass:[NvPkg class]] || !(base.usage & MTLTextureUsageRenderTarget)) return nil;   // packaged (CPU-written) textures are not render targets here, though they carry the usage (tex_desc)
    if (r->ar && r->ar_of == (__bridge void *)t) { *rid = r->ar_rid; return (__bridge id<MTLTexture>)r->ar; }
    treg_drop_ar(r);
    NSUInteger l0 = t.parentTexture ? t.parentRelativeLevel : 0, s0 = t.parentTexture ? t.parentRelativeSlice : 0;
    NSUInteger ns = t.textureType == MTLTextureType3D ? 1 : t.arrayLength * (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    id<MTLTexture> v = mtl_view_sw(base, pf, t.textureType, NSMakeRange(l0, t.mipmapLevelCount), NSMakeRange(s0, ns),
                                   MTLTextureSwizzleChannelsMake(MTLTextureSwizzleRed, MTLTextureSwizzleZero, MTLTextureSwizzleZero, MTLTextureSwizzleRed));
    if (!v) { RED_ONCE(82, "cannot create the alpha-from-red view (texture ID %d format %lu)", tid, (unsigned long)pf); return nil; }
    { static int once; if (!once++) MLOG("single-channel texture alpha from red: first case texture ID %d %lux%lu", tid, (unsigned long)t.width, (unsigned long)t.height); }
    r->ar = treg_retain_view(r, v); r->ar_of = (__bridge void *)t; r->ar_rid = v.gpuResourceID._impl;
    *rid = r->ar_rid; return v;
}
// Pixel class of a Metal format as a shader's texture type sees it (NVN_DPF_*): the Uint / Sint formats, everything else reads as float
static int mtl_pf_dpf(MTLPixelFormat pf) {
    switch ((int)pf) {
        case 13: case 23: case 33: case 53: case 63: case 73: case 91: case 103: case 113: case 123: return NVN_DPF_UINT;
        case 14: case 24: case 34: case 54: case 64: case 74: case 104: case 114: case 124: return NVN_DPF_SINT;
    }
    return NVN_DPF_FLOAT;
}
// An image slot the shader declares as uint / int holding a texture of another class: on the Switch the shader's image format decides how the texel's bits are read. FINAL FANTASY TACTICS -
// The Ivalice Chronicles' UI composite blends into the RGBA8 window texture in software, loading it as r32ui and unpacking the four bytes (uirender.tec, fragment 4cf1975ed1e36590); bound as
// it was, an RGBA8Unorm texture in a texture2d<uint> argument read undefined values and translucent UI came out yellow and white. The slot gets a view of the same texel size in the
// shader's class; a texture made without the format-view usage is upgraded before the next draw pass (img_fit_upgrade), three textures in that game. Caller holds g_rmu
// 缓冲上建的贴图（缓冲贴图 TextureBuffer，或池缓冲上建的 2D 行贴图：池表缓冲贴图 ptba、每行包装取 tbuf_as_2d）换一种像素格式读写：在同一缓冲、同一偏移与行距上另建一张
//   （同字节宽的格式，字节一一对应）。不能走格式视图：Metal 不给挂缓冲的贴图保留格式视图用途（tex_upgrade 会把它去掉），等升级只会每遍重来、槽一直是替身
//   （12-18 D-HG3B：一款足球游戏的 8x1 RGBA32Uint 池表缓冲贴图升级 22969 次，球员皮肤 / 头部全没画）。新建的是自己常驻的对象（im_buf）
static int tex_on_buf(id<MTLTexture> t) { return t.buffer != nil && (t.textureType == MTLTextureTypeTextureBuffer || t.textureType == MTLTextureType2D); }
static id<MTLTexture> buf_tex_view(id<MTLTexture> t, MTLPixelFormat pf, MTLTextureUsage usage) {
    MTLTextureDescriptor *d;
    if (t.textureType == MTLTextureTypeTextureBuffer) d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:pf width:t.width resourceOptions:t.buffer.resourceOptions usage:usage];
    else { d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:t.width height:t.height mipmapped:NO]; d.resourceOptions = t.buffer.resourceOptions; d.usage = usage; }
    id<MTLTexture> v = [t.buffer newTextureWithDescriptor:d offset:t.bufferOffset bytesPerRow:t.bufferBytesPerRow];
    tbuf_set_origin(v, tbuf_origin(t));
    if (v) res_add(v);
    return v;
}
static int g_imfit_pend[16];
static void img_fit_upgrade(void) {
    rmu_lock();
    for (int i = 0; i < g_imfit_npend; i++) { int tid = g_imfit_pend[i];
        if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) continue;
        id<MTLTexture> b = tex_mtl(&g_treg[tid].t); if (b.parentTexture) b = b.parentTexture;
        if (b && !(b.usage & MTLTextureUsagePixelFormatView)) tex_upgrade_pfv(&g_treg[tid].t, b, MTLPixelFormatR32Uint); }
    g_imfit_npend = 0;
    rmu_unlock();
}
static void img_fit_note(int tid) {   // queued for img_fit_upgrade (once). Caller holds g_rmu
    for (int i = 0; i < g_imfit_npend; i++) if (g_imfit_pend[i] == tid) return;
    if (g_imfit_npend < 16) g_imfit_pend[g_imfit_npend++] = tid;
}
// A texture bound to an image slot that was made without the shader-write usage: the NVN object lacks NVN_TEXTURE_FLAGS_IMAGE, which the Switch's hardware does not check (Ryujinx gives
// every storage-capable format the storage usage). The Witcher 3 makes its 1x1 R32F eye-adaptation values with COMPRESSIBLE only and has a compute kernel write them as images: bound as
// the dummy, every write was lost, exposure stayed at its initial value and the direct picture was overexposed (10-26; the renderer does not overexpose). The texture is upgraded in place
// (tex_upgrade, as for format views) before the next pass or dispatch; a dispatch scans its own image slots first (img_wr_prescan), so even its first writes land.
// Depth / stencil and block-compressed formats take no shader writes and keep the dummy. Caller holds g_rmu
static int g_imwr_pend[16];
static void img_wr_note(int tid) {
    if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok || fmt_compressed(g_treg[tid].t.d.format)) return;
    for (int i = 0; i < g_imwr_npend; i++) if (g_imwr_pend[i] == tid) return;
    if (g_imwr_npend < 16) g_imwr_pend[g_imwr_npend++] = tid;
}
static void img_wr_upgrade(void) {
    rmu_lock();
    for (int i = 0; i < g_imwr_npend; i++) { int tid = g_imwr_pend[i];
        if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) continue;
        id<MTLTexture> b = tex_mtl(&g_treg[tid].t); if (b.parentTexture) b = b.parentTexture;
        if (b && !(b.usage & MTLTextureUsageShaderWrite) && !mtl_fmt_depth(b.pixelFormat)) tex_upgrade(&g_treg[tid].t, b, MTLTextureUsageShaderWrite, b.pixelFormat); }
    g_imwr_npend = 0;
    rmu_unlock();
}
// The same view, in the texture's own class, for a swizzled view (the channel mapping of tex_by_id): Metal gives a swizzled view only the read usage (a base of usage 0x7, a view of 0x1),
// so an RGBX8 or RGB565 image was bound as the dummy and its writes were lost. An image takes no channel mapping, as a Vulkan storage image view must have the identity swizzle
static MTLPixelFormat pf_int32_to_float(MTLPixelFormat pf) {
    switch (pf) {
        case MTLPixelFormatR32Uint: case MTLPixelFormatR32Sint: return MTLPixelFormatR32Float;
        case MTLPixelFormatRG32Uint: case MTLPixelFormatRG32Sint: return MTLPixelFormatRG32Float;
        case MTLPixelFormatRGBA32Uint: case MTLPixelFormatRGBA32Sint: return MTLPixelFormatRGBA32Float;
        default: return MTLPixelFormatInvalid;
    }
}
static id<MTLTexture> img_fit(int tid, id<MTLTexture> t, int dpf, uint64_t *rid) {
    size_t n = mtl_pf_bytes(t.pixelFormat); int u = dpf == NVN_DPF_UINT;
    MTLPixelFormat fpf = dpf == NVN_DPF_FLOAT ? pf_int32_to_float(t.pixelFormat) : MTLPixelFormatInvalid;
    int cls = fpf != MTLPixelFormatInvalid || (dpf != NVN_DPF_FLOAT && mtl_pf_dpf(t.pixelFormat) != dpf);
    MTLPixelFormat pf = fpf != MTLPixelFormatInvalid ? fpf : !cls ? t.pixelFormat : n == 1 ? (u ? MTLPixelFormatR8Uint : MTLPixelFormatR8Sint) : n == 2 ? (u ? MTLPixelFormatR16Uint : MTLPixelFormatR16Sint) : n == 4 ? (u ? MTLPixelFormatR32Uint : MTLPixelFormatR32Sint)
                      : n == 8 ? (u ? MTLPixelFormatRG32Uint : MTLPixelFormatRG32Sint) : n == 16 ? (u ? MTLPixelFormatRGBA32Uint : MTLPixelFormatRGBA32Sint) : MTLPixelFormatInvalid;
    id<MTLTexture> base = t.parentTexture ? t.parentTexture : t;
    if (pf == MTLPixelFormatInvalid || tid < 0 || tid >= g_ntreg) {
        RED_ONCE(106, "image read as %s in the shader, texture of Metal format %lu (texture ID %d): no view of that class, the slot gets the dummy image", u ? "uint" : "int", (unsigned long)t.pixelFormat, tid); return nil; }
    int is_tbuf = tex_on_buf(t);
    if (cls && !is_tbuf && !(base.usage & MTLTextureUsagePixelFormatView)) {   // made without the format-view usage (it costs lossless compression, so textures get it only when needed): upgraded before the next
        img_fit_note(tid);   // draw pass opens, as an upgrade copies the texture and so cannot run inside this draw's pass; until then the slot gets the dummy image (a dispatch upgrades its own first: img_wr_prescan)
        return nil; }
    treg_t *r = &g_treg[tid];
    if (r->im && r->im_of == (__bridge void *)t && ((__bridge id<MTLTexture>)r->im).pixelFormat == pf) { *rid = r->im_rid; return (__bridge id<MTLTexture>)r->im; }
    treg_drop_im(r);
    id<MTLTexture> v = nil;
    if (is_tbuf) {
        MTLTextureUsage u_ = (t.usage & ~MTLTextureUsageShaderAtomic) | (pf_r32i(pf) && tex_atomic_usage(t) ? MTLTextureUsageShaderAtomic : 0);
        v = buf_tex_view(t, pf, u_);
        if (v && (u_ & MTLTextureUsageShaderAtomic)) tex_note_atomic(v);
    } else {
        NSUInteger l0 = t.parentTexture ? t.parentRelativeLevel : 0, s0 = t.parentTexture ? t.parentRelativeSlice : 0;
        NSUInteger ns = t.textureType == MTLTextureType3D ? 1 : t.arrayLength * (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray ? 6 : 1);
        v = mtl_view(base, pf, t.textureType, NSMakeRange(l0, t.mipmapLevelCount), NSMakeRange(s0, ns));
    }
    if (!v) { RED_ONCE(107, "cannot create the image view of class %s (texture ID %d, Metal format %lu)", dpf == NVN_DPF_FLOAT ? "float" : u ? "uint" : "int", tid, (unsigned long)t.pixelFormat); return nil; }
    { static int once; if (cls && !once++) MLOG("image read in another class than its texture: first case texture ID %d Metal format %lu → %lu", tid, (unsigned long)t.pixelFormat, (unsigned long)pf); }
    r->im = treg_retain_view(r, v); r->im_of = (__bridge void *)t; r->im_rid = v.gpuResourceID._impl; r->im_buf = (uint8_t)is_tbuf;
    *rid = r->im_rid; return v;
}
// A 32-bit integer texture in a texture slot the shader declares float (upstream (MIT) f08387336): a shader with no type answer declares float, as only the host knows the texture's format, and
// reading an integer texture through a float declaration is undefined in Metal (Metroid Prime Remastered's clustered lighting fetches its R32Uint light grid through texture2d<float> and takes the
// bits back with as_type<int>: right on an M6, wrong light offsets reported on an M2). The slot gets the float view of the same texel size, whose reads hand the stored bits over unchanged; 8 / 16-bit
// integer formats have no such float format and stay as they are. Shares img_fit's view cache and its format-view upgrade (g_imfit_pend); until the upgrade it is bound as is. Caller holds g_rmu
static id<MTLTexture> tex_float_fit(int tid, id<MTLTexture> t, uint64_t *rid) {
    MTLPixelFormat pf = pf_int32_to_float(t.pixelFormat);
    if (pf == MTLPixelFormatInvalid || tid < 0 || tid >= g_ntreg) return nil;
    int is_tbuf = tex_on_buf(t);
    if (t.textureType == MTLTextureTypeTextureBuffer && !is_tbuf) return nil;
    id<MTLTexture> base = t.parentTexture ? t.parentTexture : t;
    if (!is_tbuf && !(base.usage & MTLTextureUsagePixelFormatView)) { img_fit_note(tid); return nil; }
    treg_t *r = &g_treg[tid];
    if (r->im && r->im_of == (__bridge void *)t && ((__bridge id<MTLTexture>)r->im).pixelFormat == pf) { *rid = r->im_rid; return (__bridge id<MTLTexture>)r->im; }
    treg_drop_im(r);
    id<MTLTexture> v = nil;
    if (is_tbuf) v = buf_tex_view(t, pf, MTLTextureUsageShaderRead);
    else {
        NSUInteger l0 = t.parentTexture ? t.parentRelativeLevel : 0, s0 = t.parentTexture ? t.parentRelativeSlice : 0;
        NSUInteger ns = t.textureType == MTLTextureType3D ? 1 : t.arrayLength * (t.textureType == MTLTextureTypeCube || t.textureType == MTLTextureTypeCubeArray ? 6 : 1);
        v = mtl_view_sw(base, pf, t.textureType, NSMakeRange(l0, t.mipmapLevelCount), NSMakeRange(s0, ns), t.swizzle);
    }
    if (!v) { RED_ONCE(103, "cannot create the float view of an integer texture (texture ID %d, Metal format %lu)", tid, (unsigned long)t.pixelFormat); return nil; }
    { static int once; if (!once++) MLOG("integer texture sampled as float: first case texture ID %d Metal format %lu read through format %lu", tid, (unsigned long)t.pixelFormat, (unsigned long)pf); }
    r->im = treg_retain_view(r, v); r->im_of = (__bridge void *)t; r->im_rid = v.gpuResourceID._impl; r->im_buf = (uint8_t)is_tbuf;
    *rid = r->im_rid; return v;
}
// Only bindings with actual native atomic calls lose texture compression. Do
// this before opening an encoder, preserving all texels and shared pool views.
// st: the NVN stage whose bindings these are (S.img / S.ubo of that stage). IMG and IMGU (handle in a uniform buffer) both: the texture ID as encode_args binds it (img_tid);
//   11-07 No Man's Sky's spot light lists and depth reprojection make their atomics on IMGU images (before that the translator refused them, see Dsh.cs Reflect)
static int img_tid(const nvn_rbind *b, int st);
static void img_wr_prescan(NvShader *sh, int nvn_stage);
static int img_atomic_prepare(NvShader *sh, int st) {
    if (!sh || !sh->rf.has_atomic_image) return 1;
    int ok = 1;
    rmu_lock();
    for (int i = 0; i < sh->rf.nb && ok; i++) { const nvn_rbind *r = &sh->rf.b[i];
        if (!r->atomic_image || !(r->kind == NVN_RB_IMGU || (r->kind == NVN_RB_IMG && r->reg < 32))) continue;
        int tid = img_tid(r, st);
        if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) continue;   // unbound: a correctly typed atomic sink
        id<MTLTexture> t = tex_by_id(tid), base = t; while (base.parentTexture) base = base.parentTexture;
        MTLPixelFormat pf = r->dpf == NVN_DPF_UINT ? MTLPixelFormatR32Uint : MTLPixelFormatR32Sint;
        if (t && t.textureType == (MTLTextureType)r->dtt && r->dpf != NVN_DPF_FLOAT && tex_rgba_atomic_alias(base)) {   // RGBA8 as an R32 integer image: R32 storage under it (tex_upgrade)
            id<MTLTexture> up = tex_upgrade(&g_treg[tid].t, base, MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic, pf);
            if (up != base) { while (up.parentTexture) up = up.parentTexture; base = up; t = tex_by_id(tid); args_dirty_all(); }
        }
        if (!t || t.textureType != (MTLTextureType)r->dtt ||
            (base.pixelFormat != MTLPixelFormatR32Uint && base.pixelFormat != MTLPixelFormatR32Sint)) {
            RED_ONCE(128, "native image atomic binding is unsupported (texture ID %d, type %lu, format %lu; shader needs type %u R32 integer); command skipped", tid, (unsigned long)t.textureType, (unsigned long)base.pixelFormat, r->dtt);
            ok = 0; continue;
        }
        MTLTextureUsage need = MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite | MTLTextureUsageShaderAtomic;
        if (t.pixelFormat != pf && !base.buffer) need |= MTLTextureUsagePixelFormatView;   // Metal does not preserve PixelFormatView on MTLTextureTypeTextureBuffer; img_fit creates views from base.buffer directly
        MTLTextureUsage visible = need & ~MTLTextureUsageShaderAtomic;
        if ((base.usage & visible) != visible || !tex_atomic_usage(base)) {
            base = tex_upgrade(&g_treg[tid].t, base, need, pf); while (base.parentTexture) base = base.parentTexture;
            if ((base.usage & visible) != visible || !tex_atomic_usage(base)) {
                RED_ONCE(129, "native image atomic texture usage upgrade failed (texture ID %d); command skipped", tid);
                ok = 0;
            }
        }
    }
    rmu_unlock();
    return ok;
}
static inline __attribute__((always_inline)) uint64_t tex_fast_rid(int tid, void **out) {
    if (tid >= 0 && tid < g_ntreg && g_treg[tid].ok && g_treg[tid].view && g_treg[tid].view_ser == g_ser_gen && (!g_treg[tid].view_pkg || g_treg[tid].view_dirty == nvn_dirty_now() || g_treg[tid].view_ep == g_pkg_epoch)) { if (!g_pool_look) g_treg[tid].used = g_fence + 1; if (out) *out = g_treg[tid].view; return g_treg[tid].view_rid; }
    void *tp = tex_by_id_ptr(tid); __unsafe_unretained id<MTLTexture> t = (__bridge id<MTLTexture>)tp; if (out) *out = tp; return t ? t.gpuResourceID._impl : 0;
}
// Buffer textures of a format the host expands (nvn_fmt_expanded: three-component RGB8 / 16 / 32, *_UI2F / *_I2F, RGB10A2 signed): Metal has no such texture buffer format,
//   so they bound the dummy (Warriors Abyss 11-01: "buffer texture format 0x22 not mapped"; an effect read zeros). At the binding the elements are expanded (nvn_fmt_expand, the
//   same expansion as a texture upload: the fourth component 1, as Maxwell's fetch fills a missing component) in this submission's arena, and a texture buffer in the expanded
//   format over that copy is bound. Once per texture and submission; a replaced texture is released after the GPU is done with it. The copy is the bytes as the CPU sees them at
//   encode: GPU writes queued on them in this submission are reported. Caller holds g_rmu
static id<MTLTexture> tbuf_expand(int tid, int rows2d, uint64_t *rid) {   // rows2d: the shader reads it by wrapped 1D fetches (nvn_refl f1d, as tbuf_as_2d): a 2D form of rows over the copy
    if (tid < 0 || tid >= g_ntreg || !g_treg[tid].ok) return nil;
    const tex_t *t = &g_treg[tid].t; int f = t->d.format; uint32_t upf = 0; int db = 0, bw, bh, sb = nvn_fmt_bpb(f, &bw, &bh);
    if (t->d.target != 10 || !nvn_fmt_expanded((uint32_t)f, &upf, &db) || !db || !sb || !t->mem || !t->d.width) return nil;
    static struct { uint64_t sub, ser; int rows2d; __strong id<MTLTexture> tx; } c[64]; static int next;
    for (int i = 0; i < 64; i++) if (c[i].tx && c[i].sub == g_arena_gen && c[i].ser == t->serial && c[i].rows2d == rows2d) { *rid = c[i].tx.gpuResourceID._impl; return c[i].tx; }
    uint64_t n = t->d.width, src = (uint64_t)t->mem;
    const uint8_t *hs = nvn_host_ptr(src, n * sb); if (!hs) { RED_ONCE(130, "buffer texture ser=%llu (format %#x, %llu elements) is not readable on the CPU: the dummy is bound", (unsigned long long)t->serial, f, (unsigned long long)n); return nil; }
    if (pend_hits(src, n * sb)) RED_ONCE(131, "buffer texture ser=%llu (format %#x) has GPU writes queued in this submission: expanded from the bytes before them", (unsigned long long)t->serial, f);
    MTLPixelFormat pf = (MTLPixelFormat)upf;
    NSUInteger al = [g_dev minimumLinearTextureAlignmentForPixelFormat:pf]; uint32_t w = (uint32_t)n, h = 1, rw = 0; size_t row = ((size_t)n * db + al - 1) / al * al;
    // exact (rows2d 2): rows sized to the element count when they fit; otherwise the fixed rows, whose tail this copy zero-fills, so a read past the buffer still reads 0
    if (rows2d) { if (!(rows2d == 2 && nvn_tbuf_rows_exact(n, (uint32_t)db, (uint32_t)al, &w, &h, &rw)) && !nvn_tbuf_rows((uint32_t)n, (uint32_t)db, (uint32_t)al, &w, &h, &rw)) { RED_ONCE(133, "buffer texture ser=%llu (format %#x, %llu elements) has no 2D-row form for a wrapped 1D fetch: the slot reads 0", (unsigned long long)t->serial, f, (unsigned long long)n); return nil; } row = rw; }
    size_t total = row * h;
    id<MTLBuffer> b; size_t off = arena_alloc(total, &b); uint8_t *d = (uint8_t *)b.contents + off; const uint8_t *s = hs;
    memset(d, 0, total);
    for (uint32_t y = 0; y < h; y++) {   // one row of w elements at a time (a texture buffer is one row of n)
        uint64_t i0 = (uint64_t)y * w; if (i0 >= n) break;
        nvn_fmt_expand((uint32_t)f, s + i0 * sb, (size_t)w * sb, (uint32_t)MIN((uint64_t)w, n - i0), 1, d + (size_t)y * row, row);
    }
    MTLTextureDescriptor *td;
    if (rows2d) { td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:w height:h mipmapped:NO]; td.resourceOptions = b.resourceOptions; td.usage = MTLTextureUsageShaderRead; }
    else td = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:pf width:n resourceOptions:b.resourceOptions usage:MTLTextureUsageShaderRead];
    id<MTLTexture> tx = [b newTextureWithDescriptor:td offset:off bytesPerRow:row];
    if (!tx) { RED_ONCE(132, "cannot create the expanded copy of buffer texture ser=%llu (format %#x, %llu elements)", (unsigned long long)t->serial, f, (unsigned long long)n); return nil; }
    int k = next++ % 64; if (c[k].tx) defer_obj_release(c[k].tx);
    c[k].sub = g_arena_gen; c[k].ser = t->serial; c[k].rows2d = rows2d; c[k].tx = tx;
    static int said; if (!said++) MLOG("buffer texture (format %#x, %llu elements): expanded at the binding%s (tbuf_expand)", f, (unsigned long long)n, rows2d ? ", as 2D rows for wrapped 1D fetches" : "");
    *rid = tx.gpuResourceID._impl; return tx;
}
static MTLSamplerAddressMode wrapm(int w) { return (MTLSamplerAddressMode)nvn_samp_wrap(w); }   // the one NVN wrap table (nvn_red.h)
static MTLSamplerDescriptor *samp_desc(samp_par p);
// How many different sampler descriptions the app holds (gap #14 of the older-GPU audit): each registered sampler ID gets its own MTLSamplerState, but what an argument buffer may
//   reference is bounded by the device's distinct samplers (maxArgumentBufferSamplerCount: 996 on Apple7 / Apple8, 500,000 from Apple9), and identical descriptions are one sampler to the
//   driver. Counted by description (the NVN parameters plus which variant: as is, horizontal clamp, border black / white), logged as it doubles from 64 and red once past the limit, so a
//   diagnosis says how close a game gets before anything merges descriptions. Caller holds g_rmu
//   Live counts: a state released (its ID registered again) drops its description's count, and a description with none left no longer counts
static nvn_hmap g_samp_desc = {.klen = 8}; static uint64_t g_samp_states, g_samp_distinct, g_samp_peak;   // live sampler states, live distinct descriptions, the most distinct at once
static uint64_t samp_hash(const samp_par *p, int variant) {
    uint64_t h = 1469598103934665603ull; const uint8_t *b = (const uint8_t *)p;
    for (size_t i = 0; i < sizeof *p; i++) h = (h ^ b[i]) * 1099511628211ull;
    return (h ^ (uint64_t)variant) * 1099511628211ull;
}
static void samp_note(const samp_par *p, int variant) {
    uint64_t h = samp_hash(p, variant); uintptr_t n = (uintptr_t)nvn_hm_get(&g_samp_desc, &h);
    nvn_hm_put(&g_samp_desc, &h, (void *)(n + 1)); g_samp_states++;
    if (n) return;
    if (++g_samp_distinct <= g_samp_peak) return;
    g_samp_peak = g_samp_distinct; uint64_t lim = g_dev.maxArgumentBufferSamplerCount;
    if (g_samp_peak >= 64 && !(g_samp_peak & (g_samp_peak - 1))) MLOG("samplers: %llu different descriptions in %llu sampler states (device limit %llu)", (unsigned long long)g_samp_peak, (unsigned long long)g_samp_states, (unsigned long long)lim);
    if (g_samp_peak == lim + 1) MLOG("【红】 samplers: %llu different descriptions at once, past the device's %llu: argument buffers may reference more distinct samplers than the GPU holds", (unsigned long long)g_samp_peak, (unsigned long long)lim);
}
static void samp_drop(const samp_par *p, int variant) {
    uint64_t h = samp_hash(p, variant); uintptr_t n = (uintptr_t)nvn_hm_get(&g_samp_desc, &h); if (!n) return;
    g_samp_states--;
    if (n > 1) { nvn_hm_put(&g_samp_desc, &h, (void *)(n - 1)); return; }
    nvn_hm_del(&g_samp_desc, &h); g_samp_distinct--;
}
static id<MTLSamplerState> samp_by_id(int sid) {   // Caller holds g_rmu
    if (sid < 0 || sid >= g_nsreg || !g_sreg_ok[sid]) { RED_ONCE(12, "sampler ID %d not registered", sid); return nil; }
    if (g_sview[sid]) return (__bridge id<MTLSamplerState>)g_sview[sid];
    id<MTLSamplerState> s = [g_dev newSamplerStateWithDescriptor:samp_desc(g_sreg[sid])];
    if (s) { g_sview[sid] = (void *)CFBridgingRetain(s); g_srid[sid] = s.gpuResourceID._impl; samp_note(&g_sreg[sid], 0); }
    return s;
}
// S2Arm widen (族 2, widen_glue.inc g_wd_uvext): the same sampler with horizontal clamp-to-edge, for a widened overlay whose sampling is extended past [0,1]
//   (a texture with smooth edges: a repeat would wrap the far edge in, a seamless tile keeps the original sampler). Caller holds g_rmu; 0 = none
static uint64_t samp_clamp_rid(int sid, void **obj) {
    static void *view[4096]; static uint64_t rid[4096];
    if (sid <= 0 || sid >= g_nsreg || sid >= 4096 || !g_sreg_ok[sid]) return 0;
    if (!view[sid]) { MTLSamplerDescriptor *d = samp_desc(g_sreg[sid]); d.sAddressMode = MTLSamplerAddressModeClampToEdge;
        id<MTLSamplerState> s = [g_dev newSamplerStateWithDescriptor:d]; if (!s) return 0; view[sid] = (void *)CFBridgingRetain(s); rid[sid] = s.gpuResourceID._impl; samp_note(&g_sreg[sid], 1); }
    *obj = view[sid]; return rid[sid];
}
// The sampler of ID sid with a transparent black (white 0) / opaque white (white 1) border colour, all else the same (samp_desc): the two samples the emulation variant mixes a custom
//   border colour from (nvn_red.h, se_bind). Caller holds g_rmu; 0 = none (se_bind then leaves the border flag off)
static uint64_t samp_border_rid(int sid, int white) {
    if (sid <= 0 || sid >= g_nsreg || !g_sreg_ok[sid]) return 0;
    void **v = &g_sbview[2 * sid + white];
    if (!*v) { MTLSamplerDescriptor *d = samp_desc(g_sreg[sid]); d.borderColor = white ? MTLSamplerBorderColorOpaqueWhite : MTLSamplerBorderColorTransparentBlack;
        id<MTLSamplerState> s = [g_dev newSamplerStateWithDescriptor:d]; if (!s) return 0; *v = (void *)CFBridgingRetain(s); g_sbrid[2 * sid + white] = s.gpuResourceID._impl; samp_note(&g_sreg[sid], 2 + white); }
    return g_sbrid[2 * sid + white];
}
static int g_s2a_aniso = -1;
static void s2a_aniso_reset_for_test(void) { g_s2a_aniso = -1; }
static int s2a_aniso_override(void) {
    if (g_s2a_aniso < 0) {
        const char *e = getenv("S2A_ANISO");
        int v = e && *e ? atoi(e) : 0;
        g_s2a_aniso = v >= 2 ? (v > 16 ? 16 : v) : 0;
        if (g_s2a_aniso) MLOG("sampler anisotropy override: S2A_ANISO=%d (linear mipmapped non-compare/non-reduction samplers upgraded to %dx + trilinear)", g_s2a_aniso, g_s2a_aniso);
    }
    return g_s2a_aniso;
}
static MTLSamplerDescriptor *samp_desc(samp_par p) {
    // DM_NVN_SAMP_LOD0=1 (diagnostic): every sampler's minimum LOD and bias at 0, to tell a too-high LOD from the sampler state from one the shader computes
    static int lod0 = -1; if (lod0 < 0) lod0 = getenv("DM_NVN_SAMP_LOD0") != NULL;
    if (lod0) { p.lod_min = 0; p.lod_bias = 0; }
    MTLSamplerDescriptor *d = [MTLSamplerDescriptor new];
    d.magFilter = p.magf ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.minFilter = (p.minf == 1 || p.minf == 3 || p.minf == 5) ? MTLSamplerMinMagFilterLinear : MTLSamplerMinMagFilterNearest;
    d.mipFilter = p.minf <= 1 ? MTLSamplerMipFilterNotMipmapped : (p.minf == 2 || p.minf == 3) ? MTLSamplerMipFilterNearest : MTLSamplerMipFilterLinear;
    d.sAddressMode = wrapm(p.ws); d.tAddressMode = wrapm(p.wt); d.rAddressMode = wrapm(p.wr);
    d.lodMinClamp = p.lod_min < 0 ? 0 : p.lod_min; d.lodMaxClamp = p.lod_max;
    d.maxAnisotropy = p.aniso < 1 ? 1 : p.aniso > 16 ? 16 : (NSUInteger)p.aniso;
    int aniso_ovr = s2a_aniso_override();
    if (aniso_ovr && !p.cmp_mode && !p.reduction && p.magf && (p.minf == 3 || p.minf == 5)) {
        if ((NSUInteger)aniso_ovr > d.maxAnisotropy) d.maxAnisotropy = (NSUInteger)aniso_ovr;
        d.mipFilter = MTLSamplerMipFilterLinear;
    }
    if (p.cmp_mode) d.compareFunction = (MTLCompareFunction)(p.cmp_func - 1);
    // Reduction (NVN 1 min / 2 max): the minimum or maximum of the texels a filtered sample covers, per channel (Metal 26). Pokémon Legends: Z-A builds its depth pyramid with a min sampler
    // (151607c7a92386cc reads the level above at an explicit LOD) and tests occlusion boxes against it; averaged, the pyramid is nearer than the scene at depth edges.
    // reductionMode is macOS / iOS 26 on (an unrecognized selector on macOS 15 / iOS 18) and does something on an Apple10 GPU only (#800). There it is set with the sampler's own filters:
    //   11-01 on an M5 Max (macOS 26.4.1) all 12 min / mag / mip filter combinations, nearest ones included, read exactly the footprint definition (nvn_red.h; t_red.py checks it); the
    //   old forced linear mip filter (and LOD clamp to 0 without mips) read two levels where a nearest mip filter reads one, and made a nearest minification a magnification.
    //   Elsewhere (g_red_emu) the sampler stays as it is and a draw binding it runs the shader's emulation variant, which reduces the footprint itself at explicit LODs (se_need / se_fn,
    //   table entry nvn_red_entry); a sample without an explicit LOD is averaged there (reported once)
    if (p.reduction == 1 || p.reduction == 2) {
        if (g_red_emu) { static int once; if (!once++) MLOG("sampler reduction (%s): reduced in the shader at explicit LODs (%s); samples without an explicit LOD are averaged", p.reduction == 1 ? "min" : "max", g_red_emu_why); }
        else if (@available(macOS 26.0, iOS 26.0, *)) d.reductionMode = p.reduction == 1 ? MTLSamplerReductionModeMinimum : MTLSamplerReductionModeMaximum;
    }
    // LOD bias (NVN adds it to every sample's LOD, explicit ones too; so does Metal 26's lodBias, 10-28 M5 probe): on the sampler where this GPU applies it, else main0 adds it to each sample,
    //   sample_compare included (S2A.Dsh FsLb, table s2a_lb, lb_fill)
    if (p.lod_bias != 0 && !g_lb_emu) { if (@available(macOS 26.0, iOS 26.0, *)) d.lodBias = p.lod_bias; }
    // Border colour: Metal's nearest of its three (nvn_red.h nvn_samp_border, the one grading); any other colour a clamp-to-border wrap reaches is mixed in the emulation variant (se_bind),
    //   except on a compare sampler (not linear in the border depth) and on a natively reducing one (min / max is not linear in the colour): those keep the nearest, reported once
    { int exact; d.borderColor = (MTLSamplerBorderColor)nvn_samp_border(p.border, &exact);
      if (!exact && (p.ws == 5 || p.wt == 5 || p.wr == 5) && (p.cmp_mode || (!g_red_emu && (p.reduction == 1 || p.reduction == 2)))) { static int once; if (!once++)
          MLOG("【红】 border colour (%g, %g, %g, %g) on a %s sampler: Metal has only transparent black / opaque black / opaque white, the nearest is used (first case)",
               p.border[0], p.border[1], p.border[2], p.border[3], p.cmp_mode ? "depth-compare" : "natively min / max reducing"); } }
    d.supportArgumentBuffers = YES;
    return d;
}
static inline __attribute__((always_inline)) void *samp_fast(int sid) {
    if (sid > 0 && sid < g_nsreg && g_sreg_ok[sid] && g_sview[sid]) return g_sview[sid];
    return (__bridge void *)samp_by_id(sid);
}

