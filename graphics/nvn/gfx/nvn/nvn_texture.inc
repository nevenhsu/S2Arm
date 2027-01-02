// A guest texture becomes a Metal texture here: storage and aliases, uploads, GPU decode, write-back to guest memory, eviction.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Texture → MTLTexture ----------
static int fmt_compressed(int f) { return (f >= 0x41 && f <= 0x50) || (f >= 0x79 && f <= 0x94); }
static int fmt_depth(int f) { return f >= 0x31 && f <= 0x36; }
typedef struct { MTLPixelFormat a, b; } pfv_pair;
static const pfv_pair g_pfv_srgb[] = {
    {MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA8Unorm_sRGB},
    {MTLPixelFormatBGRA8Unorm, MTLPixelFormatBGRA8Unorm_sRGB},
    {MTLPixelFormatBC1_RGBA, MTLPixelFormatBC1_RGBA_sRGB},
    {MTLPixelFormatBC2_RGBA, MTLPixelFormatBC2_RGBA_sRGB},
    {MTLPixelFormatBC3_RGBA, MTLPixelFormatBC3_RGBA_sRGB},
    {MTLPixelFormatBC7_RGBAUnorm, MTLPixelFormatBC7_RGBAUnorm_sRGB},
};
static int tex_need_pfv(MTLPixelFormat base, MTLPixelFormat view) {
    if (base == view) return 0;
    for (size_t i = 0; i < sizeof g_pfv_srgb / sizeof *g_pfv_srgb; i++)
        if ((base == g_pfv_srgb[i].a && view == g_pfv_srgb[i].b) || (base == g_pfv_srgb[i].b && view == g_pfv_srgb[i].a)) return 0;
    return 1;
}
// Cache tables on the replay hot path always use nvn_hmap (C hash, keys not boxed); the table stores CFBridgingRetain'ed objects, CFRelease'd on replace / delete
static void hm_rel(void *v) { CFRelease(v); }
static __unsafe_unretained id hm_get_id(const nvn_hmap *m, const void *k) { return (__bridge id)nvn_hm_get(m, k); }
static void hm_put_id(nvn_hmap *m, const void *k, id o) { void *old = nvn_hm_put(m, k, (void *)CFBridgingRetain(o)); if (old) CFRelease(old); }
static void hm_del_id(nvn_hmap *m, const void *k) { void *old = nvn_hm_del(m, k); if (old) CFRelease(old); }
static nvn_hmap g_by_serial = {.klen = 8};     // Serial → MTLTexture / NvPkg / NvProg
// Finalized texture serials a texture pool registration still names (#2269): on the console a registered descriptor stays valid whatever becomes of the texture object
//   (0400486024DEC000 registers its streamed textures, finalizes the objects and reads them through the pool for minutes). Kept in g_by_serial as live ones are, not in the
//   bounded ring of finalized ones (g_ghost) that let them go a few hundred textures later and left the table entry the dummy until a shader read rebuilt it, over and over.
//   Held only by the pool: idle reclaim may let them go (tex_idle_reclaim, alias_dead_views), so the footprint stays under the reclaim policy. Released for good when no live
//   registration names the serial any more (pool_held_check: re-registered, unregistered, pool storage finalized). Under g_smu
static nvn_hmap g_pool_held = {.klen = 8};
static void pool_held_check(uint64_t ser);   // below treg_ser_unlink
static int serial_pool_named(uint64_t ser);
// Why a serial left g_by_serial, the last DROP_RING of them (#2269: a texture a pool table had made, gone when a shader read its ID, with no table lookup since —
//   which path dropped it). Written under g_smu; the pool case lines (pool_seen_word) read it
enum { DR_OTHER = 1, DR_SRGB_STALE, DR_FINALIZED, DR_TAKEOVER, DR_RECLAIM, DROP_RING = 4096 };
static struct { uint64_t ser, frame; uint8_t why; } g_drop_ring[DROP_RING]; static uint32_t g_drop_next;
static void drop_note(uint64_t ser, int why) { g_drop_ring[g_drop_next % DROP_RING].ser = ser; g_drop_ring[g_drop_next % DROP_RING].why = (uint8_t)why;
    g_drop_ring[g_drop_next % DROP_RING].frame = atomic_load(&g_cur_frame); g_drop_next++; }   // caller holds g_smu
static pthread_mutex_t g_smu = PTHREAD_MUTEX_INITIALIZER;
// Serial table generation: g_ser_gen advances when existing entries change, are replaced, or evicted (cached ID views must re-resolve).
//   g_ser_new_gen advances when a brand-new serial enters g_by_serial: existing cached r->view entries cannot depend on it, so tex_fast / pool_seen_scan skip them.
static _Atomic uint64_t g_ser_gen = 1, g_ser_new_gen = 1;
// Textures shared by storage (non-packaged): key = memory pool + offset + texture description. An NVN texture object is only a descriptor; an object rebuilt over the same storage with the same description is the same texture;
// SMBW rebuilds its transient render targets on new objects every frame and never Finalizes them, so building one per serial leaked about 13 MB of GPU memory per frame. Textures here are kept resident by the sharing table,
// and when the serial table replaces / deletes them it only drops its reference (defer_obj_unref), never removing them from the residency set. Entries go when their pool is finalized (nvn_be_alias_drop_pool)
// or another texture takes over their storage (alias_take_over).
typedef struct { uint64_t pool; int64_t off; nvn_texdesc d; } alias_key;
// 等着被画的渲染目标（pool_unwritten_target 判为没画过、留在 g_punwritten 的纹理 ID）按事件重判（11-30）：它们只在两件事之后才可能变成可读——
//   宿主为它的序列号建出了纹理（ser_map_put_locked），或共享表里加了同一存储、同一描述的纹理（alias_put_locked）。原先 pool_gpu 每见 g_ser_gen 变一次
//   （全文件 23 处会加它）就把整张名单重判：0400486024DEC000 稳态名单 2139 个、每帧整张重扫约 2.5 次、每帧约 5400 次判（峰值 5.2 万），每次判要查表、现算布局、加锁，
//   占提交线程约 21%（Mac 实机采样），而名单里的目标一直没画、全是白判。现在按序列号和别名键给名单建下标，上面两处只把对得上的 ID 放进待判（g_pu_woken），
//   pool_unwritten_scan 只判它们。开发设施开着时每 300 次提交另整张对照一次（pu_check），事件漏了哪个就打红并当场补判
typedef struct { uint32_t n, cap; int *id; } pu_ids;
static nvn_hmap g_pu_by_ser = {.klen = 8}, g_pu_by_ak = {.klen = sizeof(alias_key)};   // 名单的下标（g_smu）：序列号 / 别名键 → 等它的 ID
static int *g_pu_woken; static uint32_t g_pu_woken_cap; static _Atomic uint32_t g_pu_nwoken;   // 待判（g_smu；个数原子读，pool_gpu_settled 不拿锁看）
static uint64_t g_pu_wakes, g_pu_missed;   // 事件放进待判的 ID 数、对照查出事件漏掉的 ID 数（诊断）
static void pu_ids_add(nvn_hmap *m, const void *k, int id_) {
    pu_ids *l = nvn_hm_get(m, k);
    if (!l) { l = calloc(1, sizeof *l); if (!l) abort(); nvn_hm_put(m, k, l); }
    for (uint32_t i = 0; i < l->n; i++) if (l->id[i] == id_) return;
    if (l->n == l->cap) { uint32_t c = l->cap ? l->cap * 2 : 4; int *g = realloc(l->id, c * sizeof *g); if (!g) abort(); l->id = g; l->cap = c; }
    l->id[l->n++] = id_;
}
static void pu_wake_locked(nvn_hmap *m, const void *k) {   // caller owns g_smu：这个键上等着的 ID 全进待判，下标里这一条删掉（一次性，没画成的重判时再挂回来）
    if (!m->n) return;
    pu_ids *l = nvn_hm_del(m, k); if (!l) return;
    uint32_t w = atomic_load_explicit(&g_pu_nwoken, memory_order_relaxed);
    if (w + l->n > g_pu_woken_cap) { uint32_t c = g_pu_woken_cap ? g_pu_woken_cap : 64; while (c < w + l->n) c *= 2; int *g = realloc(g_pu_woken, c * sizeof *g); if (!g) abort(); g_pu_woken = g; g_pu_woken_cap = c; }
    memcpy(g_pu_woken + w, l->id, l->n * sizeof *l->id); g_pu_wakes += l->n;
    atomic_store_explicit(&g_pu_nwoken, w + l->n, memory_order_release);
    free(l->id); free(l);
}
static void pu_index_clear_locked(void) {   // caller owns g_smu
    for (int t = 0; t < 2; t++) { nvn_hmap *m = t ? &g_pu_by_ak : &g_pu_by_ser;
        for (uint32_t i = 0; i < m->cap; i++) if (nvn_hm_val_at(m, i)) { pu_ids *l = nvn_hm_val_at(m, i); free(l->id); free(l); }
        nvn_hm_clear(m, NULL); }
    atomic_store_explicit(&g_pu_nwoken, 0, memory_order_relaxed);
}
// The key leaves out the texture flags that only state a use, not the storage layout (nvn_tex_layout reads LINEAR / SPARSE / LINEAR_RENDER_TARGET / VIDEO_DECODE; MINIMAL_LAYOUT and
// DISPLAY are kept too): objects over the same storage that differ only in IMAGE, COMPRESSIBLE or the zcull hints are the same texture. Xenoblade Chronicles 3 makes its G-buffer
// depth-stencil (COMPRESSIBLE) and, over the same storage, the object its material pass reads the stencil through (COMPRESSIBLE | IMAGE): keyed apart, the second was a new zero-filled
// texture, every material depth came out 0, the depth-equal lighting passes lit nothing, and everything lit in deferred came out black (10-26 维护者 on test device 1). A use the shared
// texture lacks is added in place (tex_mtl → tex_upgrade)
enum { ALIAS_USE_FLAGS = NVN_TEXTURE_FLAGS_IMAGE | NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_ADAPTIVE_ZCULL | NVN_TEXTURE_FLAGS_DEPTH16_PREFER_FAST_CLEAR | NVN_TEXTURE_FLAGS_ZCULL_SUPPORT_STENCIL };
static int mtl_fmt_depth(MTLPixelFormat f);
// Sample count 0 and 1 both mean single-sampled (nvn_tex.h) and lay the storage out the same: the key takes 1 for both. 01001E9023920000 builds, over one storage, the object its
//   compute pass writes as an image and the object its render pass samples, the two differing only so: keyed apart they were two Metal textures, the reads saw a texture nothing
//   wrote (exposure 1x1, two 8x8x64 volumes, two 32^3 sky tables) and its 3D scene came out black on iOS (#427, cause found by an outside contributor)
static void alias_key_of(alias_key *k, const tex_t *t) {
    memset(k, 0, sizeof *k); k->pool = (uint64_t)(uintptr_t)t->pool; k->off = t->off; k->d = t->d; k->d.flags &= ~(uint32_t)ALIAS_USE_FLAGS; if (k->d.samples == 0) k->d.samples = 1;
    // Block-linear textures with identical resolved block layout (e.g. packaged 1-GOB vs automatic + MINIMAL_LAYOUT) share the exact same storage layout in NVN (#674)
    if (k->d.target != NVN_TEXTURE_TARGET_BUFFER && !(k->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) {
        nvn_texlayout L; nvn_tex_layout(&k->d, &L);
        unsigned wa = k->d.pkg_layout ? ((unsigned)(k->d.pkg_layout - 1) >> 8) & 0xf : 0;
        k->d.pkg_layout = (int)((L.tileH & 0xf) | ((L.tileD & 0xf) << 4) | (wa << 8)) + 1;
        k->d.flags &= ~(uint32_t)NVN_TEXTURE_FLAGS_MINIMAL_LAYOUT;
    }
}
static nvn_hmap g_alias = {.klen = sizeof(alias_key)};
static nvn_hmap g_alias_seen = {.klen = sizeof(alias_key)};   // key → g_fence + 1 at its last lookup or creation (alias_take_over spares entries looked up lately)
static nvn_hmap g_alias_wrote = {.klen = sizeof(alias_key)};   // key → g_fence + 1 at its last GPU write (gpw_mark), under g_smu
static nvn_hmap g_alias_usage = {.klen = sizeof(alias_key)};   // key → extra MTLTextureUsage learned from tex_upgrade (under g_smu, capped at 4096)
static void alias_usage_drop_pool_locked(const void *pool) {
    if (!g_alias_usage.n || !pool) return;
    alias_key *dk = NULL; uint32_t dn = 0, dc = 0; uint64_t pk = (uint64_t)(uintptr_t)pool;
    for (uint32_t i = 0; i < g_alias_usage.cap; i++) {
        if (!nvn_hm_val_at(&g_alias_usage, i)) continue;
        const alias_key *k = (const alias_key *)(nvn_hm_key_at_c(&g_alias_usage, i));
        if (k->pool != pk) continue;
        if (dn == dc) { uint32_t nc = dc ? 2 * dc : 16; alias_key *q = realloc(dk, nc * sizeof *q); if (!q) break; dk = q; dc = nc; }
        dk[dn++] = *k;
    }
    for (uint32_t i = 0; i < dn; i++) nvn_hm_del(&g_alias_usage, &dk[i]);
    free(dk);
}
// GPU writes over a virtual pool, for the textures read through its page table there (#2382, 01007EF00011E000's hero path: a COMPRESSIBLE R8 target the GPU draws the route into,
//   sampled through another descriptor of the same storage with no flags; the sampled one was read from the pages, which hold none of what the GPU drew, and the route came out empty).
//   key → the mapping generation and dirty stamp at the shared texture's last GPU write (alias_note_write), under g_smu: a sampled texture over that storage reads the shared texture
//   while no mapping in its range changed and the CPU wrote none of its physical pages since (vpkg_gpu_shared). g_vpw_n counts keys, read without the lock to skip the lookup
typedef struct { uint64_t gen, stamp; const void *o; uint64_t ep; CFDataRef edges; uint8_t declined; } vpw_rec;   // o: the shared texture that write went to (another one under the key since has not been written); declined: a reader took the pages since; ep: the check period gen / stamp were taken in
static uint64_t g_vpw_fresh;   // moves when a write starts a record or follows a declined one: a reader resolved from the pages earlier in the submission looks again (encode thread, under g_smu)
static nvn_hmap g_vpw = {.klen = sizeof(alias_key)};
static _Atomic uint64_t g_vpw_n;
static void vpw_del_locked(const alias_key *k) {
    vpw_rec *w = nvn_hm_del(&g_vpw, k);
    if (!w) return;
    if (w->edges) CFRelease(w->edges);
    free(w); atomic_fetch_sub(&g_vpw_n, 1);
}
// Serials resolved that way → their range and the write they took: a later mapping change in the range drops the serial, so it is read from its pages again (vpsh_sweep). Under g_smu
typedef struct { const void *pool; uint64_t a, n, gen, stamp; const void *o; uint64_t ep, fresh; } vpsh_rec;   // ep / fresh: g_pkg_epoch and g_vpw_fresh it was last checked in
static nvn_hmap g_vpsh = {.klen = 8};
static _Atomic uint64_t g_vpsh_n;
uint64_t nvn_sparse_gen(void); int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp);
static CFMutableSetRef g_alias_set;   // Textures in the sharing table (non-owning; used to ask "is this shared")
static uint64_t g_alias_evicted;   // shared textures evicted on pool Finalize so far (for the memory report)
static int alias_has(id o) { return g_alias_set && o && CFSetContainsValue(g_alias_set, (__bridge const void *)o); }
typedef struct { alias_key k; uint64_t size; } alias_pool_ent;
typedef struct { alias_pool_ent *e; uint32_t n, cap; } alias_pool_list;
static nvn_hmap g_alias_pool = {.klen = 8};   // pool pointer -> alias_pool_list * (under g_smu)
static void alias_pool_free_cb(void *v) { alias_pool_list *pl = v; free(pl->e); free(pl); }
static void alias_pool_clear_locked(void) { nvn_hm_clear(&g_alias_pool, alias_pool_free_cb); }
static void alias_pool_add_locked(const alias_key *k) {
    nvn_texlayout L; nvn_tex_layout(&k->d, &L);
    alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &k->pool);
    if (!pl) { pl = calloc(1, sizeof *pl); if (!pl) abort(); nvn_hm_put(&g_alias_pool, &k->pool, pl); }
    if (pl->n == pl->cap) {
        uint32_t nc = pl->cap ? pl->cap * 2 : 8;
        alias_pool_ent *ne = realloc(pl->e, nc * sizeof *ne); if (!ne) abort();
        pl->e = ne; pl->cap = nc;
    }
    pl->e[pl->n++] = (alias_pool_ent){*k, L.size};
}
static void alias_pool_remove_locked(const alias_key *k) {
    alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &k->pool);
    if (!pl) return;
    for (uint32_t i = 0; i < pl->n; i++) {
        if (!memcmp(&pl->e[i].k, k, sizeof *k)) { pl->e[i] = pl->e[--pl->n]; break; }
    }
    if (!pl->n) { alias_pool_free_cb(pl); nvn_hm_del(&g_alias_pool, &k->pool); }
}
static void alias_put_locked(const alias_key *k, id o) {
    if (!g_alias_set) g_alias_set = CFSetCreateMutable(NULL, 0, NULL);
    void *old = nvn_hm_put(&g_alias, k, (void *)CFBridgingRetain(o));
    if (old) CFRelease(old); else alias_pool_add_locked(k);
    CFSetAddValue(g_alias_set, (__bridge const void *)o);
    pu_wake_locked(&g_pu_by_ak, k);   // 等这份存储、这个描述的渲染目标现在有共享纹理了：进待判
}
static void *alias_del_locked(const alias_key *k) {
    void *old = nvn_hm_del(&g_alias, k);
    if (!old) return NULL;
    nvn_hm_del(&g_alias_seen, k); nvn_hm_del(&g_alias_wrote, k); vpw_del_locked(k);
    if (g_alias_set) CFSetRemoveValue(g_alias_set, old);
    alias_pool_remove_locked(k);
    return old;
}
// On memory pool Finalize, evict the textures built on that pool from the sharing table (collect the keys first, then delete: deletion shifts entries back). The sharing table used not to evict: Mario's pools stay for good, so entries are bounded;
// Engage frees pools on scene changes and rebuilds on new ones, so the old pools' render targets and other private textures stayed in the table forever (about 0.8 GB more GPU memory over 850 s of the title demo), and linear textures built directly on a pool also kept the whole pool buffer alive.
// Also, when a pool object's address is reused, old entries would hand a texture on the old storage to the new pool's texture at the same offset and description. Evicted textures go through deferred release; if the serial table still holds one, that is just one more reference
static void treg_drop_pool_views(const void *pool);
static void alias_release_locked(id o);
static void pool_dirty(int samp, int id_);   // a registration changed what the ID names: a pool table entry is looked up again (pool_gpu)
static void pool_gpuw_drop(const void *pool);   // with tex_cpu_content
static void bcal_drop_pool(const void *pool);   // g_bcal (below, with gpw_mark)
typedef struct { alias_key k; void *o; uint64_t wf; } alias_wb_e;   // #674: GPU-written unreferenced shared textures queued for writeback to guest pool memory before release; wf = fence of the last GPU write (g_alias_wrote), 0 = none known
static alias_wb_e *g_alias_wb; static uint32_t g_alias_wb_n, g_alias_wb_cap;
static _Atomic uint32_t g_alias_wb_cnt;
static pthread_mutex_t g_wb_mu = PTHREAD_MUTEX_INITIALIZER;   // guards guest pool memory during alias_wb_drain swizzle against concurrent pool finalize (lock order: g_wb_mu -> g_smu)
static uint64_t g_alias_pool_drop_gen;
static uint64_t g_alias_orph_wb_ok, g_alias_orph_wb_b;
static int alias_wb_eligible(const alias_key *k, id o, int scaled_ok);
static void lazy_pool_gone(const void *pool);
static _Atomic int g_land_rd_inflight;   // 在途的 eager storage 读（gpu_land_eager 的 zn/wn 里 gpw_stale → span_hash memcpy）：读点在 g_smu 内确认 g_alias 的同一临界区自增、读完减一；nvn_be_alias_drop_pool 清 g_alias 后等它归零才返回，游戏（nvnMemoryPoolFinalize 返回后）才放 storage。屏障：v0.8.5 只接 0.8.4 新加的 zn/wn
#if NVN_MTL_IN_TEST
static _Atomic int g_land_barrier_test_off;    // 单测关屏障复现修前：清 g_alias 后不等 inflight、立即放行
#endif
static _Atomic uint64_t g_barrier_waits, g_barrier_wait_ns_max;   // 诊断：drop_pool 屏障真等过的次数、单次最长等待 ns
static _Atomic uint64_t g_eager_skip_zn, g_eager_skip_wn;          // 诊断：zn/wn 锁内确认时 g_alias 查不到（池已 drop）而跳过的次数
void nvn_be_alias_drop_pool(const void *pool) {
    if (!pool) return;
    hl_mutex_lock(&g_wb_mu);
    hl_mutex_lock(&g_smu);
    lazy_pool_gone(pool);
    g_alias_pool_drop_gen++;
    for (uint32_t i = 0; i < g_alias_wb_n; ) {
        if (g_alias_wb[i].k.pool == (uint64_t)(uintptr_t)pool) {
            id wo = CFBridgingRelease(g_alias_wb[i].o);
            g_alias_wb[i] = g_alias_wb[--g_alias_wb_n];
            defer_obj_release(wo);
        } else i++;
    }
    atomic_store_explicit(&g_alias_wb_cnt, g_alias_wb_n, memory_order_release);
    uint64_t pk = (uint64_t)(uintptr_t)pool;
    alias_pool_list *pl = nvn_hm_del(&g_alias_pool, &pk);
    uint32_t n = 0;
    if (pl) {
        for (uint32_t j = 0; j < pl->n; j++) {
            const alias_key *k = &pl->e[j].k;
            void *old = nvn_hm_del(&g_alias, k);
            if (!old) continue;
            nvn_hm_del(&g_alias_seen, k); nvn_hm_del(&g_alias_wrote, k); vpw_del_locked(k);
            id o = CFBridgingRelease(old);
            if (g_alias_set) CFSetRemoveValue(g_alias_set, (__bridge const void *)o);
            alias_release_locked(o);
            n++;
        }
        alias_pool_free_cb(pl);
    }
    if (n) { g_ser_gen++; g_alias_evicted += n; }
    alias_usage_drop_pool_locked(pool);
    pthread_mutex_unlock(&g_smu);
    pthread_mutex_unlock(&g_wb_mu);
    // 屏障：g_alias 已清，此刻起新的 eager zn/wn 读点确认查不到本 pool 即跳过；等已在途的 storage 读（gpw_stale → span_hash memcpy）读完，游戏（nvnMemoryPoolFinalize 返回后）才放 storage。等待在锁外做、inflight 的减一不取任何锁，不与 drop 持过的 g_smu/g_wb_mu 死锁。gpu_land_eager 一帧只跑一次，多数 Finalize 时 inflight 已为 0、不等
#if NVN_MTL_IN_TEST
    if (!atomic_load_explicit(&g_land_barrier_test_off, memory_order_acquire))   // 单测关屏障复现修前
#endif
    { uint64_t bw0 = 0;   // 诊断：屏障真等过几次、最长多久（计数累加零语义，打印受 DM_NVN_LAND_BARRIER_STATS 开关）
      for (int spin = 0; atomic_load_explicit(&g_land_rd_inflight, memory_order_acquire); spin++) {
          if (!bw0) { bw0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); atomic_fetch_add_explicit(&g_barrier_waits, 1, memory_order_relaxed); }
          if (spin < 1000) continue; struct timespec ts = {0, 20000}; hl_nanosleep(&ts, NULL); }
      if (bw0) { uint64_t dt = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - bw0, m; do { m = atomic_load_explicit(&g_barrier_wait_ns_max, memory_order_relaxed); if (dt <= m) break; } while (!atomic_compare_exchange_weak_explicit(&g_barrier_wait_ns_max, &m, dt, memory_order_relaxed, memory_order_relaxed)); } }
    treg_drop_pool_views(pool);   // outside g_smu: the texture ID registry lock g_rmu is taken before g_smu
    bcal_drop_pool(pool);
    pool_gpuw_drop(pool);   // first-use storage rule (tex_cpu_content): the pool's GPU-written mark and its uncompressed textures taken from storage
}
// A new shared texture takes over storage: entries of the same pool whose storage overlaps the new texture's under another description go, unless a live texture object still resolves
// to them (an object rebuilt over the same storage with the same description must keep finding it: SMBW's transient render targets) or a lookup found them in the last ALIAS_IDLE submissions
// (Breath of the Wild finalizes its transient render targets before it submits and makes them again the next frame: targets sharing storage would evict each other every frame). On NVN the memory now belongs to the new texture;
// the old private Metal texture only held a copy nothing can name again. STEINS;GATE RE:BOOT decodes every image it shows into one scratch region of a pool that lives for good and
// finalizes the texture before the next one: each image added an entry, 468 of them and 1.58 GB of GPU memory 24,000 frames into a new game. A finalized object resolved through g_ghost
// keeps its own reference, so the entry's reference is only unref'd while one does; otherwise the texture is retired (deferred until the submissions that used it complete).
// Cached texture-ID views follow g_ser_gen. Caller holds g_smu
enum { ALIAS_IDLE = 16 };
static uint64_t g_alias_taken;   // shared textures evicted when another texture took over their storage (for the memory report)
static nvn_hmap g_ghost;   // defined below (finalized texture serials)
static nvn_hmap g_ghost_active = {.klen = 8};   // finalized serials resolved while the current submission is encoded (serial → retained object), under g_smu; see ghost_finish_submission
enum { SR_LIVE = 0, SR_GHOST = 1, SR_ACTIVE = 2, SR_N = 3 };
typedef struct { uint32_t n, cap; uint64_t *s; } rev_list;
static nvn_hmap g_rev[SR_N] = {{.klen = 8}, {.klen = 8}, {.klen = 8}};   // tex_ptr -> tagged single serial ((ser<<1)|1) or rev_list * (under g_smu)
static void rev_val_free_cb(void *v) { if (!((uintptr_t)v & 1)) { rev_list *rl = v; free(rl->s); free(rl); } }
static void rev_clear_locked(int tbl) { nvn_hm_clear(&g_rev[tbl], rev_val_free_cb); }
static int rev_tbl(const nvn_hmap *m) { return m == &g_by_serial ? SR_LIVE : m == &g_ghost ? SR_GHOST : SR_ACTIVE; }
static int rev_add_ptr_(int tbl, uint64_t ser, void *tp) {   // 1 = the pair went in (0: no texture, or it was there)
    if (!tp) return 0;
    void *cur = nvn_hm_get(&g_rev[tbl], &tp);
    if (!cur) {
        if (!(ser >> 63)) { nvn_hm_put(&g_rev[tbl], &tp, (void *)(uintptr_t)((ser << 1) | 1)); return 1; }
        rev_list *rl = malloc(sizeof *rl); if (!rl) abort();
        rl->n = 1; rl->cap = 4; rl->s = malloc(4 * sizeof *rl->s); if (!rl->s) abort();
        rl->s[0] = ser;
        nvn_hm_put(&g_rev[tbl], &tp, rl);
        return 1;
    }
    if ((uintptr_t)cur & 1) {
        uint64_t first = (uint64_t)(uintptr_t)cur >> 1;
        if (first == ser) return 0;
        rev_list *rl = malloc(sizeof *rl); if (!rl) abort();
        rl->n = 2; rl->cap = 4; rl->s = malloc(4 * sizeof *rl->s); if (!rl->s) abort();
        rl->s[0] = first; rl->s[1] = ser;
        nvn_hm_put(&g_rev[tbl], &tp, rl);
        return 1;
    }
    rev_list *rl = cur;
    for (uint32_t i = 0; i < rl->n; i++) if (rl->s[i] == ser) return 0;
    if (rl->n == rl->cap) {
        uint32_t nc = rl->cap * 2;
        uint64_t *ns = realloc(rl->s, nc * sizeof *ns); if (!ns) abort();
        rl->s = ns; rl->cap = nc;
    }
    rl->s[rl->n++] = ser;
    return 1;
}
static int rev_del_ptr_(int tbl, uint64_t ser, void *tp) {   // 1 = the pair was there and went out
    if (!tp) return 0;
    void *cur = nvn_hm_get(&g_rev[tbl], &tp);
    if (!cur) return 0;
    if ((uintptr_t)cur & 1) {
        if (((uint64_t)(uintptr_t)cur >> 1) != ser) return 0;
        nvn_hm_del(&g_rev[tbl], &tp);
        return 1;
    }
    rev_list *rl = cur;
    for (uint32_t i = 0; i < rl->n; i++) {
        if (rl->s[i] == ser) {
            rl->s[i] = rl->s[--rl->n];
            if (!rl->n) { free(rl->s); free(rl); nvn_hm_del(&g_rev[tbl], &tp); }
            return 1;
        }
    }
    return 0;
}
// 主机贴图在账（tex_idle_reclaim 判「超没超预算」用的那个数）：活表 g_by_serial 里每个序号眼下那张贴图的 allocatedSize 之和，随反向索引 g_rev[SR_LIVE] 增量记。
//   活表的（序号, 贴图）进出反向索引的地方就是它进出在账的地方：ser_map_put / del、换存储（tex_swap_locked）、换打包贴图（rev_pkg_rebind_locked）都走这两个函数，
//   反向索引本来就得跟活表一致（serial_holds 靠它）。每个序号记下进账时的字节，出账减同一个数（不再去问可能已放掉的对象）。
//   为什么：12-16 前回收为算在账每 30 次提交全扫一遍活表、全程持 rmu_lock + g_smu、每张三次 ObjC 消息（大型 3D 游戏几千张），不压内存也照扫，
//   iOS 同场景 GC 最长停顿 tex 包两轮都高于 main。现在不压内存时只读这个数（O(1)），真要放（超预算 / 余量低）才全扫，全扫时顺带核对这个数
static nvn_hmap g_held_ser = {.klen = 8};   // 序号 → 记进在账的字节 + 1（g_smu）
static uint64_t g_held_bytes;              // 在账（g_smu）
static int g_held_swap_on = 1;             // 单测变异负对照用：关掉 = 换存储（tex_swap_locked，含打包贴图换 tex）时不改账
static int g_held_mute;                    // > 0：这段改动不记账（只给上面的变异用）
static uint64_t held_bytes_of(void *tp) {   // 与回收全扫同口径：贴图（不是缓冲做的）才算，算 allocatedSize
    __unsafe_unretained id o = (__bridge id)tp;
    if (![o conformsToProtocol:@protocol(MTLTexture)]) return 0;
    id<MTLTexture> t = (id<MTLTexture>)o;
    return t.buffer ? 0 : (uint64_t)t.allocatedSize;
}
static void rev_add_ptr_locked(int tbl, uint64_t ser, void *tp) {
    if (!rev_add_ptr_(tbl, ser, tp) || tbl != SR_LIVE || g_held_mute) return;
    const uint64_t b = held_bytes_of(tp);
    void *old = nvn_hm_put(&g_held_ser, &ser, (void *)(uintptr_t)(b + 1));
    if (old) g_held_bytes -= (uint64_t)(uintptr_t)old - 1;   // 一个序号同时只有一张：先进新再出旧的次序也不重记
    g_held_bytes += b;
}
static void rev_del_ptr_locked(int tbl, uint64_t ser, void *tp) {
    if (!rev_del_ptr_(tbl, ser, tp) || tbl != SR_LIVE || g_held_mute) return;
    void *old = nvn_hm_del(&g_held_ser, &ser);
    if (old) g_held_bytes -= (uint64_t)(uintptr_t)old - 1;
}
static void *rev_tex_key(id o);
static void ser_map_put_locked(int tbl, nvn_hmap *m, uint64_t k, id o) {
    void *old = nvn_hm_get(m, &k);
    if (old == (__bridge void *)o) return;
    if (old) rev_del_ptr_locked(tbl, k, rev_tex_key((__bridge id)old));
    hm_put_id(m, &k, o);
    rev_add_ptr_locked(tbl, k, rev_tex_key(o));
    pu_wake_locked(&g_pu_by_ser, &k);   // 等这个序列号的渲染目标现在有宿主纹理了：进待判
}
static void ser_map_del_locked(int tbl, nvn_hmap *m, uint64_t k) {
    void *old = nvn_hm_del(m, &k);
    if (!old) return;
    rev_del_ptr_locked(tbl, k, rev_tex_key((__bridge id)old));
    CFRelease(old);
}
static id pkg_tex_of(id o);
static int pkg_unshare(id o);   // caller holds g_smu: an NvPkg (live, finalized or active serial) whose texture is o stops sharing it; 1 if any
static int serial_holds(nvn_hmap *m, id o) {
    if (!o) return 0;
    if (m == &g_alias) return alias_has(o);
    void *tp = rev_tex_key(o);
    return tp && nvn_hm_get(&g_rev[rev_tbl(m)], &tp) != NULL;
}
// Called under g_smu after detaching the alias. A live name can still
// sample this texture after the pool's shared entry goes away. Return
// ownership to its package before testing the remaining serials.
static void alias_release_locked(id o) {
    if (pkg_unshare(o) || serial_holds(&g_by_serial, o) ||
        serial_holds(&g_ghost, o) || serial_holds(&g_ghost_active, o))
        defer_obj_unref(o);
    else
        defer_obj_release(o);
}
// Storage written over by another texture (Switch / Ryujinx semantics: textures over the same memory share its bytes; once another texture's GPU write lands there, the
//   earlier one's content is gone, and Ryujinx's texture cache drops the overlapped host texture). 11-05 Ocarina of Time on Switch 2: its shadow map changes size nearly
//   every frame and each size is a new live texture object over the same storage (429 depth textures 961x961..1280x1280 at one pool offset in a 120 s Mac run, 6 MB of
//   storage, 2.2 GB of private Metal textures): live objects were never evicted, and the phone was killed for memory loading a scene. A live object's texture now goes too
//   once it has been idle ALIAS_IDLE submissions and another texture over its storage was GPU-written after its last use; using it again makes it anew, with the stale
//   runs zeroed as for any texture whose storage another GPU write covered (tex_init_fill)
static uint64_t g_alias_dead;   // live objects' textures dropped as overwritten (alias_take_over)
static uint64_t *g_alias_dead_ser; static uint32_t g_alias_dead_n, g_alias_dead_cap;   // their serials, under g_smu, until alias_dead_views
typedef struct { uint64_t ser; void *px; const void *src; } held_dead_t;   // px: its tail-mip stand-in (retained, NULL: entries go to the dummy); src: the texture it stands in for (compared only)
static held_dead_t *g_held_dead; static uint32_t g_held_dead_n, g_held_dead_cap;
static uint64_t g_held_reclaim_n, g_held_reclaim_b;   // pool-held textures idle reclaim let go, and their bytes (pool tables stat line)   // pool-held serials idle reclaim let go this submission (alias_dead_views)
// 持 g_smu。传入 end 时，返回从 lo 起连续可写或应跳过的一段，避免一个新别名让两侧的旧内容也无法落回。
// 异步回写按过期位的粒度（512 字节）保护交叠部分。其他调用只判有无交叠，沿用精确区间。
static int alias_newer_write(const alias_key *a, int64_t lo, int64_t hi, uint64_t seen, int64_t *end) {
    if (end) *end = hi;
    alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &a->pool);
    if (!pl) return 0;
    for (uint32_t i = 0; i < pl->n; i++) {
        const alias_pool_ent *e = &pl->e[i];
        if (e->k.off >= hi || e->k.off + (int64_t)e->size <= lo || !memcmp(&e->k, a, sizeof *a)) continue;
        if ((uint64_t)(uintptr_t)nvn_hm_get(&g_alias_wrote, &e->k) <= seen) continue;
        if (!end) return 1;
        int64_t start = e->k.off & ~511ll;
        if (start <= lo) {
            *end = MIN(hi, (e->k.off + (int64_t)e->size + 511) & ~511ll);
            return 1;
        }
        *end = MIN(*end, start);
    }
    return 0;
}
static int alias_overwritten(const alias_key *a, int64_t lo, int64_t hi, uint64_t seen) {
    return alias_newer_write(a, lo, hi, seen, NULL);
}
static void cpu_key_gpu_write(const alias_key *k, const tex_t *t);   // with tex_cpu_content
void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n);
// #2433：共享判定的宿主页可能还放着相邻的分配。GPU 写的是 Metal 纹理，客体页仍为旧内容。
// 只保留纹理在首尾非完整宿主页里占用的字节，完整页继续按写代数判断。不能证明映射连续就保留原判定。
int nvn_sparse_runs(const void *pool, uint64_t a, uint64_t n, uint64_t (*out)[2], int max);
uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n);
typedef struct { uint64_t a, n, head, tail; } vp_bounds;
static NSData *vp_edges(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp) {
    uint64_t pg = nvn_dirty_page_size(), run[1][2];
    if (!n || !pg || n > UINT64_MAX - a || n > UINT64_MAX - 8192) return nil;
    if (nvn_sparse_runs(pool, a, n, run, 1) != 1) return nil;
    uint64_t off = a & 4095;
    if (run[0][1] != ((off + n + 4095) & ~4095ull)) return nil;   // 有未映射的小页
    uint64_t start = run[0][0] + off;
    uint64_t head = MIN(n, (pg - start % pg) % pg);
    uint64_t tail = MIN(n - head, (start + n) % pg);
    if (!(head + tail)) return nil;
    NSMutableData *data = [[NSMutableData alloc] initWithLength:sizeof(vp_bounds) + head + tail];
    vp_bounds *b = data.mutableBytes;
    if (!b) return nil;
    *b = (vp_bounds){a, n, head, tail};
    uint8_t *p = (uint8_t *)(b + 1);
    if ((head && nvn_sparse_copy(pool, p, a, head)) ||
        (tail && nvn_sparse_copy(pool, p + head, a + n - tail, tail)) ||
        nvn_sparse_since(pool, a, n, gen, stamp)) return nil;
    return data;
}
static int vp_edge_diff(const void *pool, uint64_t a, uint64_t n, const uint8_t *p) {
    uint8_t buf[4096];
    while (n) {
        size_t k = MIN(n, sizeof buf);
        if (nvn_sparse_copy(pool, buf, a, k) || memcmp(buf, p, k)) return 1;
        a += k; n -= k; p += k;
    }
    return 0;
}
static int vp_contents_changed(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp, NSData *edges) {
    if (!nvn_sparse_since(pool, a, n, gen, stamp)) return 0;
    const vp_bounds *b = edges.bytes;
    if (!b || b->a != a || b->n != n || nvn_sparse_since(pool, a, n, gen, UINT64_MAX)) return 1;
    uint64_t middle = n - b->head - b->tail;
    if (middle && nvn_sparse_since(pool, a + b->head, middle, gen, stamp)) return 1;
    const uint8_t *p = (const uint8_t *)(b + 1);
    // 不推进写代数。邻居先写、纹理再写时，第二次写可能落在同一个已经脏的宿主页。
    return vp_edge_diff(pool, a, b->head, p) || vp_edge_diff(pool, a + n - b->tail, b->tail, p + b->head) ||
           nvn_sparse_since(pool, a, n, gen, UINT64_MAX);
}
static void alias_note_write(const tex_t *t) {   // gpw_mark: the texture's storage was GPU-written now
    alias_key ak; alias_key_of(&ak, t);
    int virt = t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && t->mem; uint64_t vg = 0, vs = 0; int vnew = 0, refresh = 0;
    NSData *edges = nil;
    if (virt) {   // once per check period: the pages written since the last such write are protected again, then the stamp is taken (as at an upload), so a later CPU write shows. Page table calls outside the lock
        hl_mutex_lock(&g_smu); const vpw_rec *w = hm_get_id(&g_alias, &ak) ? nvn_hm_get(&g_vpw, &ak) : NULL; vpw_rec wr = w ? *w : (vpw_rec){0}; int tab = hm_get_id(&g_alias, &ak) != nil; pthread_mutex_unlock(&g_smu);
        vnew = tab && (!w || !g_cb || !g_pkg_epoch || wr.ep != g_pkg_epoch);
        if (vnew) {
            uint64_t a = (uint64_t)(uintptr_t)t->mem;
            refresh = !w || nvn_sparse_since(t->pool, a, t->L.size, wr.gen, wr.stamp);
            if (refresh) nvn_sparse_protect(t->pool, a, t->L.size);
            vg = nvn_sparse_gen(); vs = nvn_dirty_now();
            if (refresh) edges = vp_edges(t->pool, a, t->L.size, vg, vs);
        }
    }
    hl_mutex_lock(&g_smu); void *sho = nvn_hm_get(&g_alias, &ak); int shared = sho != NULL; if (shared) nvn_hm_put(&g_alias_wrote, &ak, (void *)(uintptr_t)(g_fence + 1));
    if (shared && virt) {   // over a virtual pool: what the pages held is overwritten from here on (g_vpw)
        vpw_rec *w = nvn_hm_get(&g_vpw, &ak);
        if (!w) { if (!(w = calloc(1, sizeof *w))) MDIE("virtual-pool GPU write table allocation failed"); nvn_hm_put(&g_vpw, &ak, w); atomic_fetch_add(&g_vpw_n, 1); }
        if (w->o != sho || w->declined) { g_vpw_fresh++; g_ser_gen++; }
        if (refresh) {
            if (w->edges) CFRelease(w->edges);
            w->edges = (CFDataRef)CFBridgingRetain(edges);
        }
        if (vnew) { w->gen = vg; w->stamp = vs; w->ep = g_cb ? g_pkg_epoch : 0; }
        w->o = sho; w->declined = 0;
    }
    pthread_mutex_unlock(&g_smu);
    cpu_key_gpu_write(&ak, t);   // CPU-written textures over the same storage (g_cpu_key)
}
// 存储接管后被丢掉的贴图（弱引用）：它们本该在 GPU 用完后释放；还活着的就是有别处留着（内存统计行报数量 / 大小、其中多少被块压缩别名表留着）
static NSHashTable *g_evict_w; static os_unfair_lock g_evict_lk = OS_UNFAIR_LOCK_INIT; static uint64_t g_evict_n;
static void evict_note(id o);
static void alias_take_over(const alias_key *nk) {
    nvn_texlayout L; nvn_tex_layout(&nk->d, &L);
    if (!L.size) return;
    alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &nk->pool);
    if (!pl || !pl->n) return;
    int64_t lo = nk->off, hi = nk->off + (int64_t)L.size;
    uint32_t n = 0; alias_key ks[16];
    for (uint32_t i = 0; i < pl->n && n < 16; i++) {
        const alias_pool_ent *e = &pl->e[i];
        const alias_key *k = &e->k;
        if (k->off == nk->off && memcmp(k, nk, sizeof *nk)) {   // same storage start, another key: name the fields that keep them two textures (#427: what the key should leave out)
            static _Atomic int nm; if (atomic_fetch_add(&nm, 1) < 32) { const nvn_texdesc *a = &k->d, *b = &nk->d;
                MLOG("[alias] near-miss pool=%#llx off=%#llx a=[t%d f%d %ux%ux%u lv%u s%d stride%u pkg%d flags%#x] b=[t%d f%d %ux%ux%u lv%u s%d stride%u pkg%d flags%#x] differ=%s%s%s%s%s%s%s%s%s",
                     (unsigned long long)k->pool, (unsigned long long)k->off, a->target, a->format, a->width, a->height, a->depth, a->levels, a->samples, a->stride, a->pkg_layout, a->flags,
                     b->target, b->format, b->width, b->height, b->depth, b->levels, b->samples, b->stride, b->pkg_layout, b->flags,
                     a->target != b->target ? "target " : "", a->format != b->format ? "format " : "", a->width != b->width || a->height != b->height || a->depth != b->depth ? "size " : "",
                     a->levels != b->levels ? "levels " : "", a->samples != b->samples ? "samples " : "", a->stride != b->stride ? "stride " : "", a->pkg_layout != b->pkg_layout ? "pkg " : "",
                     a->flags != b->flags ? "flags " : "", "");
            } }
        if (!memcmp(k, nk, sizeof *nk) || k->off >= hi) continue;
        uint64_t seen = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_seen, k);
        if (k->off + (int64_t)e->size <= lo || (seen && g_fence + 1 - seen < ALIAS_IDLE)) continue;
        id av = hm_get_id(&g_alias, k);
        if (serial_holds(&g_by_serial, av)) {   // a live object's content stays unless it is idle and another texture wrote over it since its own last use / write
            uint64_t own = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_wrote, k), last = MAX(seen, own);   // a live object resolves through the serial table (no lookup here): its own GPU writes say it is in use
            if ((own && g_fence + 1 - own < ALIAS_IDLE) || !alias_overwritten(k, k->off, k->off + (int64_t)e->size, last)) continue; }
        ks[n++] = *k;
    }
    for (uint32_t j = 0; j < n; j++) {
        void *old = alias_del_locked(&ks[j]);
        if (!old) continue;
        id o = CFBridgingRelease(old);
        void *kp = (__bridge void *)o;
        void *rv = nvn_hm_get(&g_rev[SR_LIVE], &kp);
        if (rv) {
            if ((uintptr_t)rv & 1) {
                uint64_t sk = (uint64_t)(uintptr_t)rv >> 1;
                if (nvn_hm_get(&g_by_serial, &sk) == kp) {
                    defer_obj_unref(o); ser_map_del_locked(SR_LIVE, &g_by_serial, sk); drop_note(sk, DR_TAKEOVER); g_alias_dead++;
                    if (g_alias_dead_n == g_alias_dead_cap) { uint32_t c = g_alias_dead_cap ? 2 * g_alias_dead_cap : 64; uint64_t *q = realloc(g_alias_dead_ser, c * sizeof *q); if (q) { g_alias_dead_ser = q; g_alias_dead_cap = c; } }
                    if (g_alias_dead_n < g_alias_dead_cap) g_alias_dead_ser[g_alias_dead_n++] = sk;
                }
            } else {
                rev_list *rl = rv;
                for (uint32_t i = rl->n; i > 0; i--) {   // reverse: swap-with-last removal only moves indices >= i - 1 (already visited); frees on last item
                    uint64_t sk = rl->s[i - 1];
                    if (nvn_hm_get(&g_by_serial, &sk) != kp) continue;
                    defer_obj_unref(o); ser_map_del_locked(SR_LIVE, &g_by_serial, sk); drop_note(sk, DR_TAKEOVER); g_alias_dead++;
                    if (g_alias_dead_n == g_alias_dead_cap) { uint32_t c = g_alias_dead_cap ? 2 * g_alias_dead_cap : 64; uint64_t *q = realloc(g_alias_dead_ser, c * sizeof *q); if (q) { g_alias_dead_ser = q; g_alias_dead_cap = c; } }
                    if (g_alias_dead_n < g_alias_dead_cap) g_alias_dead_ser[g_alias_dead_n++] = sk;
                }
            }
        }
        @autoreleasepool { evict_note(o); }
        // A GPU-written packaged texture's own texture (gpw_mark registered it) stays its NvPkg's: only the table's reference goes, the NvPkg removes it from the residency set when it
        //   goes (its dealloc, tex_shared cleared here). Retiring it here took it out of the residency set while its serial still drew with it (#1911 review)
        if (pkg_unshare(o) || serial_holds(&g_ghost, o) || serial_holds(&g_ghost_active, o)) defer_obj_unref(o); else defer_obj_release(o);
    }
    if (n) { g_ser_gen++; g_alias_taken += n; }
}
// #357 unreferenced shared textures: no live object, finalized serial or texture ID resolves to them; the game has finalized every texture over that storage. NVN keeps the storage's
//   bytes, so an object rebuilt there with the same description must still find them (why the table keeps such textures at all); each goes once that no longer holds:
//   - never GPU-written: its content is what the storage holds (uploaded from it, or filled from it at creation), and a rebuilt texture takes it from there again: it goes at once;
//   - GPU-written: its content exists only here, so it stays while any of the GOBs the GPU wrote still holds the bytes it had then (the write ledger, gpw_stale: anything that writes
//     guest memory, the CPU, the host, a shader's storage buffer, a buffer copy, changes them). Pool Finalize and another texture over the storage end it too (nvn_be_alias_drop_pool /
//     alias_take_over); once every such GOB is rewritten its content is gone on the Switch as well;
//   - under address pressure (the low-region ledger asks its users to give memory back, s2a_lowva) the GPU-written ones go too, least recently used first: a texture rebuilt over that
//     storage then reads the GPU-written GOBs as zero, as any other texture over GPU-written storage already does (tex_init_fill / gpw_zero_rect) - running out of the low region ends
//     the game (#357 iPad, v0.2.2, 7.5 GB: 393 of 463 shared textures unreferenced when it ran out; a Mac run of the same game: 3.9 MB each, 91% GPU-written, their storage never rewritten).
//   Entries looked up in the last ALIAS_IDLE submissions are spared (an object rebuilt every frame finds its texture: Breath of the Wild's transient render targets), and so are display /
//   video-decode textures. alias_orphan_pass runs on the frame hook (nvn_be_mem_stat, every 300 frames)
static uint64_t g_alias_orph_cache, g_alias_orph_rw, g_alias_orph_valve, g_alias_orph_cache_b, g_alias_orph_rw_b, g_alias_orph_valve_b;   // released: never GPU-written / GPU-written storage rewritten since / under address pressure (count, bytes)
static uint64_t res_bytes(id o);
static int gpw_stale(const uint8_t *mem, uint64_t size, uint64_t **runs, uint64_t *bytes);
static int gpw_stale_land(const uint8_t *mem, uint64_t size, uint64_t **runs, uint64_t *bytes);   // the stale runs a landing may write (see GPW_CPU)
static const s2a_lowva_api *g_orph_lv; static int g_orph_lv_me; static int64_t g_orph_noted;   // the low-region ledger (NULL: unit tests / replay), our user number, the bytes noted to it
static int alias_orph_cand(uint32_t i, CFSetRef held, alias_key *k) {   // caller holds g_smu: entry i is unreferenced, idle, not display / video
    if (!nvn_hm_val_at(&g_alias, i) || CFSetContainsValue(held, nvn_hm_val_at(&g_alias, i))) return 0;
    memcpy(k, nvn_hm_key_at_c(&g_alias, i), sizeof *k);
    uint64_t seen = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_seen, k);
    return !(seen && g_fence + 1 - seen < ALIAS_IDLE) && !(k->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE));
}
static os_unfair_lock g_rmu;
static void treg_add_held(CFMutableSetRef held);   // caller holds g_rmu and g_smu
static CFMutableSetRef alias_held(void) {   // caller holds g_rmu and g_smu: what live objects, finalized serials, and active texture IDs still resolve to
    CFMutableSetRef held = CFSetCreateMutable(NULL, 0, NULL);
    nvn_hmap *hm[] = {&g_by_serial, &g_ghost, &g_ghost_active};
    for (int t = 0; t < 3; t++) for (uint32_t i = 0; i < hm[t]->cap; i++) if (nvn_hm_val_at(hm[t], i)) {
        CFSetAddValue(held, nvn_hm_val_at(hm[t], i));
        id pt = pkg_tex_of((__bridge id)nvn_hm_val_at(hm[t], i)); if (pt) CFSetAddValue(held, (__bridge const void *)pt);
    }
    treg_add_held(held);
    return held;
}
// g_rmu 一律经 rmu_lock / rmu_trylock / rmu_unlock 拿放：顺带记「本线程持着 g_rmu」（t_rmu_held）。os_unfair_lock 不可重入，
//   持 g_rmu 的段里有路径会走到要拿它的函数：encode_args_ 持锁查绑定地址（mtl_gpu_addr），地址不在任何池里时兜底当场登记池
//   （addr_adhoc → nvn_be_pool_add → ptba_drop_range），再拿 g_rmu 时系统直接 abort（11-29 一款平台动作游戏打斗中整局被杀）。
//   这类函数看 t_rmu_held：本线程已持就照「caller holds g_rmu」直接做，不再拿
static _Thread_local int t_rmu_held;
static inline void rmu_lock(void) { hl_unfair_lock(&g_rmu); t_rmu_held = 1; }
static inline bool rmu_trylock(void) { if (!os_unfair_lock_trylock(&g_rmu)) return false; t_rmu_held = 1; return true; }
static inline void rmu_unlock(void) { t_rmu_held = 0; os_unfair_lock_unlock(&g_rmu); }
static uint64_t alias_orph_drop(const alias_key *k, int why) {   // caller holds g_smu; why 0 never GPU-written, 1 rewritten, 2 pressure; returns the bytes let go
    uint64_t wf = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_wrote, k);   // #674: the writeback reads only after this fence is done (the write may still be on the main queue)
    void *old = alias_del_locked(k);
    if (!old) return 0;
    id o = CFBridgingRelease(old); uint64_t b = res_bytes(o);
    if (why == 0) { g_alias_orph_cache++; g_alias_orph_cache_b += b; } else if (why == 1) { g_alias_orph_rw++; g_alias_orph_rw_b += b; } else { g_alias_orph_valve++; g_alias_orph_valve_b += b; }
    int queued = 0;
    if (why == 2 && alias_wb_eligible(k, o, 0)) {
        if (g_alias_wb_n == g_alias_wb_cap) {
            uint32_t nc = g_alias_wb_cap ? 2 * g_alias_wb_cap : 16;
            alias_wb_e *q = realloc(g_alias_wb, nc * sizeof *q);
            if (q) { g_alias_wb = q; g_alias_wb_cap = nc; }
        }
        if (g_alias_wb_n < g_alias_wb_cap) {
            g_alias_wb[g_alias_wb_n++] = (alias_wb_e){*k, (void *)CFBridgingRetain(o), wf};
            atomic_store_explicit(&g_alias_wb_cnt, g_alias_wb_n, memory_order_release);
            queued = 1;
        }
    }
    if (!queued) defer_obj_release(o);
    g_ser_gen++;
    return b;
}
static uint64_t alias_orph_evict(void *ctx, uint64_t want) {   // the low-region ledger's give-back callback (it holds its own lock; g_rmu / g_smu may be held by the thread that asked: then nothing this time)
    (void)ctx;
    if (!rmu_trylock()) return 0;
    if (pthread_mutex_trylock(&g_smu)) { rmu_unlock(); return 0; }
    CFMutableSetRef held = alias_held();
    rmu_unlock();
    uint32_t n = 0; alias_key *ks = g_alias.n ? malloc(g_alias.n * sizeof *ks) : NULL; uint64_t *seen = g_alias.n ? malloc(g_alias.n * sizeof *seen) : NULL;
    for (uint32_t i = 0; ks && seen && i < g_alias.cap; i++) { alias_key k;
        if (!alias_orph_cand(i, held, &k) || !nvn_hm_get(&g_alias_wrote, &k)) continue;
        ks[n] = k; seen[n++] = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_seen, &k); }
    CFRelease(held);
    uint64_t freed = 0;
    while (freed < want && n) { uint32_t m = 0; for (uint32_t j = 1; j < n; j++) if (seen[j] < seen[m]) m = j;   // least recently looked up first
        freed += alias_orph_drop(&ks[m], 2); ks[m] = ks[n - 1]; seen[m] = seen[n - 1]; n--; }
    if (freed && g_orph_lv) { g_orph_lv->note(g_orph_lv_me, -(int64_t)freed); g_orph_noted -= (int64_t)freed; }
    pthread_mutex_unlock(&g_smu);
    free(ks); free(seen);
    if (freed) MLOG("unreferenced shared textures: %llu MB of GPU-written ones let go for the low-region ledger (asked for %llu MB; %llu in total)", (unsigned long long)(freed >> 20), (unsigned long long)(want >> 20), (unsigned long long)g_alias_orph_valve);
    return freed;
}
// A texture buffer must be aligned even when it is only the source of a later
// GPU copy. Its initial Metal view starts at the preceding aligned offset. Keep
// the guest byte offset for the copy and lead-table paths, also across upgrades.
// The carrier keeps the guest width: a leading element must never look like a
// wider canvas or change the number of texels to copy.
static char g_tbuf_origin_key;
static _Atomic int g_tbuf_shifted;
static NSUInteger tbuf_origin(__unsafe_unretained id<MTLTexture> t) {
    if (__builtin_expect(atomic_load_explicit(&g_tbuf_shifted, memory_order_relaxed), 0)) {
        for (__unsafe_unretained id<MTLTexture> p = t; p; p = p.parentTexture) {
            NSNumber *o = objc_getAssociatedObject(p, &g_tbuf_origin_key);
            if (o) return o.unsignedIntegerValue;
        }
    }
    return t.bufferOffset;
}
static void tbuf_set_origin(id<MTLTexture> t, NSUInteger offset) {
    if (t && offset != t.bufferOffset) {
        objc_setAssociatedObject(t, &g_tbuf_origin_key, @(offset), OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        atomic_store_explicit(&g_tbuf_shifted, 1, memory_order_relaxed);
    }
}
static uint64_t g_tbuf_view_hits, g_tbuf_view_misses;
typedef struct { uint64_t mem; uint32_t width, pf, pad; uint64_t want_usage; } tbuf_view_key;
typedef struct {
    tbuf_view_key k;
    __unsafe_unretained id<MTLBuffer> buf;
    void *ptr;
    uint64_t off, last_fence;
    __strong id<MTLTexture> strong;
    __weak id<MTLTexture> weak;
} tbuf_view_e;
static nvn_hmap g_tbuf_views = {.klen = sizeof(tbuf_view_key)};
static nvn_hmap g_tbuf_view_by_ptr = {.klen = sizeof(void *)};   // (__bridge void *)mt -> tbuf_view_e * (under g_smu)
static CFMutableSetRef g_tbuf_view_set;   // strong set identity under g_smu (O(1) tbuf_view_has check)
static int tbuf_view_has(id o) {   // caller holds g_smu (matches alias_has)
    return o && g_tbuf_view_set && CFSetContainsValue(g_tbuf_view_set, (__bridge const void *)o);
}
static void tbuf_ptr_bind(tbuf_view_e *e, __unsafe_unretained id<MTLTexture> mt) {   // caller holds g_smu
    void *np = (__bridge void *)mt;
    if (e->ptr && e->ptr != np) {
        if (nvn_hm_get(&g_tbuf_view_by_ptr, &e->ptr) == e) nvn_hm_del(&g_tbuf_view_by_ptr, &e->ptr);
    }
    e->ptr = np;
    if (np) nvn_hm_put(&g_tbuf_view_by_ptr, &np, e);
}
static void tbuf_view_free_entry(tbuf_view_e *e, int defer_strong) {
    if (!e) return;
    if (e->ptr && nvn_hm_get(&g_tbuf_view_by_ptr, &e->ptr) == e) nvn_hm_del(&g_tbuf_view_by_ptr, &e->ptr);
    e->ptr = NULL;
    if (e->strong) {
        if (g_tbuf_view_set) CFSetRemoveValue(g_tbuf_view_set, (__bridge const void *)e->strong);
        if (defer_strong) defer_obj_release(e->strong);
        else res_remove(e->strong);
        e->strong = nil;
    }
    e->weak = nil;
    free(e);
}
static id<MTLTexture> tbuf_view_lookup(const tbuf_view_key *k, id<MTLBuffer> buf, uint64_t off, int dead, int *promoted) {
    hl_mutex_lock(&g_smu);
    tbuf_view_e *e = nvn_hm_get(&g_tbuf_views, k);
    id<MTLTexture> mt = nil;
    if (e) {
        mt = e->strong ?: e->weak;
        if (!mt || e->buf != buf || e->off != off || mt.buffer != buf || tbuf_origin(mt) != off) {
            nvn_hm_del(&g_tbuf_views, k); tbuf_view_free_entry(e, 1); mt = nil;
        } else {
            e->last_fence = g_fence + 1;
            if (!e->strong && (!dead || promoted)) {   // promote weak hit (live serial or repeat hit) to strong
                e->strong = mt;
                if (!g_tbuf_view_set) g_tbuf_view_set = CFSetCreateMutable(NULL, 0, NULL);
                CFSetAddValue(g_tbuf_view_set, (__bridge const void *)mt);
                if (promoted) *promoted = 1;
            }
            g_tbuf_view_hits++;
        }
    }
    pthread_mutex_unlock(&g_smu);
    return mt;
}
static void tbuf_view_store(const tbuf_view_key *k, id<MTLBuffer> buf, uint64_t off, id<MTLTexture> mt, int pin_strong) {
    hl_mutex_lock(&g_smu);
    tbuf_view_e *e = nvn_hm_get(&g_tbuf_views, k);
    if (!e) {
        e = calloc(1, sizeof *e);
        if (e) { e->k = *k; nvn_hm_put(&g_tbuf_views, k, e); }
    }
    if (e) {
        if (e->strong && e->strong != mt) {
            if (g_tbuf_view_set) CFSetRemoveValue(g_tbuf_view_set, (__bridge const void *)e->strong);
            defer_obj_release(e->strong);
            e->strong = nil;
        }
        e->buf = buf; e->off = off; e->last_fence = g_fence + 1; e->weak = mt;
        tbuf_ptr_bind(e, mt);
        if (pin_strong) {
            e->strong = mt;
            if (!g_tbuf_view_set) g_tbuf_view_set = CFSetCreateMutable(NULL, 0, NULL);
            CFSetAddValue(g_tbuf_view_set, (__bridge const void *)mt);
        }
        g_tbuf_view_misses++;
    }
    pthread_mutex_unlock(&g_smu);
}
static void tbuf_view_pin(__unsafe_unretained id<MTLTexture> mt) {
    if (!mt) return;
    void *p = (__bridge void *)mt;
    hl_mutex_lock(&g_smu);
    tbuf_view_e *e = nvn_hm_get(&g_tbuf_view_by_ptr, &p);
    if (e) {
        if ((__bridge void *)e->strong == p) {
            e->last_fence = g_fence + 1;
        } else if (!e->strong) {
            id<MTLTexture> w = e->weak;
            if (w == mt) {
                e->last_fence = g_fence + 1;
                e->strong = mt;
                if (!g_tbuf_view_set) g_tbuf_view_set = CFSetCreateMutable(NULL, 0, NULL);
                CFSetAddValue(g_tbuf_view_set, p);
            } else if (!w) {
                nvn_hm_del(&g_tbuf_views, &e->k);
                tbuf_view_free_entry(e, 1);
            }
        }
    }
    pthread_mutex_unlock(&g_smu);
}
static void tbuf_view_upgrade(id<MTLTexture> base, id<MTLTexture> upgraded) {
    if (!base || !upgraded || base == upgraded) return;
    void *p = (__bridge void *)base;
    hl_mutex_lock(&g_smu);
    tbuf_view_e *e = nvn_hm_get(&g_tbuf_view_by_ptr, &p);
    if (e && ((__bridge void *)e->strong == p || (!e->strong && e->weak == base))) {
        if (e->strong) {
            if (g_tbuf_view_set) CFSetRemoveValue(g_tbuf_view_set, p);
        }
        e->strong = upgraded;
        if (!g_tbuf_view_set) g_tbuf_view_set = CFSetCreateMutable(NULL, 0, NULL);
        CFSetAddValue(g_tbuf_view_set, (__bridge const void *)upgraded);
        e->weak = upgraded; e->last_fence = g_fence + 1;
        tbuf_ptr_bind(e, upgraded);
    }
    pthread_mutex_unlock(&g_smu);
}
static void tbuf_drop_range(uintptr_t lo, uintptr_t hi) {
    if (hi <= lo) return;
    hl_mutex_lock(&g_smu);
    for (uint32_t i = 0; i < g_tbuf_views.cap;) {
        tbuf_view_e *e = nvn_hm_val_at(&g_tbuf_views, i);
        if (!e) { i++; continue; }
        if (e->k.mem >= (uint64_t)lo && e->k.mem < (uint64_t)hi) {
            nvn_hm_del(&g_tbuf_views, &e->k);
            tbuf_view_free_entry(e, 1);
        } else i++;
    }
    pthread_mutex_unlock(&g_smu);
}
static void tbuf_orphan_pass(void) {
    if (!g_tbuf_views.n) return;
    rmu_lock();
    hl_mutex_lock(&g_smu);
    CFMutableSetRef held = alias_held();
    rmu_unlock();
    for (uint32_t i = 0; i < g_tbuf_views.cap;) {
        tbuf_view_e *e = nvn_hm_val_at(&g_tbuf_views, i);
        if (!e) { i++; continue; }
        id<MTLTexture> cur = e->strong ?: e->weak;
        if (!cur) { nvn_hm_del(&g_tbuf_views, &e->k); tbuf_view_free_entry(e, 1); continue; }
        if (e->strong && !CFSetContainsValue(held, (__bridge const void *)e->strong) && e->last_fence + ALIAS_IDLE <= g_fence + 1) {
            nvn_hm_del(&g_tbuf_views, &e->k);
            tbuf_view_free_entry(e, 1);
            continue;
        }
        i++;
    }
    CFRelease(held);
    pthread_mutex_unlock(&g_smu);
}
static void alias_orphan_pass(void) {
#if TARGET_OS_IPHONE   // On macOS, MTLStorageModePrivate textures do not occupy the low-VA region s2a_lowva tracks; evicting them frees 0 low-VA bytes while discarding live GPU-written content (#674)
    if (!g_orph_lv) { static int looked; if (!looked) { looked = 1;
        const s2a_lowva_api *(*get)(void) = (const s2a_lowva_api *(*)(void))dlsym(RTLD_DEFAULT, "s2a_lowva"); const s2a_lowva_api *lv = get ? get() : NULL;
        if (lv && lv->size >= sizeof(s2a_lowva_api) && lv->version == S2A_LOWVA_VERSION) { g_orph_lv = lv; g_orph_lv_me = lv->user("unreferenced shared textures", alias_orph_evict, NULL); } } }
#endif
    typedef struct { alias_key k; const uint8_t *mem; uint64_t size; } cand_t;
    rmu_lock();
    hl_mutex_lock(&g_smu);
    CFMutableSetRef held = alias_held();
    rmu_unlock();
    uint32_t nc = 0, nw = 0; alias_key *cache = g_alias.n ? malloc(g_alias.n * sizeof *cache) : NULL; cand_t *wr = g_alias.n ? malloc(g_alias.n * sizeof *wr) : NULL;
    int64_t wbytes = 0;
    for (uint32_t i = 0; cache && wr && i < g_alias.cap; i++) { alias_key k;
        if (!alias_orph_cand(i, held, &k)) continue;
        if (!nvn_hm_get(&g_alias_wrote, &k)) { cache[nc++] = k; continue; }
        const pool_t *p = (const pool_t *)(uintptr_t)k.pool; nvn_texlayout L; nvn_tex_layout(&k.d, &L);
        wbytes += (int64_t)res_bytes((__bridge id)nvn_hm_val_at(&g_alias, i));
        if (p && p->mem && L.size) wr[nw++] = (cand_t){k, p->mem + k.off, L.size};
    }
    CFRelease(held);
    for (uint32_t j = 0; j < nc; j++) alias_orph_drop(&cache[j], 0);
    pthread_mutex_unlock(&g_smu);
    uint32_t nr = 0;
    for (uint32_t j = 0; j < nw; j++) {   // outside g_smu: the write ledger has its own lock
        uint64_t *runs = NULL, b = 0; int n = gpw_stale(wr[j].mem, wr[j].size, &runs, &b); free(runs);
        if (n == 0) wr[nr++] = wr[j];
    }
    if (nr) { rmu_lock(); hl_mutex_lock(&g_smu); CFMutableSetRef h2 = alias_held(); rmu_unlock();
        for (uint32_t j = 0; j < nr; j++) { void *v = nvn_hm_get(&g_alias, &wr[j].k); uint64_t seen = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_seen, &wr[j].k);
            if (!v || CFSetContainsValue(h2, v) || (seen && g_fence + 1 - seen < ALIAS_IDLE)) continue;   // taken up again meanwhile
            wbytes -= (int64_t)alias_orph_drop(&wr[j].k, 1); }
        CFRelease(h2); pthread_mutex_unlock(&g_smu); }
    if (g_orph_lv) { hl_mutex_lock(&g_smu); int64_t d = wbytes - g_orph_noted; g_orph_noted = wbytes; pthread_mutex_unlock(&g_smu); if (d) g_orph_lv->note(g_orph_lv_me, d); }   // attribution: the ledger asks the largest holders first
    free(cache); free(wr);
    tbuf_orphan_pass();
}
static __unsafe_unretained id serial_get(uint64_t k) { hl_mutex_lock(&g_smu); __unsafe_unretained id o = hm_get_id(&g_by_serial, &k); pthread_mutex_unlock(&g_smu); return o; }
static void serial_put(uint64_t k, id o) {
    hl_mutex_lock(&g_smu);
    id old = hm_get_id(&g_by_serial, &k);
    int existed = old != nil || hm_get_id(&g_ghost, &k) != nil || hm_get_id(&g_ghost_active, &k) != nil;
    if (old) { if (alias_has(old) || tbuf_view_has(old)) defer_obj_unref(old); else defer_obj_release(old); }
    ser_map_put_locked(SR_LIVE, &g_by_serial, k, o);
    if (existed) g_ser_gen++; else g_ser_new_gen++;
    pthread_mutex_unlock(&g_smu);
}
static void serial_del_why_ex(uint64_t k, int why, int bump_gen) { hl_mutex_lock(&g_smu); id old = hm_get_id(&g_by_serial, &k);
    if (old) { if (alias_has(old) || tbuf_view_has(old)) defer_obj_unref(old); else defer_obj_release(old); ser_map_del_locked(SR_LIVE, &g_by_serial, k); if (bump_gen) g_ser_gen++; drop_note(k, why); }
    pthread_mutex_unlock(&g_smu); }
static void serial_del_why(uint64_t k, int why) { serial_del_why_ex(k, why, 1); }
static void serial_del(uint64_t k) { serial_del_why(k, DR_OTHER); }   // nothing to drop: the texture ID caches stay valid
// Texture serials owned by a live NVN texture object (TextureInitialize until Finalize or re-initialization, hle_nvn.c). Command records and texture pool registrations snapshot the
// texture object (tex_snap in hle_nvn.c, nvn_be_reg_tex), so replay can resolve a texture the game has already finalized: Breath of the Wild records each frame's transient render targets
// (the HUD captures, the 640x360 half-resolution buffers) and finalizes their objects before it submits. Those serials went back into g_by_serial and stayed there for good, as no second
// Finalize comes: about 10 a frame, 200,000 after an hour in the first shrine. A dead serial resolves through g_ghost instead, a small table whose oldest entry goes when a new one comes,
// so a record replayed again soon still finds its texture
enum { NGHOST = 512 };
static nvn_hmap g_tex_live = {.klen = 8};   // serial → (void *)1, under g_smu
static nvn_hmap g_ghost = {.klen = 8}; static uint64_t g_ghost_ring[NGHOST]; static unsigned g_ghost_next; static uint64_t g_ghost_puts;
int nvn_be_tex_is_live(uint64_t ser) { hl_mutex_lock(&g_smu); int r = nvn_hm_get(&g_tex_live, &ser) != NULL; pthread_mutex_unlock(&g_smu); return r; }   // 这个序号的贴图对象还活着（没 Finalize / 重新初始化）
uint32_t nvn_be_tex_live_n(void) { hl_mutex_lock(&g_smu); uint32_t n = g_tex_live.n; pthread_mutex_unlock(&g_smu); return n; }   // 活着的贴图对象数（宽屏胶水表满时对照：是游戏真有这么多，还是登记漏还）
static void tp_reg(const tex_t *t);   // upload ahead (with page_count)
static nvn_hmap g_snap_texaddr; static int g_snap_on = -1;   // 即时存档：对象序号 → 游戏里贴图对象的地址（恢复时按地址把 GPU 私有贴图建出来再写回内容）
int s2a_snap_saving(void) __attribute__((weak));   // runtime/src/snapshot.c：即时存档开关的唯一定义处
// 弱链接[nvntest]：s2a_snap_saving（runtime/src/snapsw.c 提供；图形单测不链宿主，链接行按这行放行未定义）
// 弱链接[nvntest]：s2a_snap_arena_get（runtime/src/vawin.c 提供，nvn_snap.inc 用；同上）
// 弱链接[nvntest]：s2a_snap_arena_set（同上）
// 弱链接[nvntest]：s2a_snap_progress（runtime/src/snapshot.c 存档看门狗，nvn_snap.inc 用；同上）
// 弱链接[nvntest]：s2a_fatal_pipe_note（runtime/src/fatal_pipe_ring.inc 经 crash.c 提供，最近绑定管线环 ring_note 用；同上）
// 弱链接[nvntest]：s2a_snap_conv_fread（runtime/src/snapshot.c 提供，nvn_snap.inc 经 snapfmt.h snap_fread 用：快照布局变了按字段转；同上）
static int snap_on(void) { if (g_snap_on < 0) g_snap_on = s2a_snap_saving ? s2a_snap_saving() : 0; return g_snap_on; }
void nvn_be_tex_init(const tex_t *t) { if (!t->serial) return; atomic_fetch_add(&g_tex_init_n, 1); hl_mutex_lock(&g_smu); nvn_hm_put(&g_tex_live, &t->serial, (void *)1);
    if (snap_on()) { if (!g_snap_texaddr.klen) nvn_hm_init(&g_snap_texaddr, 8); nvn_hm_put(&g_snap_texaddr, &t->serial, (void *)t); }
    pthread_mutex_unlock(&g_smu); tp_reg(t); }
static void obj_drop(id o) { if (alias_has(o) || tbuf_view_has(o)) defer_obj_unref(o); else defer_obj_release(o); }   // caller holds g_smu
// 大池并块（big_retire_flush）：直接建在退下的块上的贴图退掉。内容就是游戏内存，下次解析在并成的新块上重建；序号代动了，贴图编号缓存全部重新解析。提交开头调，没有在录的提交
static int big_view_on(id o, NSHashTable *bufs) {
    if (![o conformsToProtocol:@protocol(MTLTexture)]) return 0;   // 打包贴图（NvPkg）有自己的存储
    id<MTLTexture> t = (id<MTLTexture>)o; id<MTLBuffer> b = t.buffer ? t.buffer : t.parentTexture.buffer;
    return b && [bufs containsObject:b];
}
static void big_views_retire(NSHashTable *bufs) {
    if (!bufs.count) return;
    hl_mutex_lock(&g_smu); uint32_t cap = MAX(g_alias.n, MAX(g_by_serial.n, g_ghost.n)) + 1; int n = 0;
    uint64_t *sk = malloc(cap * sizeof *sk); alias_key *ak = malloc(cap * sizeof *ak);
    if (sk && ak) {
        uint32_t m = 0; for (uint32_t i = 0; i < g_alias.cap; i++) { void *v = nvn_hm_val_at(&g_alias, i); if (v && big_view_on((__bridge id)v, bufs)) memcpy(&ak[m++], nvn_hm_key_at_c(&g_alias, i), sizeof *ak); }
        for (uint32_t j = 0; j < m; j++) alias_orph_drop(&ak[j], 0);
        n += (int)m;
        nvn_hmap *ms[2] = {&g_by_serial, &g_ghost};
        for (int t = 0; t < 2; t++) {
            m = 0; for (uint32_t i = 0; i < ms[t]->cap; i++) { void *v = nvn_hm_val_at(ms[t], i); if (v && big_view_on((__bridge id)v, bufs)) memcpy(&sk[m++], nvn_hm_key_at_c(ms[t], i), sizeof *sk); }
            for (uint32_t j = 0; j < m; j++) { obj_drop(hm_get_id(ms[t], &sk[j])); ser_map_del_locked(rev_tbl(ms[t]), ms[t], sk[j]); }
            n += (int)m;
        }
        if (n) g_ser_gen++;
    }
    free(sk); free(ak); pthread_mutex_unlock(&g_smu);
    if (n) MLOG("memory pool: %d textures made on the chunks let go are made again on next use", n);
}
// A submission can resolve more finalized textures than the ring holds (S2Arm 11-05, after upstream PR #1299 commit 2 "A bindless pool churns finalized textures within a submission",
//   MIT, seedds/upstream 9fb44679: about 12,000 finalized descriptors in Ocarina of Time's Kokiri Forest, 18.9 GB resident on the Mac). The ring then evicted a texture that draws already
//   encoded in the same submission use, the next resolution made it again (a packaged one re-uploaded), and every copy stayed alive until the submission's fence. Finalized serials
//   resolved while a submission is encoded (submit thread, g_cb open) are also held in g_ghost_active until it ends: a lookup finds them there after the ring has let them go, and the ring
//   does not drop them early; ghost_finish_submission releases the overflow behind this submission's fence
static __unsafe_unretained id tex_get(uint64_t k) {
    hl_mutex_lock(&g_smu);
    __unsafe_unretained id o = hm_get_id(&g_by_serial, &k);
    if (!o && g_ghost_active.n) o = hm_get_id(&g_ghost_active, &k);
    if (!o && g_ghost.n && (o = hm_get_id(&g_ghost, &k)) && g_cb && on_sub_thread()) ser_map_put_locked(SR_ACTIVE, &g_ghost_active, k, o);
    pthread_mutex_unlock(&g_smu);
    return o;
}
static void tex_put_locked(uint64_t k, id o) {   // caller owns g_smu
    // Serials from 2^62 up are external textures, never initialized by the game.
    int live = k >= (1ull << 62) || nvn_hm_get(&g_tex_live, &k) || nvn_hm_get(&g_pool_held, &k);
    id active = live ? nil : hm_get_id(&g_ghost_active, &k);
    nvn_hmap *m = live ? &g_by_serial : active && !hm_get_id(&g_ghost, &k) ? &g_ghost_active : &g_ghost;   // evicted from the ring earlier in this submission: replaced where it is held
    id old = hm_get_id(m, &k);
    int evicted = 0;
    int fresh_live = (m == &g_by_serial && !old && !hm_get_id(&g_ghost, &k) && !hm_get_id(&g_ghost_active, &k));
    if (old) { if (old != o) obj_drop(old); }
    else if (m == &g_ghost) {
        uint64_t *slot = &g_ghost_ring[g_ghost_next++ % NGHOST];
        if (*slot) { id ev = hm_get_id(&g_ghost, slot); if (ev) { if (ev != hm_get_id(&g_ghost_active, slot)) obj_drop(ev); evicted = 1; } ser_map_del_locked(SR_GHOST, &g_ghost, *slot); }   // still used by this submission: dropped when it ends
        *slot = k; g_ghost_puts++;
    }
    ser_map_put_locked(rev_tbl(m), m, k, o);
    if (fresh_live && !evicted) g_ser_new_gen++; else g_ser_gen++;
    if (m == &g_ghost && (active || (g_cb && on_sub_thread()))) ser_map_put_locked(SR_ACTIVE, &g_ghost_active, k, o);
}
static void tex_put(uint64_t k, id o) {
    hl_mutex_lock(&g_smu);
    tex_put_locked(k, o);
    pthread_mutex_unlock(&g_smu);
}
// End of the submission's encoding (nvn_be_sub_commit, before its fence is taken): finalized textures the ring no longer holds are dropped behind this submission's fence, the rest stay in the ring.
//   The texture ID caches resolved them; g_ser_gen moves so they resolve again
static uint64_t g_ghost_kept;   // textures held past their ring eviction until their submission ended
static uint64_t g_ghost_shared;   // finalized serials resolved straight to a shared texture (tex_mtl_)
static void ghost_finish_submission(void) {
    hl_mutex_lock(&g_smu);
    int dropped = 0;
    for (uint32_t i = 0; i < g_ghost_active.cap && g_ghost_active.n; i++) {
        void *v = nvn_hm_val_at(&g_ghost_active, i); if (!v) continue;
        if (nvn_hm_get(&g_ghost, nvn_hm_key_at_c(&g_ghost_active, i)) != v) { obj_drop((__bridge id)v); dropped++; }
    }
    if (g_ghost_active.n) { nvn_hm_clear(&g_ghost_active, hm_rel); rev_clear_locked(SR_ACTIVE); }
    if (dropped) { g_ser_gen++; g_ghost_kept += (uint64_t)dropped; }
    pthread_mutex_unlock(&g_smu);
}
// NVN ⇄ GL 纹理互操作（nvnTextureBuilderSetGLTextureName；11-03 火影羁绊：Scaleform 往 GL 纹理画界面，游戏按纹理名建 NVN 纹理，场景先拷进去、界面画完再拷回 NVN 画面）。
//   真机两边是同一块显存：NVN 纹理的格式 / 尺寸 / 级数取 GL 纹理的（构建器上那几项不看），存储就是 GL 那张。本层把 GL 层交出的 MTLTexture 登记在这个序号下，
//   NVN 的拷贝 / 采样 / 渲染目标解析（tex_mtl）直接拿到它；GL 内部格式换成 NVN 格式后，按 NVN 格式该用的 Metal 格式核一遍，对不上不登记（报红，免得按错格式解释同一份字节）。
//   原先只记名字，NVN 纹理格式 0、0×0，「texture format 0 has no Metal equivalent」，两次拷贝都落空，界面画不到屏上
id<MTLTexture> gl_tex_export(uint32_t name, uint32_t *internal, uint32_t *levels);   // gfx/gl/gl_tex.m
static int gl_internal_to_nvn(uint32_t f) {
    switch (f) {
        case 0x8058: return NVN_FORMAT_RGBA8; case 0x8C43: return NVN_FORMAT_RGBA8_SRGB; case 0x881A: return NVN_FORMAT_RGBA16F; case 0x8814: return NVN_FORMAT_RGBA32F;
        case 0x8229: return NVN_FORMAT_R8; case 0x822B: return NVN_FORMAT_RG8; case 0x8059: return NVN_FORMAT_RGB10A2; case 0x8C3A: return NVN_FORMAT_R11G11B10F;
        case 0x8D62: return NVN_FORMAT_RGB565; case 0x81A5: return NVN_FORMAT_DEPTH16; case 0x81A6: return NVN_FORMAT_DEPTH24; case 0x8CAC: return NVN_FORMAT_DEPTH32F;
        case 0x88F0: return NVN_FORMAT_DEPTH24_STENCIL8;
    }
    return 0;
}
int nvn_be_tex_from_gl(tex_t *t, uint32_t gl_name) { @autoreleasepool {
    uint32_t internal = 0, levels = 0; id<MTLTexture> img = gl_tex_export(gl_name, &internal, &levels);
    if (!img) { RED_ONCE(137, "nvnTextureBuilderSetGLTextureName: GL texture %u has no 2D storage (not a texture, not 2D, or level 0 undefined); the NVN texture stays empty (first case)", gl_name); return 0; }
    int f = gl_internal_to_nvn(internal); uint32_t pf = 0; uint8_t swz[4];
    if (!f || !nvn_fmt_to_mtl((uint32_t)f, &pf, swz) || pf != (uint32_t)img.pixelFormat) {
        RED_ONCE(138, "nvnTextureBuilderSetGLTextureName: GL texture %u internal format %#x (Metal %lu) has no NVN format stored the same way; the NVN texture stays empty (first case)", gl_name, internal, (unsigned long)img.pixelFormat);
        return 0;
    }
    t->d.target = NVN_TEXTURE_TARGET_2D; t->d.format = f; t->d.width = (uint32_t)img.width; t->d.height = (uint32_t)img.height; t->d.depth = 1; t->d.levels = levels; t->d.samples = 0; t->d.stride = 0;
    tex_put(t->serial, img);
    static int once; if (!once++) MLOG("GL texture interop: NVN texture ser=%llu is GL texture %u (%ux%u, format %#x, %u levels), same storage", (unsigned long long)t->serial, gl_name, t->d.width, t->d.height, f, levels);
    return 1;
}}
// Host record of a packaged texture: the current MTLTexture, the upload stamp, and the global write generation at the last check
// spare: the texture the last re-upload replaced, kept resident and written by the next re-upload once the GPU has passed spare_fence (a texture the CPU rewrites every frame, a movie frame,
// alternates between two textures instead of allocating one per frame: Link's Awakening's title movie made and freed an 8 MB texture a frame)
static void ph_free(uint64_t *ph, uint32_t n);
// 后台把 Metal 画出的内容落回客体时，内存页对所有描述都要报写。
// 只给写入者留一份最近一次落回的页指纹；下次检查仍核对客体的实际字节。
typedef struct { const void *mem; uint64_t size, wf, stamp; uint32_t first, count; uint64_t hash[]; } land_pages;
@interface NvPkg : NSObject { @public land_pages *landed; id<MTLTexture> tex, spare, view; uint64_t stamp, seen, hash, spare_fence, vgen, vseen, check_epoch; const void *span; int sparse, vbase; uint64_t *ph, *pgpu; uint32_t nph; int pre; uint64_t pre_fp, vpw_fresh; void *stex; uint64_t lseq; uint64_t (*runs)[2]; int nruns; uint8_t tex_shared; } @end   // tex_shared: tex is also the sharing table's (gpw_mark); the table's removal is then the NvPkg's own   // lseq / runs / nruns：稀疏贴图上次整段走页表时的映射日志序号与背后的物理段（nruns 0 = 没缓存，-1 = 段太多不缓存；马车世界缺口 ①，pkg_sparse_clean）   // hash: full hash of the uploaded content under DM_NVN_DIRTYCHECK; span: its tracked range (nvn_dirty_span, NULL = untracked);
static void evict_note(id obj) {
    id o = [obj isKindOfClass:[NvPkg class]] ? ((NvPkg *)obj)->tex : obj;
    id<MTLTexture> m = [o conformsToProtocol:@protocol(MTLTexture)] ? o : nil; while (m.parentTexture) m = m.parentTexture;
    if (!m) return;
    hl_unfair_lock(&g_evict_lk); if (!g_evict_w) g_evict_w = [NSHashTable weakObjectsHashTable]; [g_evict_w addObject:m]; g_evict_n++; os_unfair_lock_unlock(&g_evict_lk);
}
// sparse: in a sparse virtual pool, read through its page table (hle_nvn.c nvn_sparse_*), vgen the page table's generation at the upload and vseen at the last look; view: what it is bound as (sparse_view)
// 隨包貼圖的回收（DM_NVN_PKG_RECYCLE，Mac 缺省開；要解決的問題同 nxnative 5a2455986，MIT）：有的遊戲每幀把同樣幾張小貼圖在新物件上重建，每張都是一次新分配、一次駐留集進出。
//   nxnative 把退役的貼圖物件直接給下一個序號用，要靠它的擁有者登記證明沒有別人還拿著；這裡沒有那份登記，改走回收堆（rh_place_cap）：貼圖物件每次都是新的，
//   只重用它底下的堆，堆要等舊貼圖最後一個引用（含視圖）消失才回到等待表。只給最近反覆放掉的形狀用（nvn_churn.h），長駐的貼圖照舊精確分配
#include "nvn_churn.h"
enum { PKG_RH_MAX = 4 << 20 };
static nvn_churn g_pkg_churn; static os_unfair_lock g_pkg_churn_lk = OS_UNFAIR_LOCK_INIT; static _Atomic uint64_t g_pkg_recycled;
static uint64_t pkg_churn_key(MTLPixelFormat pf, NSUInteger w, NSUInteger h, NSUInteger dp, NSUInteger arr, NSUInteger lv, MTLTextureType tt) {
    return nvn_churn_key((uint32_t[]){(uint32_t)pf, (uint32_t)w, (uint32_t)h, (uint32_t)dp, (uint32_t)arr, (uint32_t)lv, (uint32_t)tt}, 7); }
static void pkg_churn_note(id<MTLTexture> t) {   // 一張隨包貼圖放掉了（任何執行緒）
    if (!t || !s2a_port_sw(S2A_SW_PKG_RECYCLE)) return;
    uint64_t k = pkg_churn_key(t.pixelFormat, t.width, t.height, t.depth, t.arrayLength, t.mipmapLevelCount, t.textureType), now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    hl_unfair_lock(&g_pkg_churn_lk); nvn_churn_note(&g_pkg_churn, k, now, RH_IDLE_NS); os_unfair_lock_unlock(&g_pkg_churn_lk);
}
static id<MTLTexture> pkg_recycled(const tex_t *t, MTLTextureDescriptor *d) {   // nil：照舊新分配
    if (!s2a_port_sw(S2A_SW_PKG_RECYCLE) || d.sampleCount != 1 || (t->pool && nvn_sparse_pool(t->pool))
        || (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE | NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_SPARSE | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return nil;
    uint64_t k = pkg_churn_key(d.pixelFormat, d.width, d.height, d.depth, d.arrayLength, d.mipmapLevelCount, d.textureType), now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    hl_unfair_lock(&g_pkg_churn_lk); int hot = nvn_churn_hot(&g_pkg_churn, k, now, RH_IDLE_NS); os_unfair_lock_unlock(&g_pkg_churn_lk);
    id<MTLTexture> mt = hot ? rh_place_cap(d, PKG_RH_MAX, 1) : nil;
    if (mt) { uint64_t n = atomic_fetch_add(&g_pkg_recycled, 1) + 1; if (n == 1 || !(n % 10000)) MLOG("DM_NVN_PKG_RECYCLE：第 %llu 張反覆重建的隨包貼圖放進回收堆", (unsigned long long)n); }
    return mt;
}
static void stex_pkg_free(void *s);   // nvn_stex.inc 胶水（pkg_upload_ 之前）：页还回堆
// stex：放置式稀疏贴图（nvn_stex.inc）背着的大稀疏贴图：tex 就是它的贴图，原地增量同步、不换
@implementation NvPkg
- (void)dealloc { pkg_churn_note(tex); if (!tex_shared) res_remove(tex); if (spare) res_remove(spare); ph_free(ph, nph); free(landed); free(pgpu); free(runs); if (stex) stex_pkg_free(stex); }
@end
static Class g_nvpkg_cls;
static void *rev_tex_key(id o) {
    if (!o) return NULL;
    if (!g_nvpkg_cls) g_nvpkg_cls = [NvPkg class];
    if (object_getClass(o) == g_nvpkg_cls) return (__bridge void *)((NvPkg *)o)->tex;
    return (__bridge void *)o;
}
static id pkg_tex_of(id o) { return [o isKindOfClass:[NvPkg class]] ? ((NvPkg *)o)->tex : nil; }
static int pkg_unshare(id o) {
    int n = 0; void *kp = (__bridge void *)o;
    if (!g_nvpkg_cls) g_nvpkg_cls = [NvPkg class];
    nvn_hmap *hm[] = {&g_by_serial, &g_ghost, &g_ghost_active};
    for (int t = 0; t < SR_N; t++) {
        void *rv = nvn_hm_get(&g_rev[t], &kp);
        if (!rv) continue;
        if ((uintptr_t)rv & 1) {
            uint64_t sk = (uint64_t)(uintptr_t)rv >> 1; id v = hm_get_id(hm[t], &sk);
            if (v && object_getClass(v) == g_nvpkg_cls && ((NvPkg *)v)->tex == o) { ((NvPkg *)v)->tex_shared = 0; n = 1; }
        } else {
            rev_list *rl = rv;
            for (uint32_t i = 0; i < rl->n; i++) { id v = hm_get_id(hm[t], &rl->s[i]);
                if (v && object_getClass(v) == g_nvpkg_cls && ((NvPkg *)v)->tex == o) { ((NvPkg *)v)->tex_shared = 0; n = 1; } }
        }
    }
    return n;
}
static void rev_pkg_rebind_locked(id pkg, id<MTLTexture> old_t, id<MTLTexture> new_t) {
    void *okp = (__bridge void *)old_t, *nkp = (__bridge void *)new_t;
    if (!pkg || okp == nkp) return;
    nvn_hmap *hm[] = {&g_by_serial, &g_ghost, &g_ghost_active};
    for (int t = 0; t < SR_N; t++) {
        void *rv = nvn_hm_get(&g_rev[t], &okp);
        if (!rv) continue;
        if ((uintptr_t)rv & 1) {
            uint64_t sk = (uint64_t)(uintptr_t)rv >> 1;
            if (nvn_hm_get(hm[t], &sk) == (__bridge void *)pkg) { rev_del_ptr_locked(t, sk, okp); rev_add_ptr_locked(t, sk, nkp); }
        } else {
            rev_list *rl = rv;
            for (uint32_t i = rl->n; i > 0; i--) {
                uint64_t sk = rl->s[i - 1];
                if (nvn_hm_get(hm[t], &sk) == (__bridge void *)pkg) { rev_del_ptr_locked(t, sk, okp); rev_add_ptr_locked(t, sk, nkp); }
            }
        }
    }
}
static int g_pkg_rebind_on = 1;   // 单测负对照用：关掉 = 换打包贴图时不挪幽灵表的反向项（原先的漏洞）
static int g_swap_drop_views_on = 1;   // 单测负对照用：关掉 = 换存储时不清这些序号的缓存视图（原先的漏洞）
static uint64_t g_swap_views_dropped;   // 换存储后丢过旧视图的序号数（swap_dead_views）
// 换存储（tex_swap_locked）后，这个活序号按贴图 ID / 视图参数缓存的视图（g_vc 与 g_treg 的 view / alt / ar / im）还是从旧存储做的，每个都拉住旧存储。
//   vc_get 只在同一组视图参数再查时才发现底层换了、丢掉旧视图；游戏每帧新建、之后不再用的贴图对象（一直活着）就一直拉住换下的旧存储。
//   诊断 D-P64B（0.6.13，iPhone，渲染倍率 1.5x）：每帧放大一份新渲染目标，换下的原尺寸存储被这些视图拉住、出了驻留集却没放，约每 300 帧多 1.1 GB，25 秒被系统杀。
//   1x 时不换存储所以不涨；加宽（tex_widen）、换格式 / 用途（tex_upgrade）同一条路。记下（序号, 旧存储），提交末尾 swap_dead_views 只丢根存储是旧存储的视图：
//   换完之后从新存储做的视图留着（图像原子升级后同槽位的有符号视图就是这种，t_nvn_image_atomic alias-view-only），下次用时按新存储再做
typedef struct { uint64_t ser; const void *old; } swap_dead_t;
static swap_dead_t *g_swap_dead; static uint32_t g_swap_dead_n, g_swap_dead_cap;   // 换存储后待清的（序号, 旧存储），g_smu 下，提交末尾 swap_dead_views 清
static void swap_drop_views_locked(uint64_t ser, const void *old) {   // caller holds g_smu
    if (!g_swap_drop_views_on) return;
    if (g_swap_dead_n == g_swap_dead_cap) { uint32_t c = g_swap_dead_cap ? 2 * g_swap_dead_cap : 64; swap_dead_t *q = realloc(g_swap_dead, c * sizeof *q); if (q) { g_swap_dead = q; g_swap_dead_cap = c; } }
    if (g_swap_dead_n < g_swap_dead_cap) g_swap_dead[g_swap_dead_n++] = (swap_dead_t){ser, old};
}
static int tex_swap_locked(id<MTLTexture> base, id<MTLTexture> w, int do_pkg, uint64_t check_ser, int *named_out) {
    nvn_hmap *ms[] = {&g_by_serial, &g_ghost, &g_ghost_active};
    void *bp = (__bridge void *)base, *wp = (__bridge void *)w;
    int n = 0;
    if (!g_nvpkg_cls) g_nvpkg_cls = [NvPkg class];
    if (!g_held_swap_on) g_held_mute++;
    for (int m = 0; m < SR_N; m++) {
        void *rv = nvn_hm_get(&g_rev[m], &bp);
        if (!rv) continue;
        uint32_t cnt = ((uintptr_t)rv & 1) ? 1 : ((rev_list *)rv)->n;
        uint64_t sbuf[16]; uint64_t *sers = cnt <= 16 ? sbuf : malloc(cnt * sizeof *sers); if (!sers) abort();
        if ((uintptr_t)rv & 1) sers[0] = (uint64_t)(uintptr_t)rv >> 1;
        else memcpy(sers, ((rev_list *)rv)->s, cnt * sizeof *sers);
        uint8_t kbuf[16]; uint8_t *kind = cnt <= 16 ? kbuf : malloc(cnt); if (!kind) abort();
        for (uint32_t i = 0; i < cnt; i++) {
            void *v = nvn_hm_get(ms[m], &sers[i]);
            if (v == bp) kind[i] = 1;
            else if (do_pkg && m == SR_LIVE && v && object_getClass((__bridge id)v) == g_nvpkg_cls && ((__bridge NvPkg *)v)->tex == base) kind[i] = 2;
            else kind[i] = 0;
        }
        for (uint32_t i = 0; i < cnt; i++) {
            if (!kind[i]) continue;
            if (kind[i] == 1) { hm_put_id(ms[m], &sers[i], w); if (named_out && sers[i] == check_ser) *named_out = 1; }
            rev_del_ptr_locked(m, sers[i], bp); rev_add_ptr_locked(m, sers[i], wp);
            if (m == SR_LIVE) swap_drop_views_locked(sers[i], bp);   // 它缓存的视图还是旧存储做的（见 swap_drop_views_locked）
            // 打包贴图：同一个 NvPkg 也可能挂在幽灵表 / 本次提交表里（定稿后一序号同时在活表与幽灵表），换了 tex 就要把那几张表里按旧贴图记的反向项一起挪到新贴图，
            //   否则 serial_holds(幽灵表, 新贴图) 漏判 → defer_obj_release 把还被持有的贴图提前放出驻留集（#1220 类）
            if (kind[i] == 2) { NvPkg *pk = (__bridge NvPkg *)nvn_hm_get(ms[m], &sers[i]); pk->tex = w; if (g_pkg_rebind_on) rev_pkg_rebind_locked(pk, base, w); }
            n++;
        }
        if (sers != sbuf) free(sers);
        if (kind != kbuf) free(kind);
    }
    if (!g_held_swap_on) g_held_mute--;
    for (uint32_t i = 0; i < g_alias.cap; i++) {
        if (nvn_hm_val_at(&g_alias, i) != bp) continue;
        void *old = nvn_hm_val_at(&g_alias, i); nvn_hm_val_set(&g_alias, i, (void *)CFBridgingRetain(w)); CFRelease(old); n++;
    }
    if (g_alias_set && CFSetContainsValue(g_alias_set, bp)) { CFSetRemoveValue(g_alias_set, bp); CFSetAddValue(g_alias_set, wp); }
    // 虚拟池上「GPU 写过」的记录（g_vpw，#2382）认的是那次写进去的贴图对象：存储换了（内容已拷进新存储），记录跟着换。
    //   不换：内部分辨率把共享表里那张换成放大的存储后，记录还指着旧对象，vpkg_gpu_shared 判「不是共享表里那张写的」、经页表的描述按页重读
    //   （页里没有 GPU 画的），它再被画时又把原尺寸、按页建的贴图交给共享表，开遍前再放大——每遍丢一次先前画的。
    //   010015100B514000 的场景颜色缓冲（虚拟池 1920x1080 R11G11B10F、无用途位）：匹配屏幕 1.26 倍下读即时存档后场景整片黑、界面照画（t_nvn_vpool_rscale_swap）
    for (uint32_t i = 0; i < g_vpw.cap; i++) { vpw_rec *r = nvn_hm_val_at(&g_vpw, i); if (r && r->o == bp) r->o = wp; }
    return n;
}
static uint64_t g_pkg_uploads, g_pkg_reuploads, g_pkg_miss, g_pkg_same, g_pkg_gpu_writes, g_pkg_gpu_kept, g_pkg_partial;
// pgpu (S2Arm 10-25): per host page, the dirty-page generation when the GPU last wrote the texture's bytes there (a copy or clear into it; nvn_dirty_now at encoding, which is the game's submission).
// The replay's GPU writes reach the host texture, never guest memory, so a whole re-upload from guest memory would undo them. Who wrote a page last decides: written by the CPU after the GPU
// (page generation > pgpu) is uploaded, written before it is left as the GPU made it. Pages are re-uploaded as the texel rectangles their bytes hold (tex_bytes_rects), into the same texture
// ph / nph (S2Arm 10-25): a hash of the texture's bytes in each host page of its storage, taken at the upload between the stamp and the read (pkg_upload_). A written page is not a changed texture:
// host pages are 16 KB on Apple systems and NVN resources only 4 KB aligned, so a page holds the edge of a texture and other data the CPU rewrites every frame. Mario Kart 8 Deluxe re-uploaded
// whole textures on such pages (a 2048x2048 one of 32 MB among them) about 72,000 times in a run, 2,000 of 2,000 with the same bytes (DM_NVN_DIRTYCHECK), and the phone ran at 4.4 W instead of
// 2.4 - 3.4. Before a re-upload tex_mtl_ hashes the texture's bytes in the written pages only and keeps the upload when they all match
// #674: the first upload's hashes are taken on a background queue (ph_queue), not on the submit thread. The first CPU read of a texture's storage at the host's address faults once per
//   host page: the game filled it through another mapping (an alias of the same pages, or a GPU copy), so this address has no page table entries yet. 0400486024DEC000 loading a scene
//   uploads 643 textures (332 MB, 21,900 pages) in one frame and their hashes took 124 ms there, 22,000 page faults and 83 ms of it in the kernel; the same pages hashed again took 24 ms.
//   The faults serialise in the kernel (hashing on several cores at once took longer, 150 ms), so the work is moved off the submit thread, not split.
//   ph then holds nph + 1 words: the last is the state (PH_PEND / PH_OK / PH_BAD). The background hash runs after the stamp, but possibly after the GPU already read the texture: a page
//   written in between would put the new bytes in the hash and a later check would keep the old upload. So when it is done it asks the dirty-page tracking whether any page was
//   written since the stamp, and if so the hashes are PH_BAD (the next check re-uploads the whole texture, as without hashes). Re-uploads still hash on the submit thread: a texture
//   sharing a page with data the CPU rewrites every frame (the Mario Kart case above) would otherwise often see its background hash spoiled and never get the same-bytes skip.
//   Everything that reads or frees ph waits for its hash first (ph_usable / ph_free); a pool waits for all of them before it goes (nvn_be_pool_del: the hash reads its memory)
enum { PH_OK = 0, PH_PEND = 1, PH_BAD = 2 };
static dispatch_queue_t ph_queue(void) {
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{ q = dispatch_queue_create("dm.nvn.ph", s2a_qos_queue_attr(DISPATCH_QUEUE_SERIAL, S2A_QOS_UPLOAD_HASH)); });
    return q;
}
static _Atomic uint64_t *ph_state(uint64_t *ph, uint32_t n) { return (_Atomic uint64_t *)&ph[n]; }
static int ph_usable(uint64_t *ph, uint32_t n) {   // waits for a background hash still running; 0 = no usable hashes (none taken, or spoiled by a write)
    if (!ph) return 0;
    if (atomic_load_explicit(ph_state(ph, n), memory_order_acquire) == PH_PEND) hl_dispatch_sync(ph_queue(), ^{});   // serial queue: everything queued before is done
    return atomic_load_explicit(ph_state(ph, n), memory_order_acquire) == PH_OK;
}
static void ph_free(uint64_t *ph, uint32_t n) { if (ph) { (void)ph_usable(ph, n); free(ph); } }
static uint64_t g_pfv_upgrades;
// DM_NVN_DIRTYCHECK=1 (diagnostic, compared against ground truth): fully hash the pool content on every use; changed but not detected by dirty-page tracking = a missed detection
static int dirtycheck(void) { static int v = -1; if (v < 0) v = getenv("DM_NVN_DIRTYCHECK") != NULL; return v; }
static uint64_t full_hash(const uint8_t *m, uint64_t n) { uint64_t h = 1469598103934665603ull; for (uint64_t i = 0; i < n; i++) h = (h ^ m[i]) * 1099511628211ull; return h; }
// GPUs without BC compressed formats (A15 / A16 and older, MTLDevice.supportsBCTextureCompression = NO): BC textures are created in the decompressed format and decoded at upload /
// buffer→texture copy time. Ported from MacNativeGames (MIT, games/wonder/third_party/d2r_gfx/gfx/nvn/nvn_mtl.m no_bc / bc_unpack); decoding in tex/nvn_bcdec.c (bcdec).
// Without it a BC game draws nothing on those phones, and the iOS 18 floor for direct mode means little. DM_TEST_NO_BC=1 forces the path on any machine (Mac checks)
static int no_bc(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DM_TEST_NO_BC"); v = (e && *e && strcmp(e, "0")) || ![g_dev supportsBCTextureCompression];
        if (v) MLOG("GPU without BC compressed formats%s: BC textures are created decompressed and decoded at upload", e && *e && strcmp(e, "0") ? " (test switch DM_TEST_NO_BC)" : ""); }
    return v;
}
// Textures the host stores in another format than the game's: BC on a GPU without BC (decompressed), and the formats it expands (nvn_fmt_expanded: three components into four,
//   *_UI2F / *_I2F into float, RGB10A2 signed into 16 bits; 缺口族 30). Both are deswizzled on the CPU and converted into the staging area (fmt_decode), read back never
static int fmt_unpack(uint32_t nvn_fmt, uint32_t *pf, int *bpp) { return nvn_fmt_expanded(nvn_fmt, pf, bpp) || (no_bc() && nvn_bc_unpacked(nvn_fmt, pf, bpp)); }
static int fmt_decode(uint32_t f, const uint8_t *src, size_t pitch, uint32_t w, uint32_t h, uint8_t *dst, size_t dpitch) {
    return nvn_fmt_expanded(f, NULL, NULL) ? nvn_fmt_expand(f, src, pitch, w, h, dst, dpitch) : nvn_bc_decode(f, src, pitch, w, h, dst, dpitch);
}
static void bc_note(uint32_t f, const char *where) {   // the first decode of each BC format, one line each: shows which BC formats a game really uploads on a GPU without BC
    static _Atomic uint32_t seen; uint32_t bit = f >= 0x41 && f <= 0x50 ? 1u << (f - 0x41) : 0;
    if (bit && !(atomic_fetch_or(&seen, bit) & bit)) MLOG("no BC: first texture in NVN format %#x decoded (%s)", f, where);
}
// No BC: BC1–5, BC6H and BC7 are decompressed on the GPU (A16 logs in MacNativeGames: CPU deswizzle + CPU decompression took over 300 ms in one frame). Ported from MacNativeGames (MIT, commit 84eebcd0985c,
// nvn_mtl.m k_bcd_msl / bcd_fmt / bcd_pso / up_dec): the GPU deswizzle writes the compressed blocks into the staging area; at flush the kernel bcd decodes them into the texture, one thread per block,
// through a 2D view in the decompressed format (an sRGB texture is written with its raw values through an RGBA8Unorm view). 3D textures stay on the CPU (nvn_bcdec.c).
// The kernel decodes BC1–5 in float like the hardware does, so a texel may differ from bcdec by one level; BC7 and BC6H are integer and equal bcdec (S2Arm #582; t_bcd_gpu measures all)
#include "../tex/nvn_bcd_msl.h"   // k_bcd_msl: the kernel bcd (one header shared with graphics/nvn/tests/t_bcd_gpu.m)
static int bcd_fmt(uint32_t f) {   // NVN format → the kernel's fmt; 0 = not decoded on the GPU (not BC)
    switch (f) { case 0x41: case 0x42: case 0x45: case 0x46: return 1; case 0x43: case 0x47: return 2; case 0x44: case 0x48: return 3;
                 case 0x49: return 4; case 0x4a: return 5; case 0x4b: return 6; case 0x4c: return 7; case 0x4d: case 0x4e: return 8; case 0x50: return 9; case 0x4f: return 10; default: return 0; }
}
S2A_HELPER(h_bcd, "bcd", k_bcd_msl);   // registered helper (nvn_helper.h)
static id<MTLComputePipelineState> bcd_pso(void) {
    static id<MTLComputePipelineState> ps; static int failed;
    if (!ps && !failed) { NSError *e = nil; id<MTLLibrary> lib = s2a_helper_lib(&h_bcd, g_dev, &e); id<MTLFunction> fn = lib ? [lib newFunctionWithName:@"bcd"] : nil;
        ps = fn ? [g_dev newComputePipelineStateWithFunction:fn error:&e] : nil;
        if (!ps) { failed = 1; MLOG("【红】 no BC: the GPU decompression pipeline cannot be built (%s); BC1–7 fall back to the CPU", e.localizedDescription.UTF8String); } else MLOG("no BC: BC1–7 are decompressed on the GPU"); }
    return ps;
}
// S2Arm #582: bcd_pso compiles k_bcd_msl from source (newLibraryWithSource, about 230 ms on an M4 each launch, the system shader cache does not keep it); built at first use it sat on the
//   upload of the first BC texture. On a GPU without BC mtl_init starts the build in the background (bcd_prewarm); a use waits for it (bcd_ready), so ps / failed are only written on that queue
//   and only read after the wait. With BC (or before mtl_init) nothing is started and bcd_ready is bcd_pso
static dispatch_group_t g_bcd_pre;   // the background build, NULL = not started
static void bcd_prewarm(void) { if (!no_bc() || g_bcd_pre) return; g_bcd_pre = dispatch_group_create(); dispatch_group_async(g_bcd_pre, s2a_qos_global(S2A_QOS_SHADER_PREFETCH), ^{ (void)bcd_pso(); }); }
static id<MTLComputePipelineState> bcd_ready(void) { if (g_bcd_pre) hl_group_wait(g_bcd_pre, DISPATCH_TIME_FOREVER); return bcd_pso(); }
// GPU decompression applies (the texture is made shader-writable with format views; the upload still needs pool-backed storage, otherwise it decodes on the CPU)
static int bc_gpu_dec(const tex_t *t) { uint32_t upf; int ubpp; return fmt_unpack(t->d.format, &upf, &ubpp) && t->d.target != 2 && bcd_fmt(t->d.format) && bcd_ready(); }
typedef struct { __unsafe_unretained id<MTLBuffer> src, params; size_t poff; uint32_t bw, bh; __unsafe_unretained id<MTLTexture> view, base; } up_dec;   // view / base: held by g_up_texs within the batch, the view afterwards by defer_obj_unref until the GPU finishes
static up_dec *g_up_decs; static int g_nup_decs, g_up_deccap;
#include "nvn_rscale.inc"   // S2Arm internal resolution (S2A_RES_SCALE): state, eligibility, canvas sizes
// Multisample count the GPU can make: NVN games ask for 8x (a novel game's render targets on an iPhone 13 Pro Max, #903), which Apple's A15 and earlier iPhone GPUs do not
//   support (they take 1 / 2 / 4); an unsupported count is a Metal validation assertion that aborts the process. Step down to the largest supported count not above the
//   request. Render passes, pipelines and resolves already take the count from the Metal texture (g_pass.samples), so they follow; a shader reading sample index >= the
//   new count reads an undefined sample (logged once)
static NSUInteger mtl_samples_supported(const tex_t *t) {
    NSUInteger want = t->d.samples ? t->d.samples : 1, n = want;
    while (n > 1 && ![g_dev supportsTextureSampleCount:n]) n >>= 1;
    if (n != want) RED_ONCE(187, "multisample count %lu not supported by this GPU: created with %lu samples (first case ser=%llu %u×%u)", (unsigned long)want, (unsigned long)n,
                            (unsigned long long)t->serial, t->d.width, t->d.height);
    return n;
}

#include "../../texture_extent.inc"
// 超上限缩建（nvn_rscale.inc 文件头）：GPU 写的二维 / 二维数组 / 矩形贴图边长超过设备上限时按 上限 ÷ 长边 缩建，返回这个比例（1 = 不缩建）。
//   多重采样、块压缩、深度 / 层数 / 级数也超限的不走这条（照旧红行、建不出）
static double rs_fit_tex(const tex_t *t) {
    if (t->d.target != NVN_TEXTURE_TARGET_2D && t->d.target != NVN_TEXTURE_TARGET_2D_ARRAY && t->d.target != NVN_TEXTURE_TARGET_RECTANGLE) return 1.0;
    if (t->d.samples > 1 || fmt_compressed(t->d.format) || t->d.depth > 2048 || t->d.levels > 15) return 1.0;
    return rs_fit(t->d.width, t->d.height);
}
static MTLTextureDescriptor *tex_desc_fit(const tex_t *t, int packaged, double fit);
static MTLTextureDescriptor *tex_desc(const tex_t *t, int packaged) { return tex_desc_fit(t, packaged, 1.0); }
static MTLTextureDescriptor *tex_desc_fit(const tex_t *t, int packaged, double fit) {   // fit < 1：超上限缩建，宽高按 ⌈边 × fit⌉（rs_fit_tex）
    uint32_t pf = 0; uint8_t swz[4];
    if (!nvn_fmt_to_mtl(t->d.format, &pf, swz) || !pf) { RED_ONCE(0, "texture format %#x has no Metal equivalent (first case)", t->d.format); return nil; }
    { uint32_t upf; int ubpp; if (fmt_unpack(t->d.format, &upf, &ubpp)) pf = upf; }   // stored in another format (fmt_unpack): that format (a decompressed BC is still never a render target: fmt_compressed below)
    // Metal's limits: 16384 in 2D, 2048 in 3D, 2048 array layers; beyond them Metal aborts the process on an assertion, so they are caught here with a red line
    if (rs_up(t->d.width, fit) > 16384 || rs_up(t->d.height, fit) > 16384 || t->d.depth > 2048 || t->d.levels > 15) { RED_ONCE(71, "texture size exceeds Metal limits: %u×%u×%u levels %u format %#x target %d (first case ser=%llu)", t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.format, t->d.target, (unsigned long long)t->serial); return nil; }
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.pixelFormat = (MTLPixelFormat)pf;
    tex_extent extent = tex_extent_at(t, nil, 0, 0);
    d.width = extent.physical.width; d.height = extent.physical.height; d.depth = 1; d.arrayLength = 1;
    d.mipmapLevelCount = t->d.levels ? t->d.levels : 1;
    switch (t->d.target) {
        // 1D / 1D array are created as one-row 2D / 2D array textures: translated shaders never declare texture1d (0 in all five games' libraries) and always sample them as 2D; a Metal 1D texture bound to a texture2d argument is a type mismatch with undefined reads.
        // Super Mario 3D World + Bowser's Fury's material shaders sample 64x1 R32F 1D lookup tables heavily every frame (on Maxwell a 2D sample of a 1D texture reads that one row)
        case 0: d.textureType = MTLTextureType2D; d.height = 1; break;
        case 2: d.textureType = MTLTextureType3D; d.depth = t->d.depth; break;
        case 3: d.textureType = MTLTextureType2DArray; d.arrayLength = t->d.height; d.height = 1; break;
        case 4: d.textureType = MTLTextureType2DArray; d.arrayLength = t->d.depth; break;
        case 5: d.textureType = MTLTextureType2DMultisample; d.sampleCount = mtl_samples_supported(t); d.mipmapLevelCount = 1; break;
        case 6: d.textureType = MTLTextureType2DMultisampleArray; d.sampleCount = mtl_samples_supported(t); d.arrayLength = t->d.depth; d.mipmapLevelCount = 1; break;
        // Cube textures are created as 6-layer 2D arrays and sampled through cube / cube array views made by tex_fit: Metal only allows cube array views of a 2D array base texture (not of a cube base).
        // The Legend of Zelda: Breath of the Wild has 1512 shaders that sample the environment light probes as a cube array while a single cube texture is bound (texture ID 1064 onwards): with mismatched types the reads are undefined, and every lit surface came out black
        case 8: d.textureType = MTLTextureType2DArray; d.arrayLength = 6; break;
        // Cube arrays likewise, as a 2D array of all their faces: NVN gives a cube array's depth in layer-faces (a multiple of 6), where a Metal cube array's arrayLength counts cubes.
        // Created as a cube array with arrayLength = depth, DRAGON QUEST XI S's 510-face one (85 cubes, made when its prologue movie ends) asked for 510 cubes, past Metal's 341, and Metal aborted the process
        case 9: d.textureType = MTLTextureType2DArray; d.arrayLength = t->d.depth; break;
        case 10: RED_ONCE(1, "buffer textures (TARGET_BUFFER) not implemented"); return nil;
        default: d.textureType = MTLTextureType2D; break;
    }
    if (fit != 1.0) { d.width = rs_up(d.width, fit); d.height = rs_up(d.height, fit); }   // 超上限缩建：只有二维 / 二维数组 / 矩形走到这里（rs_fit_tex）
    // Mip count clamped to what the dimensions allow, as Ryujinx TexturePool.ClampLevels (log2 of the largest edge + 1; depth only for 3D, layers never):
    //   NVN accepts a level count past the dimensions (Tomodachi Life asks 15 levels for a 128×256 render target), Metal aborts the process on it (validateWithDevice)
    { NSUInteger mx = MAX(d.width, d.textureType == MTLTextureType3D ? MAX(d.height, d.depth) : d.height), ml = 1; while (mx >>= 1) ml++;
      if (d.mipmapLevelCount > ml) d.mipmapLevelCount = ml; }
    d.storageMode = MTLStorageModePrivate;   // Render targets and assets both go in GPU private storage (lossless compression available)
    // Render-target usage on every uncompressed texture, packaged ones too: a game may draw into storage it first filled from the CPU, and adding the usage later is a whole-texture
    //   copy (tex_upgrade). Made without it, one Switch 2 session upgraded 30k-55k packaged textures, mostly R8 / R16F (#1634). On Apple GPUs the usage costs no memory
    //   (allocatedSize and heap size equal with and without it across R8 / R16 / RG8 / RGBA8 / RGBA16F, 64x64 to 1920x1080, with and without mips, M5 Max)
    d.usage = MTLTextureUsageShaderRead | (fmt_compressed(t->d.format) ? 0 : MTLTextureUsageRenderTarget)
            | (t->d.flags & NVN_TEXTURE_FLAGS_IMAGE ? MTLTextureUsageShaderWrite : 0)   // Image usage: shader-writable (compute kernels generating the 3D color lookup table, etc.
            | (bc_gpu_dec(t) ? MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView : 0)   // no BC, decoded on the GPU: the kernel bcd writes it (an sRGB one through an RGBA8Unorm view)
            | (pf == MTLPixelFormatRGB9E5Float && !packaged ? MTLTextureUsagePixelFormatView : 0)   // RGB9E5 render targets written through R32UI views (04008E001F098000 packs its HDR color itself):
            //   without the usage the view cannot be attached (rt_view_fmt falls back to the base format) and the packed words were drawn as RGB9E5 floats, the whole picture red.
            //   Given at creation, like depth-stencil below: tex_upgrade_pfv at attach time would recreate a render target in use
            | (pf == MTLPixelFormatDepth32Float_Stencil8 ? MTLTextureUsagePixelFormatView : 0);   // Depth-stencil: the stencil is read through an X32_Stencil8 view, which Metal allows only with the format-view usage
            // (Apple GPUs read it right without, but the Metal validation layer aborts the process on the first such view). Given at creation: upgrading when the view first appears recreated the depth buffer in use
    return d;
}
// In-place upgrade: when the original texture was not created with PixelFormatView (off by default, to keep Apple GPU lossless compression) but a different-format view is needed, create a new one with the original spec + PixelFormatView, copy over every slice × level, and replace the registration.
// Count: across the 4 screens character select / camp / wilderness / combat, 17473 textures needed a different-format view 0 times, so this is a fallback and does not rely on predicting which textures need it
// The same upgrade adds render-target usage for a whole-level clear (clear_tex) of a texture made without it: Monster Hunter Rise clears a 32x80 packaged one
// macOS 27 on M5 Pro omits ShaderAtomic from texture.usage even when the
// descriptor has it. Remember successful creations by object lifetime; later
// format-view upgrades must preserve the declaration too.
static NSHashTable<id<MTLTexture>> *g_atomic_images;
static pthread_mutex_t g_atomic_mu = PTHREAD_MUTEX_INITIALIZER;
static int tex_atomic_usage(id<MTLTexture> t) {
    if (t.usage & MTLTextureUsageShaderAtomic) return 1;
    hl_mutex_lock(&g_atomic_mu); int known = [g_atomic_images containsObject:t]; pthread_mutex_unlock(&g_atomic_mu);
    return known;
}
static void tex_note_atomic(id<MTLTexture> t) {
    hl_mutex_lock(&g_atomic_mu);
    if (!g_atomic_images) g_atomic_images = [NSHashTable weakObjectsHashTable];
    [g_atomic_images addObject:t];
    pthread_mutex_unlock(&g_atomic_mu);
}
// An RGBA8 texture a shader binds as an R32 integer image with atomics (S2Arm 11-05, after upstream PR #1312, MIT, "Atomic reinterpretation of RGBA8"): Metal takes the atomic
//   usage only on R32Uint / R32Sint storage, even through a format view. On the Switch the image format decides how the texel's bits are read, so the same 32 bits are the RGBA8
//   texel and the integer. A private, single-sample 2D RGBA8 texture is upgraded to R32 storage with the atomic usage, and an RGBA8 view of it takes the texture's place: sampling,
//   rendering and copies go through the view, the atomics through the R32 storage, all on the same bytes. Packaged textures (re-uploaded from guest memory) stay as they are
static int tex_rgba_atomic_alias(id<MTLTexture> base) {
    return base.pixelFormat == MTLPixelFormatRGBA8Unorm && base.textureType == MTLTextureType2D && base.sampleCount == 1 && base.storageMode == MTLStorageModePrivate
        && !base.buffer && !base.parentTexture && !base.isSparse;
}
static int pf_r32i(MTLPixelFormat pf) { return pf == MTLPixelFormatR32Uint || pf == MTLPixelFormatR32Sint; }
// An sRGB / linear view tex_mtl_ made of its twin's texture (srgb_twins), known by the mark set where it is made, not by its shape: an external texture registered as a view of the
//   other format of the pair (mtl_ext_tex) looked the same, was dropped as stale with no NVN descriptor to make it again, and the present got no texture (t_present_settings srgb-plane)
static void srgb_twin_mark(id<MTLTexture> v) { if (v) objc_setAssociatedObject(v, &g_twin_view_key, (__bridge id)kCFBooleanTrue, OBJC_ASSOCIATION_ASSIGN); }
static int srgb_twin_view(id o) { return o && objc_getAssociatedObject(o, &g_twin_view_key) != nil; }
static int stex_backed(id<MTLTexture> t);   // 放置式 / 稀疏贴图（nvn_stex.inc 胶水）
// 同一贴图反复升级诊断（D-67FG / D-6A9G / D-XJNP：同一 serial 一局升「可写」3–5 万次，每次新建 + 整张拷贝）：按 serial 记上次升级出的那张，
//   再升时判是哪条路把它丢了——序号表里还是它、调用方却拿着旧的（另一层缓存没跟上）；序号表里换成了别的贴图（重建 / 重传）；预排布贴图（NvPkg）重传换了一张。
//   第 3 次起每个 serial 记一行红（全程至多 16 个 serial），之后不再记；表 64 格按 serial 取模覆盖，只存指针值作比较，不持有对象
static struct { uint64_t ser, n; uintptr_t up; } g_tupd[64]; static pthread_mutex_t g_tupd_mu = PTHREAD_MUTEX_INITIALIZER; static int g_tupd_red;
// 序号表里这个 serial 底下那张贴图（NvPkg 取它的 tex；视图取到底图，sRGB / 线性双生视图本身就是持有者）
static uintptr_t upd_under(id h, int *pkg) {
    *pkg = [h isKindOfClass:[NvPkg class]]; id<MTLTexture> x = *pkg ? ((NvPkg *)h)->tex : (id<MTLTexture>)h;
    while (!*pkg && x.parentTexture && !srgb_twin_view(x)) x = x.parentTexture;
    return (uintptr_t)(__bridge void *)x;
}
// pre：升级前序号表里底下那张；post：升级后序号表里底下那张
static void tex_upgrade_diag(const tex_t *t, id holder, uintptr_t pre, int pkg, id<MTLTexture> asked, MTLTextureUsage add, uintptr_t post) {
    hl_mutex_lock(&g_tupd_mu);
    unsigned i = (unsigned)(t->serial % 64); uintptr_t last = g_tupd[i].ser == t->serial ? g_tupd[i].up : 0;
    if (g_tupd[i].ser != t->serial) { g_tupd[i].ser = t->serial; g_tupd[i].n = 0; }
    uint64_t n = ++g_tupd[i].n; g_tupd[i].up = post;
    int say = n == 3 && last && g_tupd_red < 16; if (say) g_tupd_red++;
    pthread_mutex_unlock(&g_tupd_mu);
    if (!say) return;
    const char *why = !holder ? "序号表里已没有这个 serial（被删 / 淘汰后重建）"
                    : pre == last ? "序号表里还是上次升级出的那张，调用方却拿着旧的（另一层缓存没跟上）"
                    : pkg ? "预排布贴图（NvPkg）重传换了一张，没带上升级过的用途"
                    : "序号表里换成了别的贴图（重建 / 别名表换了）";
    MLOG("【红】同一贴图第 %llu 次升级 ser=%llu：%s；持有者 %s，调用方给的用途 %#lx、要加 %#lx，格式 %lu %ux%u 标志 %#x（D-67FG 一类）",
         (unsigned long long)n, (unsigned long long)t->serial, why, pkg ? "NvPkg" : holder ? (((id<MTLTexture>)holder).parentTexture ? "视图" : "贴图") : "无",
         (unsigned long)asked.usage, (unsigned long)add, (unsigned long)asked.pixelFormat, t->d.width, t->d.height, t->d.flags);
}
static id<MTLTexture> tex_upgrade(const tex_t *t, id<MTLTexture> asked, MTLTextureUsage add, MTLPixelFormat view_pf) {
    id holder = tex_get(t->serial); int upd_pkg; uintptr_t upd_pre = upd_under(holder, &upd_pkg);   // 反复升级诊断（tex_upgrade_diag）
    // The serial holds an sRGB / linear view of the asked texture, or the asked texture is that view (upstream reference implementation, MIT, 92f223a7): the parent is upgraded and the
    //   view made again on it, so the pair keeps sharing its bytes
    id<MTLTexture> view = srgb_twin_view(holder) && (holder == asked || ((id<MTLTexture>)holder).parentTexture == asked) ? holder : nil;
    id<MTLTexture> base = view ? view.parentTexture : asked;
    if (base.buffer && !(add & ~MTLTextureUsagePixelFormatView)) {   // 挂缓冲的贴图保不住格式视图用途（下面 d.usage 去掉它）：升级出的新图照样缺，调用方每遍再升（D-HG3B）。换格式另建走 buf_tex_view
        RED_ONCE(219, "buffer-backed texture ser=%llu asked for a format view %lu: not upgraded (Metal keeps no format-view usage on it; a view of another format is made over the buffer instead)", (unsigned long long)t->serial, (unsigned long)view_pf);
        return asked; }
    if (stex_backed(base)) { RED_ONCE(204, "sparse-backed texture ser=%llu needs usage %#lx / a format view %lu it was not made with: not upgraded (a copy would take its whole size)", (unsigned long long)t->serial, (unsigned long)add, (unsigned long)view_pf); return asked; }
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = base.textureType; d.pixelFormat = base.pixelFormat; d.width = base.width; d.height = base.height; d.depth = base.depth;   // Keep the original format, only add the format-view usage
    d.arrayLength = base.arrayLength; d.mipmapLevelCount = base.mipmapLevelCount; d.sampleCount = base.sampleCount;
    d.storageMode = base.storageMode; d.cpuCacheMode = base.cpuCacheMode; d.hazardTrackingMode = base.hazardTrackingMode;
    d.resourceOptions = base.resourceOptions; d.usage = base.usage | add | (pf_r32i(d.pixelFormat) && tex_atomic_usage(base) ? MTLTextureUsageShaderAtomic : 0);
    if (base.buffer) d.usage &= ~MTLTextureUsagePixelFormatView;   // buffer-backed textures do not preserve PixelFormatView
    // A texture-buffer view must retain its pool storage: copying it to a new
    // texture would disconnect native atomics from the old IMGA / buffer reads.
    id<MTLTexture> upgraded = nil, root = nil;
    if ((add & MTLTextureUsageShaderAtomic) && !pf_r32i(base.pixelFormat)) {   // RGBA8 bound for integer atomics (tex_rgba_atomic_alias): R32 storage, an RGBA8 view in its place
        if (!tex_rgba_atomic_alias(base) || !pf_r32i(view_pf) || [holder isKindOfClass:[NvPkg class]]) return asked;   // the caller reports it
        d.pixelFormat = view_pf; d.usage |= MTLTextureUsagePixelFormatView;
        if ((root = [g_dev newTextureWithDescriptor:d])) {
            upgraded = [root newTextureViewWithPixelFormat:base.pixelFormat];
            if (upgraded) { tex_note_atomic(root); res_add(root); objc_setAssociatedObject(upgraded, &g_atomic_root_key, root, OBJC_ASSOCIATION_RETAIN_NONATOMIC); }
        }
    } else upgraded = base.buffer ? [base.buffer newTextureWithDescriptor:d offset:base.bufferOffset bytesPerRow:base.bufferBytesPerRow]
                                  : [g_dev newTextureWithDescriptor:d];
    if (!upgraded) { RED_ONCE(45, "texture upgrade failed ser=%llu format %lu → %lu usage %#lx", t->serial, (unsigned long)base.pixelFormat, (unsigned long)view_pf, (unsigned long)d.usage); return asked; }
    if (!root && (d.usage & MTLTextureUsageShaderAtomic)) tex_note_atomic(upgraded);
    if (!root) res_add(upgraded);
    if (base.buffer) { tbuf_set_origin(upgraded, tbuf_origin(base)); tbuf_view_upgrade(base, upgraded); }
    { NvRsInfo *ri = rs_info(base); if (ri) rs_set_info(upgraded, ri->state, ri->cw, ri->ch, ri->s); }   // S2Arm internal resolution: same size, same record (nvn_rscale.inc)
    id<MTL4ComputeCommandEncoder> b = base.buffer ? nil : blit();
    NSUInteger slices = base.textureType == MTLTextureType3D ? 1 : base.arrayLength * (base.textureType == MTLTextureTypeCube || base.textureType == MTLTextureTypeCubeArray ? 6 : 1);
    for (NSUInteger l = 0; !base.buffer && l < base.mipmapLevelCount; l++) {
        NSUInteger w = MAX(base.width >> l, 1u), h = MAX(base.height >> l, 1u), z = base.textureType == MTLTextureType3D ? MAX(base.depth >> l, 1u) : 1;
        if (base.textureType == MTLTextureType3D)
            enc_b_copy_texture(b, base, 0, l, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, z), upgraded, 0, l, MTLOriginMake(0, 0, 0));
        else for (NSUInteger s = 0; s < slices; s++)
            enc_b_copy_texture(b, base, s, l, MTLOriginMake(0, 0, 0), MTLSizeMake(w, h, 1), upgraded, s, l, MTLOriginMake(0, 0, 0));
    }
    id<MTLTexture> upgraded_view = nil;
    if ([holder isKindOfClass:[NvPkg class]]) {
        id<MTLTexture> old = ((NvPkg *)holder)->tex;
        hl_mutex_lock(&g_smu);
        ((NvPkg *)holder)->tex = upgraded;
        rev_pkg_rebind_locked(holder, old, upgraded);
        pthread_mutex_unlock(&g_smu);
        defer_obj_release(old); g_ser_gen++;
        if (((NvPkg *)holder)->view) { defer_obj_unref(((NvPkg *)holder)->view); ((NvPkg *)holder)->view = nil; ((NvPkg *)holder)->vbase = 0; } }   // a sparse texture's view of the old one: bound whole until its next upload
    else {
        // Every name of the old texture moves to the upgraded one (upstream reference implementation, MIT, PR #107, with 92f223a7): other serials over the same storage (live in g_by_serial,
        //   finalized in g_ghost / g_ghost_active) and the sharing table. Only the asking serial and the sharing table moved before: the other serials kept reading the old copy while writes
        //   went to the new one, and the old texture stayed in g_alias_set, so an sRGB / linear view of it was never seen as stale (tex_mtl_). Slots are replaced in place (no insert, no
        //   resize during the walk); the old texture is retired once the submissions that used it complete, the view caches follow g_ser_gen
        hl_mutex_lock(&g_smu);
        int named = 0;
        tex_swap_locked(base, upgraded, 0, t->serial, &named);
        g_ser_gen++;
        pthread_mutex_unlock(&g_smu);
        if (view) {
            id<MTLTexture> nv = mtl_view_sw(upgraded, view.pixelFormat, view.textureType, NSMakeRange(0, upgraded.mipmapLevelCount), NSMakeRange(0, upgraded.arrayLength), view.swizzle);
            static int nview; if (nview++ < 4) MLOG("sRGB / linear view ser=%llu made again on its upgraded parent (%d so far)", (unsigned long long)t->serial, nview);
            if (nv) { srgb_twin_mark(nv); tex_put(t->serial, nv); upgraded_view = nv; } else RED_ONCE(170, "cannot make the sRGB / linear view ser=%llu again on its upgraded parent: it keeps the old storage", (unsigned long long)t->serial);
        } else if (!named) tex_put(t->serial, upgraded);
        defer_obj_release(base);
    }
    MLOG("texture upgraded to allow %s ser=%llu base format %lu → view format %lu (upgrades=%llu)", root ? "image atomics (R32 storage, an RGBA8 view of the same bytes in its place)" : add & MTLTextureUsageRenderTarget ? "render-target use" : add & MTLTextureUsageShaderWrite ? "shader writes" : "format views", t->serial, (unsigned long)base.pixelFormat, (unsigned long)view_pf, ++g_pfv_upgrades);
    if (!root && !view && !upd_pkg && t && t->pool && !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) {
        MTLTextureUsage learn = add & (MTLTextureUsagePixelFormatView | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget);
        if (learn) {
            alias_key ak; alias_key_of(&ak, t);
            hl_mutex_lock(&g_smu);
            if (g_alias_usage.n >= 4096 && !nvn_hm_get(&g_alias_usage, &ak)) nvn_hm_clear(&g_alias_usage, NULL);
            MTLTextureUsage prev = (MTLTextureUsage)(uintptr_t)nvn_hm_get(&g_alias_usage, &ak);
            nvn_hm_put(&g_alias_usage, &ak, (void *)(uintptr_t)(prev | learn));
            pthread_mutex_unlock(&g_smu);
        }
    }
    { int pk2; uintptr_t post = upd_under(tex_get(t->serial), &pk2); tex_upgrade_diag(t, holder, upd_pre, upd_pkg, asked, add, post); }
    return upgraded_view ? upgraded_view : upgraded;
}
static id<MTLTexture> tex_upgrade_pfv(const tex_t *t, id<MTLTexture> base, MTLPixelFormat view_pf) { return tex_upgrade(t, base, MTLTextureUsagePixelFormatView, view_pf); }
// Packaged texture upload: first set read-only, then take the stamp, then read the pool memory and deswizzle into a staging buffer, and blit into a new private texture.
// Batching: uploads within one replay submission share one upload command buffer (compute encoder deswizzle + a unified blit), flushed before the replay command buffer is committed;
// the same queue executes in commit order ⇒ uploads are always finished before the first sample. Uploads outside a submission are flushed on the spot. The staging area is cut from 32 MB private blocks, held by the command buffer until completion.
static _Atomic uint64_t g_upload_ns;   // Cumulative time of deswizzle + upload encoding on the submit thread (timing instrumentation)
static _Atomic uint64_t g_upload_gpu_ns;
static id g_up_cb;   // MTL4CommandBuffer on Metal 4, MTLCommandBuffer on Metal 3
static id g_up_ce;   // its open encoder: Metal 4 compute (deswizzles, then the copies), Metal 3 copy encoder (the copies only)
// Upload slots: a batch holds one until the GPU has run it. The first UP_SLOTS_BASE are taken in turn and keep their staging block; a scene load hands over batches faster than the GPU runs them, and the
//   submit thread then slept until the oldest was done (140-240 ms in one frame). On the Mac such a batch takes a spare slot instead, as long as the bytes in flight stay within what the base slots
//   could already hold (up_slot_take): more command allocators, no more staging at once
enum { UP_SLOTS_BASE = 3, UP_SLOTS = TARGET_OS_OSX ? 8 : UP_SLOTS_BASE };
_Static_assert(UP_SLOTS <= sizeof g_up_alloc4 / sizeof *g_up_alloc4, "one command allocator per upload slot");
static _Atomic int g_up_alloc_busy[UP_SLOTS];
static uint64_t g_up_spare_n;   // batches that took a spare slot
// Waiting for upload batches to finish (g_up_pending, g_up_alloc_busy): the batches' completion handler broadcasts after it updates them, so waiters sleep until then (they used to poll every 0.2–1 ms;
// Three Houses' loader calls QueueFinish after each resource, each one waited up to a millisecond late). The 10 ms timeout is only a safety net
static pthread_mutex_t g_up_wmu = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t g_up_wcv = PTHREAD_COND_INITIALIZER;
static void up_wake(void) { hl_mutex_lock(&g_up_wmu); pthread_cond_broadcast(&g_up_wcv); pthread_mutex_unlock(&g_up_wmu); }
static void up_wait_zero(_Atomic int *v) {
    if (!atomic_load(v)) return;
    DM_BLOCK_BEGIN(); hl_mutex_lock(&g_up_wmu);
    while (atomic_load(v)) mono_cond_wait_until_k(&g_up_wcv, &g_up_wmu, mono_now_ns() + 10000000ull, S2A_HLW_GPU);
    pthread_mutex_unlock(&g_up_wmu); DM_BLOCK_END();
}
static unsigned g_up_seq;
#define UP_BLOCK_SIZE (32u * 1024u * 1024u)
// Each of the three upload slots keeps one staging block of UP_SLOT_BLOCK for good (resident, reused once that slot's previous batch has finished: up_begin waits for it). Every batch used to make a fresh
// 32 MB private block, put it in the residency set and retire it after the GPU was done: Breath of the Wild re-uploads a few CPU-written textures each frame (about 40 KB each), so that was about 1.7 blocks
// a frame, about 3 GB/s of GPU memory allocated, made resident and freed, and 2.4 residency commits a frame. A slot's block grows to fit the first texture of a batch (up to UP_BLOCK_SIZE); what does
// not fit after that continues in fresh blocks of UP_BLOCK_SIZE as before
#define UP_SLOT_BLOCK (4u * 1024u * 1024u)
static __strong id<MTLBuffer> g_up_slot_blk[UP_SLOTS]; static unsigned g_up_cur_slot;
// Deswizzle parameter cells (Metal 4 has no setBytes): 64 bytes each, cut from a 64 KB shared block. Read only by the upload batch that recorded them, so they live like that batch's staging:
//   each slot has its own block, reused once up_begin has waited for the slot's previous batch; a block filled within a batch goes to g_up_keep and is retired when the batch has run (up_flush).
//   It used to be one block for all batches, replaced when full and released by defer_obj_release, i.e. after the next replay submission: that says nothing about the upload batches still
//   reading it (Metal 4 orders neither their completion against it nor a block shared by several batches), and a released block leaves the residency set — two player reports (Mac and iPad,
//   both GPU address faults right after a run of first texture uploads) match it
static __strong id<MTLBuffer> g_up_slot_pblk[UP_SLOTS]; static id<MTLBuffer> g_up_pblock; static size_t g_up_pblock_off;
typedef struct {
    __unsafe_unretained id<MTLBuffer> src;
    size_t off, row, image;
    MTLSize size;
    __unsafe_unretained id<MTLTexture> dst;   // Strongly referenced by g_up_texs until the flush is encoded
    NSUInteger slice, level, x0, y0;   // x0 / y0: where in the level the region goes (a partial re-upload, pkg_upload_rects); 0 for a whole level
} up_blit;
static up_blit *g_up_blits; static int g_nup_blits, g_up_blitcap;
// 停帧定位（mtl_wait_state_dump）：最近几批上传交给 GPU 时排在哪一段之后、装了什么、完成没有——上传批与主回放同一条队列按序执行，一批出不来，后面的段全停
enum { UPB_N = 8 }; static struct { uint32_t seq; uint64_t after_seg, frame; int blits, decs, texs; _Atomic int done; } g_upb[UPB_N];
static uint64_t g_seg_fence_n;   // segments handed to the GPU (defined with the frame arena below)
static NSMutableArray *g_up_texs;   // Target textures in the batch: before the flush, textures may be replaced / released within the same submission
static id<MTLBuffer> g_up_block;
static size_t g_up_block_off, g_up_block_size;
static NSMutableArray *g_up_keep;
// Bytes of staging held in g_up_keep for the open batch. Kept staging is retired only after the batch's flush commits, and a batch stays open while a submission is open (uploads flush with the
// submission), so one submission that uploads a lot piled up blocks without bound: a frame replay re-uploading every texture held 2729 blocks, 116 GB, and locked ~110 GB of the 128 GB machine.
// up_begin flushes the batch once it holds UP_KEEP_CAP: between two texture uploads, where every recorded copy is complete; the upload commits before the open submission, so order is kept
// DM_NVN_UP_KEEP_MB (A/B, default 256): a smaller batch retires its staging and zero-copy sources sooner, so less is held at once, at the cost of more upload command buffers
static uint64_t up_keep_cap(void) { static uint64_t v; if (!v) { const char *e = getenv("DM_NVN_UP_KEEP_MB"); long long m = e ? atoll(e) : 256; v = (uint64_t)(m > 0 ? m : 256) << 20; if (e) MLOG("DM_NVN_UP_KEEP_MB=%lld: upload batches flush at %llu MB", m, (unsigned long long)(v >> 20)); } return v; }
#define UP_KEEP_CAP up_keep_cap()
static uint64_t g_up_keep_bytes; static uint64_t g_up_cap_flushes;
static void up_keep_add(id<MTLBuffer> b) { if (!g_up_keep) g_up_keep = [NSMutableArray array]; [g_up_keep addObject:b]; g_up_keep_bytes += b.length; }
// CPU 上传的暂存（pkg_upload_ 的 CPU 路径）。D-8QFH（0.6.1，iPad，一局 9400 帧、实占 3.8 GB 时）：这里分配返回 nil 没判空，直接进 up_keep_add，
//   NSMutableArray 收 nil 抛未捕获的 ObjC 异常闪退（日志里没有当时要的字节数）。这里能回收的是在途上传批攥着的暂存：先把本批交出去、等在途的批退役放掉暂存，再分配一次；
//   仍分配不到才停（同 up_alloc 暂存块分配失败的口径），并写清要了多少、批里攥着多少。调用前已 up_begin，本函数返回时批仍开着
#ifndef UP_CPU_STAGE_NEW   // 单测替换这一处分配（t_nvn_pkg_unreadable ⑨ 模拟第一次分配不到）
#define UP_CPU_STAGE_NEW(n) [g_dev newBufferWithLength:(n) options:MTLResourceStorageModeShared]
#endif
static uint64_t g_up_stage_retries;
static void up_begin(void);   // 下面定义
static id<MTLBuffer> up_cpu_stage(size_t n, const tex_t *t) {
    id<MTLBuffer> b = UP_CPU_STAGE_NEW(n);
    if (b) return b;
    uint64_t held = g_up_keep_bytes;
    up_flush(); rec_drain(); up_wait_zero(&g_up_pending);   // 同 q_cb：交出本批、交给编码线程、等全部上传批完成（完成回调放掉它们的暂存）
    up_begin();
    b = UP_CPU_STAGE_NEW(n); g_up_stage_retries++;
    if (b) { MLOG("【黄】CPU 上传暂存 %zu 字节第一次分配不到（本批攥着 %llu 字节）：交出在途上传批、等它们放掉暂存后重分配成功（ser=%llu %ux%u format %#x）",
                  n, (unsigned long long)held, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format); return b; }
    MDIE("CPU upload staging of %zu bytes could not be allocated even after the in-flight upload batches retired (held %llu bytes before; ser=%llu %ux%u format %#x levels %u)",
         n, (unsigned long long)held, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.levels);
}


// The upload command buffer was discarded by the system (dropped along during GPU error recovery; the first frame on entering Travincal drops one every run): the objects of this batch of textures are built and the timestamps updated, but the content was never written in,
// and if the pool memory on the game side no longer changes it will never be re-uploaded. Record this batch of target textures, and the next time any of them is fetched treat it as dirty and re-upload once.
// DM_TEST_UP_LOST=<batch index> (for testing): treat that batch of uploads as dropped, to verify the re-upload path.
static NSHashTable *g_up_lost; static os_unfair_lock g_up_lost_lk = OS_UNFAIR_LOCK_INIT; static _Atomic int g_up_lost_n; static _Atomic uint64_t g_up_lost_redo;   // Weak-reference table: if a texture in the record is never fetched again and is released normally, this table does not keep it alive
static int up_lost_has(id tex) {   // 只看不取（即时存档 nvn_snap.inc 用：这张的显卡内容已经没了、等着下次取用重传，不存）
    if (!tex || !atomic_load_explicit(&g_up_lost_n, memory_order_relaxed)) return 0; hl_unfair_lock(&g_up_lost_lk); int hit = [g_up_lost containsObject:tex]; os_unfair_lock_unlock(&g_up_lost_lk); return hit;
}
static int up_lost_take(id tex) {   // This texture's upload was dropped: take it out of the record and return 1
    if (!tex) return 0; hl_unfair_lock(&g_up_lost_lk); int hit = [g_up_lost containsObject:tex]; if (hit) { [g_up_lost removeObject:tex]; atomic_store(&g_up_lost_n, (int)g_up_lost.allObjects.count); atomic_fetch_add(&g_up_lost_redo, 1); } os_unfair_lock_unlock(&g_up_lost_lk); return hit;
}
static void up_diag(void);
// Staging block pool: a batch that outgrows its slot block takes fresh UP_BLOCK_SIZE private blocks (up_alloc), and the upload's completion used to retire them. On entering a scene that
//   uploads ~0.9 GB of textures in one frame, that was ~1.2 GB of staging made, made resident (residency commit: 418 ms of the 755 ms frame, with the textures and the zero-copy sources)
//   and freed again. Retired blocks of UP_BLOCK_SIZE now stay resident in a pool (up to DM_NVN_UP_POOL_MB, default 512 on the Mac, 128 on iOS; 0 = off, as before) for the next ones;
//   a pool unused for 5 s is released (up_pool_trim, at each submission's start), so idle play holds no extra memory.
//   Memory headroom (mem_avail): a block is not kept while the headroom to the system's memory limit is under its size + mem_margin(), and the pool is released at once when the
//   headroom falls under mem_margin(). Only iOS has that limit; the Mac reads unknown and is not limited
// Headroom to the system's memory limit. iOS: os_proc_available_memory, which reads 0 when the process is not an app or is over its limit; 0 is taken as no headroom (what it
//   guards then falls back to how it was before: upload on first use, no pool). The Mac has no such limit: 0 = unknown, callers do not limit. DM_NVN_AVAIL_MB stands in a reading
//   (tests, or checking the log lines on the Mac); g_mem_avail_fake: -2 not read yet, -1 none, else bytes
static _Atomic int64_t g_mem_avail_fake = -2;
static int mem_avail(uint64_t *out) {   // 1 = *out is the headroom; 0 = unknown here
    int64_t f = atomic_load_explicit(&g_mem_avail_fake, memory_order_relaxed);
    if (f == -2) { const char *e = getenv("DM_NVN_AVAIL_MB"); int64_t v = e && *e ? (int64_t)atoll(e) : -1; v = v < 0 ? -1 : v << 20; int64_t x = -2; atomic_compare_exchange_strong(&g_mem_avail_fake, &x, v); f = atomic_load(&g_mem_avail_fake); }
    if (f >= 0) { *out = (uint64_t)f; return 1; }
#if TARGET_OS_IPHONE
    *out = os_proc_available_memory();
    if (!*out) { static _Atomic int once; if (!atomic_exchange(&once, 1)) MLOG("memory headroom: os_proc_available_memory reads 0 (not an app, or over the memory limit): uploads ahead and the upload staging pool hold off while it does; textures upload on first use as before"); }
    return 1;
#else
    return 0;
#endif
}
static uint64_t mem_margin(void) { static int64_t v = -1; if (v < 0) { const char *e = getenv("DM_NVN_MEM_MARGIN_MB"); int64_t m = e && *e ? (int64_t)atoll(e) : 1024; v = (m < 0 ? 0 : m) << 20; } return (uint64_t)v; }   // DM_NVN_MEM_MARGIN_MB, default 1024
static _Atomic uint64_t g_up_pool_skip_b;   // staging bytes not kept in the pool for memory headroom (tp_take's 10 s line takes it)
static _Atomic uint64_t g_ma_inf_priv, g_ma_inf_src, g_ma_pk_pool, g_ma_pk_priv, g_ma_pk_src;   // memory ledger (ma_take): in flight now, peaks since the last frame
static void ma_peak(_Atomic uint64_t *pk, uint64_t v) { uint64_t o = atomic_load_explicit(pk, memory_order_relaxed); while (v > o && !atomic_compare_exchange_weak_explicit(pk, &o, v, memory_order_relaxed, memory_order_relaxed)) {} }
static NSMutableArray *g_up_pool; static uint64_t g_up_pool_bytes, g_up_pool_used_ns, g_up_pool_hits, g_up_pool_puts; static os_unfair_lock g_up_pool_lk = OS_UNFAIR_LOCK_INIT;
#if TARGET_OS_IPHONE
#define UP_POOL_MB_DEF 128   // a phone's process has a hard memory limit; a guess, to be set from device runs
#else
#define UP_POOL_MB_DEF 512
#endif
static uint64_t up_pool_cap(void) { static int64_t v = -1; if (v < 0) { const char *e = getenv("DM_NVN_UP_POOL_MB"); v = (e ? atoll(e) : UP_POOL_MB_DEF) << 20; if (v < 0) v = 0; } return (uint64_t)v; }
static int up_pool_put(id<MTLBuffer> b) {   // completion thread: 1 = kept (still resident)
    if (!up_pool_cap() || b.length != UP_BLOCK_SIZE || b.storageMode != MTLStorageModePrivate) return 0;
    uint64_t av; if (mem_avail(&av) && av < b.length + mem_margin()) { atomic_fetch_add_explicit(&g_up_pool_skip_b, b.length, memory_order_relaxed); return 0; }   // low headroom: not kept (released as before)
    hl_unfair_lock(&g_up_pool_lk); int ok = g_up_pool_bytes + b.length <= up_pool_cap();
    if (ok) { if (!g_up_pool) g_up_pool = [NSMutableArray array]; [g_up_pool addObject:b]; g_up_pool_bytes += b.length; g_up_pool_puts++; ma_peak(&g_ma_pk_pool, g_up_pool_bytes); }
    os_unfair_lock_unlock(&g_up_pool_lk); return ok;
}
static id<MTLBuffer> up_pool_get(void) {   // submit thread: a resident idle block, or nil
    id<MTLBuffer> b = nil; hl_unfair_lock(&g_up_pool_lk);
    if (g_up_pool.count) { b = g_up_pool.lastObject; [g_up_pool removeLastObject]; g_up_pool_bytes -= b.length; g_up_pool_hits++; }
    g_up_pool_used_ns = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); os_unfair_lock_unlock(&g_up_pool_lk); return b;
}
static void up_pool_trim_(int force);
static void up_pool_trim(void) { up_pool_trim_(0); }
static void up_pool_trim_(int force) {   // submit thread (nvn_be_sub_begin): release the pool after 5 s unused, or at once when the memory headroom is under mem_margin(); force = 暂存块建不出时立即全放（up_block_new）
    if (!g_up_pool_bytes) return;
    uint64_t av = 0; int low = force || (mem_avail(&av) && av < mem_margin());
    NSArray *drop = nil; hl_unfair_lock(&g_up_pool_lk);
    if (g_up_pool.count && (low || clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - g_up_pool_used_ns > 5000000000ull)) { drop = [g_up_pool copy]; [g_up_pool removeAllObjects]; g_up_pool_bytes = 0; }
    os_unfair_lock_unlock(&g_up_pool_lk);
    if (drop) { if (low) MLOG("upload staging pool: %lu blocks released for memory headroom (%llu MB < margin %llu MB; %llu taken from the pool, %llu returned so far)", (unsigned long)drop.count, (unsigned long long)(av >> 20), (unsigned long long)(mem_margin() >> 20), (unsigned long long)g_up_pool_hits, (unsigned long long)g_up_pool_puts);
        else MLOG("upload staging pool: %lu idle blocks released (%llu taken from the pool, %llu returned so far)", (unsigned long)drop.count, (unsigned long long)g_up_pool_hits, (unsigned long long)g_up_pool_puts);
        @autoreleasepool { for (id b in drop) res_remove((id<MTLResource>)b); } res_commit(); }
}
static void up_flush(void) {
    up_owner_check("up_flush");
    if (!g_up_cb) return;
    uint64_t stl0 = stl_now(); atomic_fetch_add_explicit(&g_stl_flush_tex, 1, memory_order_relaxed);
    if (g_up_ce) {
        m4_end(g_up_ce); g_up_ce = nil;
    }
    if (g_nup_decs) {   // no BC, GPU decompression (up_dec): after the deswizzles that wrote the blocks; the decoded textures take no copy, so this runs before the copies' encoder
        id e = [g_up_cb computeCommandEncoder]; g_up_ce = e;
        if (g_m3) m3_wait(e, 0, 0); else { enc_full_barrier_begin(e); [e setArgumentTable:g_up_ct]; }
        [e setComputePipelineState:bcd_ready()];
        for (int i = 0; i < g_nup_decs; i++) { up_dec *x = &g_up_decs[i];
            if (g_m3) { [(id<MTLComputeCommandEncoder>)e setBuffer:x->src offset:0 atIndex:0]; [(id<MTLComputeCommandEncoder>)e setBuffer:x->params offset:x->poff atIndex:1]; [(id<MTLComputeCommandEncoder>)e setTexture:x->view atIndex:0]; }
            else { [g_up_ct setAddress:x->src.gpuAddress atIndex:0]; [g_up_ct setAddress:x->params.gpuAddress + x->poff atIndex:1]; [(id<MTL4ArgumentTable>)g_up_ct setTexture:x->view.gpuResourceID atIndex:0]; }
            [e dispatchThreadgroups:MTLSizeMake((x->bw + 7) / 8, (x->bh + 7) / 8, 1) threadsPerThreadgroup:MTLSizeMake(8, 8, 1)]; }
        m4_end(e); g_up_ce = nil;   // Metal 3: m4_end updates the fence the copies' encoder waits on
    }
    id b = g_nup_blits ? g_up_ce = g_m3 ? [g_up_cb blitCommandEncoder] : [g_up_cb computeCommandEncoder] : nil;
    if (b) { if (g_m3) [b waitForFence:g_fence3]; else enc_full_barrier_begin(b); }   // Metal 3: the fence stands in for the queue barrier
    for (int i = 0; b && i < g_nup_blits; i++) {
        up_blit *x = &g_up_blits[i];
        enc_b_copy_buffer_texture(b, x->src, x->off, x->row, x->image, x->size, x->dst, x->slice, x->level, MTLOriginMake(x->x0, x->y0, 0));
    }
    if (b) { m4_end(b); g_up_ce = nil; }   // Metal 3: m4_end updates the fence
    id cb = g_up_cb;
    unsigned slot = g_up_cur_slot;
    NSMutableArray *dsts = [NSMutableArray arrayWithCapacity:(NSUInteger)g_nup_blits]; for (int i = 0; i < g_nup_blits; i++) if (g_up_blits[i].dst) [dsts addObject:g_up_blits[i].dst];
    for (int i = 0; i < g_nup_decs; i++) if (g_up_decs[i].base) [dsts addObject:g_up_decs[i].base];   // a dropped batch re-uploads its GPU-decoded textures too
    static int lost_at = -2; static uint64_t batch_n; if (lost_at == -2) { const char *e = getenv("DM_TEST_UP_LOST"); lost_at = e ? atoi(e) : -1; } int fake_lost = dsts.count && lost_at > 0 && (int)++batch_n == lost_at;
    // This batch's staging is read only by this upload command buffer: retire it when the upload completes. defer_obj_release waits for the next replay submission's fence, which an
    // open submission does not reach until it ends, so batches flushed at UP_KEEP_CAP inside one submission still kept every block (a frame replay grew past 37 GB)
    NSMutableArray *kept = g_up_keep.count ? [g_up_keep mutableCopy] : [NSMutableArray array];
    if (g_up_block && g_up_block != g_up_slot_blk[slot]) [kept addObject:g_up_block];   // the slot's own block stays (UP_SLOT_BLOCK)
    if (g_up_pblock && g_up_pblock != g_up_slot_pblk[slot]) [kept addObject:g_up_pblock];   // likewise the parameter block (the slot's own stays)
    uint64_t ma_priv = 0, ma_src = 0; for (id<MTLBuffer> k in kept) { if (k.storageMode == MTLStorageModePrivate) ma_priv += k.length; else ma_src += k.length; }   // memory ledger (ma_take)
    ma_peak(&g_ma_pk_priv, atomic_fetch_add(&g_ma_inf_priv, ma_priv) + ma_priv); ma_peak(&g_ma_pk_src, atomic_fetch_add(&g_ma_inf_src, ma_src) + ma_src);
    id o = fb_new();
    atomic_fetch_add(&g_up_pending, 1);
    unsigned ubi = (unsigned)(g_up_seq % UPB_N); g_upb[ubi].seq = g_up_seq; g_upb[ubi].after_seg = g_seg_fence_n; g_upb[ubi].frame = atomic_load(&g_cur_frame);
    g_upb[ubi].blits = g_nup_blits; g_upb[ubi].decs = g_nup_decs; g_upb[ubi].texs = (int)g_up_texs.count; atomic_store(&g_upb[ubi].done, 0);
    { uint32_t useq = g_up_seq;
    fb_add(o, ^(id<MTL4CommitFeedback> f) {
        if (g_upb[useq % UPB_N].seq == useq) atomic_store(&g_upb[useq % UPB_N].done, 1);
        if (f.error && !mtl_gpu_halted()) MLOG("【红】 upload command buffer execution error: %s", f.error.description.UTF8String);
        if (f.error) mtl_gpu_cb_error(f.error, "upload", 0);
        if (f.error || fake_lost) {
            hl_unfair_lock(&g_up_lost_lk); if (!g_up_lost) g_up_lost = [NSHashTable weakObjectsHashTable]; for (id d in dsts) [g_up_lost addObject:d]; int n = (int)g_up_lost.allObjects.count; atomic_store(&g_up_lost_n, n); os_unfair_lock_unlock(&g_up_lost_lk);
            hl_mutex_lock(&g_smu); g_ser_gen++; pthread_mutex_unlock(&g_smu);   // Make the view cache of every texture ID take the slow path once (on a cache hit tex_mtl is not passed through and this record is not seen)
            MLOG("%supload command buffer dropped: the %lu textures of this batch are marked unwritten and re-uploaded on next use (%d awaiting re-upload)", fake_lost ? "DM_TEST_UP_LOST: " : "", (unsigned long)dsts.count, n);
        }
        double d = f.GPUEndTime - f.GPUStartTime;
        if (d > 0) atomic_fetch_add(&g_upload_gpu_ns, (uint64_t)(d * 1e9));
        @autoreleasepool { for (id k in kept) if (!up_pool_put(k)) res_remove((id<MTLResource>)k); [kept removeAllObjects]; }
        atomic_fetch_sub(&g_ma_inf_priv, ma_priv); atomic_fetch_sub(&g_ma_inf_src, ma_src);
        atomic_store(&g_up_alloc_busy[slot], 0);
        atomic_fetch_sub(&g_up_pending, 1);
        up_wake();
    }); }
    res_commit();
    if (g_m3) rec_commit_m3(cb, o, nil, 0, 0);
    else { cb_end(cb, nil); rec_commit_upload(cb, o); xq2_up_committed(); }
    g_up_cb = nil; g_up_block = nil; g_up_block_off = g_up_block_size = 0;   // the block and the kept staging are retired by the upload's completion above
    g_up_pblock = nil; g_up_pblock_off = 0;   // the next batch starts on its slot's parameter block
    [g_up_keep removeAllObjects]; g_up_keep_bytes = 0;
    up_diag();
    g_nup_blits = 0; g_nup_decs = 0;
    [g_up_texs removeAllObjects];
    stl_add(STL_FLUSH, stl0);
}

// The slot of the batch being opened: its turn among the base slots, or a spare one while that is still on the GPU. A spare slot keeps no staging block of its own (up_alloc)
static unsigned up_slot_take(void) {
    static unsigned turn; unsigned slot = turn % UP_SLOTS_BASE;
    if (atomic_load(&g_up_alloc_busy[slot]) && atomic_load(&g_ma_inf_priv) + atomic_load(&g_ma_inf_src) < (UP_SLOTS_BASE - 1) * UP_KEEP_CAP)
        for (unsigned i = UP_SLOTS_BASE; i < UP_SLOTS; i++) if (!atomic_load(&g_up_alloc_busy[i])) {
            if (!g_m3 && !g_up_alloc4[i]) { NSError *e = nil; if (!(g_up_alloc4[i] = m4_alloc_new([NSString stringWithFormat:@"nvn-mtl upload allocator %u", i], &e))) break; }   // refused: wait for the base slot
            g_up_spare_n++; return i; }
    turn++; return slot;
}
static void up_begin(void) {
    up_owner_check("up_begin");
    if (g_up_cb && g_up_keep_bytes < UP_KEEP_CAP) return;
    if (g_up_cb) { up_flush(); g_up_cap_flushes++; }
    unsigned slot = up_slot_take(); g_up_seq++;
    // With deferred encoding (nvn_rec.h, on by default on iPhone) the batch that last used this slot may still be a commit record in this thread's open block: the GPU has not seen it,
    // so waiting for it to finish never ends. Hand everything recorded to the encode thread first, as every other wait for the GPU does. Textures deswizzled on the CPU (a sparse
    // virtual pool's, read through its page table) are one batch each, so four in a row within one submission got here: Monster Hunter Rise stopped at frame 721 for 45 s
    if (atomic_load(&g_up_alloc_busy[slot])) { uint64_t stl0 = stl_now(); rec_drain(); up_wait_zero(&g_up_alloc_busy[slot]); stl_add(STL_WAIT, stl0); }
    atomic_store(&g_up_alloc_busy[slot], 1); g_up_cur_slot = slot;
    if (g_m3) {   // no allocator; the copies get a blit encoder at flush, so this batch's GPU deswizzles need their own compute encoder opened here
        g_up_cb = m3_cb();
        if (g_nvn_deswz_gpu) { id e3 = [g_up_cb computeCommandEncoder]; m3_wait(e3, 0, 0); g_up_ce = e3; }
    }
    else {
        [g_up_alloc4[slot] reset];
        g_up_cb = [g_dev newCommandBuffer];
        [g_up_cb beginCommandBufferWithAllocator:g_up_alloc4[slot]];
        g_up_ce = [g_up_cb computeCommandEncoder];
        enc_full_barrier_begin(g_up_ce);
        enc_c_table(g_up_ce, g_up_ct);
    }
    if (!g_up_texs) g_up_texs = [NSMutableArray array];
    if (!g_up_keep) g_up_keep = [NSMutableArray array];
}

// Diagnostic readout (low frequency; printed only when the block switch count changed and ≥ 1 second since the last line, at most 200 lines per game): how many times an upload batch ran out of staging block and switched blocks midway; GPU allocated, residency set object count, deferred-release queue length.
// If the old block is not retired on a switch it stays in the residency set and can never be freed, and "GPU allocated" climbs one block at a time with the switch count
static uint64_t g_up_blocks_new, g_up_swaps, g_up_swap_bytes; static NSHashTable *g_up_old;   // g_up_old: old blocks switched out (weak references); the diagnostic line counts how many are still alive
static void up_diag(void) {
    // Print a line when the block switch count changes; then one more line 5 seconds later (that batch's commit is long done and deferred retirement drained, so "GPU allocated" is the settled number)
    static uint64_t said_swaps = ~0ull, last_ns; static int lines, follow; uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    int chg = g_up_swaps != said_swaps, fol = follow && now - last_ns >= 5000000000ull; if ((!chg && !fol) || lines >= 200) return;
    if (chg && last_ns && now - last_ns < 1000000000ull) return; last_ns = now; said_swaps = g_up_swaps; lines++; follow = chg;
    // Own pool: allObjects returns the old blocks (and every resident object) autoreleased, and the submit thread's pool drains only when the submission ends, so a line printed inside one long
    // submission (a frame replay) kept every block alive at that moment until the end
    @autoreleasepool {
    unsigned long alive = 0, inres = 0; uint64_t abytes = 0; NSArray *olds = g_up_old.allObjects;
    hl_mutex_lock(&g_res_mu); unsigned long nres = (unsigned long)g_res_objects.allObjects.count; for (id<MTLBuffer> o in olds) { alive++; abytes += o.length; inres += [g_res_objects containsObject:o]; } pthread_mutex_unlock(&g_res_mu);
    hl_mutex_lock(&g_deferred_mu); unsigned long ndef = (unsigned long)g_deferred.count; pthread_mutex_unlock(&g_deferred_mu);
    MLOG("upload staging blocks%s: %llu created in total, swapped within a batch %llu times (%llu MB of old blocks swapped out), batches flushed early at the 256 MB staging cap %llu; swapped-out blocks still alive now %lu, %llu MB, still in the residency set %lu; GPU allocated %llu MB, residency set %lu objects, deferred-release queue %lu", fol && !chg ? " (settled)" : "",
         (unsigned long long)g_up_blocks_new, (unsigned long long)g_up_swaps, (unsigned long long)(g_up_swap_bytes >> 20), (unsigned long long)g_up_cap_flushes, alive, (unsigned long long)(abytes >> 20), inres, (unsigned long long)(g_dev.currentAllocatedSize >> 20), nres, ndef);
    }
}
// D-BFH9（12-03，iPad 8 GB 档 + 2 倍内部分辨率，开场 Metal 已分配 4.8 GB、低区空洞最大一块剩 75–330 MB）/ D-5Q49（12-09，同档 35 分钟长局低区耗尽）：
//   去混排上传的暂存块、参数块 newBuffer 返回 nil，原先直接 MDIE（abort），玩家丢进度。这里在不碰当前批的前提下腾地方再试
//   （当前批的源缓冲已进保留表，交批会在拷贝编码前放掉它，见 pkg_upload_ 调用处的注释）：
//   ① 上传块池里闲着的块全放 ② 等之前已提交的上传批完成（放掉它们的暂存）、放掉到期的延迟释放 ③ 原尺寸再试 ④ 只按本次要的字节试。
//   仍建不出 → 返回 nil，调用方本张改走 CPU 上传（up_cpu_stage 另有交批重试），不在这里 abort。
//   这是根因（长局低区在涨）修好之前的安全阀：每次触发打一行【黄】带建不出那一刻的低区快照，随诊断包上传，根因线索不被它吞掉
#ifndef UP_BUF_NEW   // 单测替换这一处分配（t_nvn_up_block_retry 模拟连续几次建不出）
#define UP_BUF_NEW(n, opt) [g_dev newBufferWithLength:(n) options:(opt)]
#endif
static uint64_t g_up_block_retry_ok, g_up_block_fail;
static void up_room_line(char *o, size_t cap) {   // 低区快照（runtime/src/lowva.c 同一本账，经 dlsym 取，同 alias_orph 那处；单测 / 回放没有就只报显存）+ 显存已分配
    const s2a_lowva_api *(*get)(void) = (const s2a_lowva_api *(*)(void))dlsym(RTLD_DEFAULT, "s2a_lowva"); const s2a_lowva_api *lv = get ? get() : NULL;
    int k = 0;
    if (lv && lv->size >= sizeof(s2a_lowva_api) && lv->version == S2A_LOWVA_VERSION) {
        uint64_t t = 0, b = 0, r = 0, u = 0, tr = 0; lv->snapshot(&t, &b, &r, &u, &tr);
        k = snprintf(o, cap, "低区空洞合计 %llu MB、最大一块 %llu MB、保留量 %llu MB、拦不到的（Metal 内部 / malloc / 运行时）%llu MB、账面 %llu MB；",
                     (unsigned long long)(t >> 20), (unsigned long long)(b >> 20), (unsigned long long)(r >> 20), (unsigned long long)(u >> 20), (unsigned long long)(tr >> 20));
        if (k < 0 || (size_t)k >= cap) k = 0;
    }
    snprintf(o + k, cap - (size_t)k, "显存已分配 %llu MB", (unsigned long long)(g_dev.currentAllocatedSize >> 20));
}
// 低区耗尽后每张贴图都会走到这里：前 8 次逐次打，之后只在第 2 的幂次打（行里带累计次数），日志不被刷满
static int up_buf_log_due(uint64_t n) { return n <= 8 || !(n & (n - 1)); }
static id<MTLBuffer> up_buf_new(const char *what, size_t sz, size_t need, MTLResourceOptions opt) {
    id<MTLBuffer> b = UP_BUF_NEW(sz, opt);
    if (b) return b;
    char room[320]; up_room_line(room, sizeof room);   // 建不出那一刻的账（腾之前）
    up_pool_trim_(1); up_wait_zero(&g_up_pending); defer_drain();
    b = UP_BUF_NEW(sz, opt);
    if (!b && need < sz) b = UP_BUF_NEW(need, opt);
    if (b) { g_up_block_retry_ok++;
        if (up_buf_log_due(g_up_block_retry_ok)) MLOG("【黄】%s %#zx 第一次建不出：放掉闲置块、等在途上传批完成后%s建成（%#zx；累计 %llu 次）｜建不出时：%s", what, sz,
             b.length < sz ? "按本次所需" : "原尺寸", (size_t)b.length, (unsigned long long)g_up_block_retry_ok, room);
        return b; }
    g_up_block_fail++;
    if (up_buf_log_due(g_up_block_fail)) MLOG("【黄】%s建不出（要 %#zx、本次需 %#zx；放掉闲置块、等在途批完成后仍不行；累计 %llu 次）：这张贴图改走 CPU 上传｜建不出时：%s",
         what, sz, need, (unsigned long long)g_up_block_fail, room);
    return nil;
}
static id<MTLBuffer> up_block_new(size_t sz, size_t need) { return up_buf_new("上传暂存块", sz, need, MTLResourceStorageModePrivate); }
static id<MTLBuffer> up_alloc(size_t n, size_t *off) {
    size_t need = (n + 255u) & ~((size_t)255u);
    if (!g_up_block && need <= UP_BLOCK_SIZE && g_up_cur_slot < UP_SLOTS_BASE) {   // a spare slot keeps none: its blocks come from the pool and go back with the batch. First allocation of the batch: the slot's own block, grown to the next power of two that holds it (a movie frame re-uploaded every frame, 8 MB)
        __strong id<MTLBuffer> *sb = &g_up_slot_blk[g_up_cur_slot];
        size_t want = UP_SLOT_BLOCK; while (want < need) want <<= 1;
        if (*sb && (*sb).length < want) { defer_obj_release(*sb); *sb = nil; }   // the slot's previous batch has finished (up_begin waited for it)
        if (!*sb) { *sb = up_block_new(want, need); if (!*sb) return nil; res_add(*sb); g_up_blocks_new++; }
        g_up_block = *sb; g_up_block_size = (*sb).length; g_up_block_off = 0;
    }
    if (!g_up_block || g_up_block_off + need > g_up_block_size) {
        // Block switch: the old block is still referenced by copy / decompress commands already recorded in this batch and cannot be freed on the spot; hand it to g_up_keep, to be retired later with the other staging after the flush commits (removed from the residency set on retire).
        // Previously g_up_block was simply replaced with the new block here: nobody retired the old block, yet it stayed in the residency set, so each extra block switch in an upload batch leaked one block (usually 32 MB) of GPU memory.
        // The old block and the "current block" retired at flush are two objects, so nothing is retired twice
        g_up_blocks_new++; if (g_up_block) { g_up_swaps++; g_up_swap_bytes += g_up_block_size; if (!g_up_old) g_up_old = [NSHashTable weakObjectsHashTable]; [g_up_old addObject:g_up_block]; static int leak = -1; if (leak < 0) leak = getenv("DM_TEST_UP_LEAK") != NULL;   // test switch DM_TEST_UP_LEAK=1: do not retire the old block, as before the fix (for comparison, to measure the leak)
            if (!leak && g_up_block != g_up_slot_blk[g_up_cur_slot]) up_keep_add(g_up_block); }   // the slot's block is not retired: it stays for the slot's later batches
        g_up_block_size = n > UP_BLOCK_SIZE ? need : UP_BLOCK_SIZE;
        g_up_block = g_up_block_size == UP_BLOCK_SIZE ? up_pool_get() : nil;   // a pooled block is resident already
        if (!g_up_block) { g_up_block = up_block_new(g_up_block_size, need);
            if (!g_up_block) { g_up_block_size = 0; return nil; }   // 本批之后再要暂存，从「首块」那支重来
            g_up_block_size = g_up_block.length; res_add(g_up_block); }
        g_up_block_off = 0;
    }
    *off = g_up_block_off;
    g_up_block_off += need;
    return g_up_block;
}

static id<MTLBuffer> up_pblock_new(void) {   // 建不出返回 nil（up_buf_new 已打黄），调用方本张改走 CPU
    id<MTLBuffer> b = up_buf_new("去混排参数块", 64 << 10, 64 << 10, MTLResourceStorageModeShared);
    if (b) res_add(b);
    return b;
}
static id<MTLBuffer> up_param_alloc(size_t *off) {   // inside an open upload batch (up_begin); see g_up_slot_pblk
    if (!g_up_pblock) {
        __strong id<MTLBuffer> *sb = &g_up_slot_pblk[g_up_cur_slot];
        if (!*sb && !(*sb = up_pblock_new())) return nil;
        g_up_pblock = *sb; g_up_pblock_off = 0;
    }
    if (g_up_pblock_off + 64 > g_up_pblock.length) {
        id<MTLBuffer> nb = up_pblock_new();   // 先建新的：建不出时旧块原样留作当前块（本批已切出的格子还在用），下次照样从这里判满再建，不会回到槽块偏移 0 覆盖本批参数
        if (!nb) return nil;
        if (g_up_pblock != g_up_slot_pblk[g_up_cur_slot]) up_keep_add(g_up_pblock);   // cells of this batch only: retired when the batch has run
        g_up_pblock = nb; g_up_pblock_off = 0;
    }
    *off = g_up_pblock_off; g_up_pblock_off += 64;
    return g_up_pblock;
}
static void up_blit_add_at(id<MTLBuffer> src, size_t off, size_t row, size_t image, MTLSize size,
                           id<MTLTexture> dst, NSUInteger slice, NSUInteger level, NSUInteger x0, NSUInteger y0) {
    if (g_nup_blits == g_up_blitcap) {
        size_t c = g_up_blitcap ? g_up_blitcap * 2 : 256;
        if (!GROW(g_up_blits, c * sizeof *g_up_blits, "texture upload list")) return;   // dropped: this upload is not made (the texture keeps its old content)
        g_up_blitcap = c;
    }
    g_up_blits[g_nup_blits++] = (up_blit){src, off, row, image, size, dst, slice, level, x0, y0};
}
static void up_blit_add(id<MTLBuffer> src, size_t off, size_t row, size_t image, MTLSize size, id<MTLTexture> dst, NSUInteger slice, NSUInteger level) {
    up_blit_add_at(src, off, row, image, size, dst, slice, level, 0, 0);
}

// 32 bytes (4 words) at a time (the page check runs on every written page: per written 16 KB page at upload / check, per marked 512 B GOB — docs/排查/帧率低与耗电高.md §6 第 3 条):
//   four independent multiply-xorshift chains (the four words of each 32 bytes, different seeds and mix constants), folded at the end. The old single
//   chain was one multiply-xorshift per word end to end (~7 cycles of dependency per 8 bytes); four interleaved chains overlap them. Same detection
//   strength, every chain full 64-bit: each chain step is injective on any single word delta (xor with the word injective, multiply by an odd constant
//   bijective mod 2^64, and x ^ (x >> 32) injective — its low 32 bits come through unchanged), so any changed 8-byte word always changes its chain's
//   hash and the final XOR fold keeps that visible; two changed words cancel only if every chain they land in cancels — a same-chain pair at 2^-64 as
//   the old chain, a cross-chain pair needs both (2^-128). The tail below 4 words runs on one chain (a change there moves that chain, the others stay).
//   Values are only compared within a run (marked vs re-read), never persisted — the seeds are free to differ
static inline __attribute__((always_inline)) uint64_t span_hash_core(const uint8_t *m, size_t n) {
    uint64_t a = 0x9e3779b97f4a7c15ull ^ n, b = 0xbf58476d1ce4e5b9ull ^ n, c = 0x94d049bb133111ebull ^ n, d = 0x2545f4914f6cdd1dull ^ n, w; size_t i = 0;
    // 按 4 组交错展开，保持原有逐字运算。给固定长度 GOB 单独生成一次循环，通用入口仍接收任意长度。
#pragma clang loop unroll_count(4)
    for (; i + 32 <= n; i += 32) {
        memcpy(&w, m + i, 8); a = (a ^ w) * 0xff51afd7ed558ccdull; a ^= a >> 32;
        memcpy(&w, m + i + 8, 8); b = (b ^ w) * 0x2545f4914f6cdd1dull; b ^= b >> 32;
        memcpy(&w, m + i + 16, 8); c = (c ^ w) * 0x94d049bb133111ebull; c ^= c >> 32;
        memcpy(&w, m + i + 24, 8); d = (d ^ w) * 0x9e3779b97f4a7c15ull; d ^= d >> 32;
    }
    for (; i + 8 <= n; i += 8) { memcpy(&w, m + i, 8); a = (a ^ w) * 0xff51afd7ed558ccdull; a ^= a >> 32; }
    for (; i < n; i++) a = (a ^ m[i]) * 0x100000001b3ull;
    return a ^ b ^ c ^ d;
}
static uint64_t span_hash(const uint8_t *m, size_t n) { return span_hash_core(m, n); }
static uint64_t gob_bytes_hash(const uint8_t *h) { return span_hash_core(h, 512); }
// Guest storage bytes as the host can read them (P1-160): a texture's storage address is the guest's (pool->mem + off), and in a far-alias pool (runtime/src/far.c) that address is
//   unmapped — reading it directly faults once per load into the far-fault emulation, or stops the game where an access cannot be emulated. Read the shadow instead (s2a_far_g2h, the
//   one address map). Valid for a span inside one host page (a GOB, a page_span piece): the shadow's 2 MiB blocks are page-aligned. Outside the far region the guest address is the host's
//   A page under a landing trap (nvn_dirty_lw_*, #2560) is not readable at the guest address: its bytes are read through the other mapping of the same pages, the trap stays
static const uint8_t *host_rd(const uint8_t *g) { const uint8_t *h = s2a_far_g2h((uint64_t)(uintptr_t)g); if (h) return h; h = nvn_dirty_lw_host(g); return h ? h : g; }
// 宿主能读的存储字节数 tex_rd_size：nvn_obj.h（读 / 写游戏内存里贴图存储的统一长度入口）
// [p, p + n) 从起点算起连续可读的字节数（vm_region_64 逐段问：遇到空洞或不可读的段就停）。#b5a081：不在池里的贴图存储尾巴可能没映射
static uint64_t mem_readable(const void *p, uint64_t n) {
    vm_address_t a = (vm_address_t)(uintptr_t)p, e = a + n, cur = a;   // vm_region_64（iOS SDK 的 mach_vm.h 不可用）
    while (cur < e) {
        vm_address_t ra = cur; vm_size_t rs = 0; vm_region_basic_info_data_64_t bi; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj = MACH_PORT_NULL;
        if (vm_region_64(mach_task_self(), &ra, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &cnt, &obj) != KERN_SUCCESS) break;
        if (obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
        if (ra > cur || !(bi.protection & VM_PROT_READ)) {   // 空洞 / 不可读
            uintptr_t le = ra > cur ? 0 : nvn_dirty_lw_end((uintptr_t)cur); if (!le) break;   // 我们自己设的落回陷阱：内容在，经 host_rd 读
            cur = MIN(ra + rs, (vm_address_t)le); continue; }
        cur = ra + rs;
    }
    return (cur > e ? e : cur) - a;
}
// 宿主 CPU 读客体贴图存储前一律按「当前权限可读」判（诊断#f83b30 / #a4a895 / #b5a081 一族）：游戏只映射用到的那段，其余是 PROT_NONE 的预留块；
//   页被写过、之后又被改成不可访问时，mincore 仍报「在内存里」——拿驻留当可读，tp_fp_u / gob_hash_w 照读，SIGBUS。驻留只用来判「没碰过 = 0」，可读与否只看这里
static int span_readable(const void *p, size_t n) { return !n || mem_readable(p, n) >= n; }
typedef struct {
    uintptr_t first, end;
#if NVN_MTL_IN_TEST
    size_t queries;
#endif
} ph_window;
// 同一轮提交线程对受跟踪存储的逐页核对。一次只查接下来最多 16 页的
// 连续可读前缀，遇到空洞或不可读页即止。远端别名只问本页，不跨影子块。
// 不跨贴图、保护操作和提交留用。后台读取仍用 vm_read_overwrite。
static int ph_readable(ph_window *w, const uint8_t *p, size_t n, size_t remaining) {
    if (!n) return 1;
    uintptr_t a = (uintptr_t)p;
    if (a >= w->first && a < w->end && n <= w->end - a) return 1;
#if NVN_MTL_IN_TEST
    w->queries++;
#endif
    size_t m = MIN(remaining, 16 * nvn_dirty_page_size());
    w->first = a;
    w->end = a + mem_readable(p, m);
    return w->end >= a && n <= w->end - a;
}
// [p, p + n 页) 逐页能不能读（按权限，vm_region 一次走完）：不可读的页在 v[i] 清零（调用方把 0 当「不读、按 0」）
static void pages_mask_readable(uintptr_t p, uint64_t n, uintptr_t pg, unsigned char *v) {
    vm_address_t cur = p, e = p + n * pg;
    while (cur < e) {
        vm_address_t ra = cur; vm_size_t rs = 0; vm_region_basic_info_data_64_t bi; mach_msg_type_number_t cnt = VM_REGION_BASIC_INFO_COUNT_64; mach_port_t obj = MACH_PORT_NULL;
        int ok = vm_region_64(mach_task_self(), &ra, &rs, VM_REGION_BASIC_INFO_64, (vm_region_info_t)&bi, &cnt, &obj) == KERN_SUCCESS;
        if (ok && obj != MACH_PORT_NULL) mach_port_deallocate(mach_task_self(), obj);
        vm_address_t hole_end = !ok || ra >= e ? e : ra;   // [cur, hole_end) 没映射
        for (vm_address_t q = cur; q < hole_end; q += pg) v[(q - p) / pg] = 0;
        if (!ok || ra >= e) break;
        if (!(bi.protection & VM_PROT_READ)) for (vm_address_t q = MAX(ra, p); q < MIN(ra + rs, e); q += pg) v[(q - p) / pg] = 0;
        cur = ra + rs;
    }
}
// 宿主 CPU 整段读贴图存储的唯一入口（pkg 上传、初始内容掩码、局部重传、ReadTexels、诊断转储都走它）：整段可读 → 直接用 t->mem；
//   否则拷可读的前缀、其余按 0（同稀疏池的未映射页），*part 交调用方 free，记一次红。#b5a081 / #a4a895 / #f83b30 都是某一处整段读没先问
// 逐页安全拷（vm_read_overwrite：读不了只回错、不会触发缺页信号）：读不了的页按 0，返回读到的字节数
static uint64_t safe_copy(uint8_t *dst, const uint8_t *src, uint64_t n) {
    uintptr_t pg = (uintptr_t)getpagesize(); uint64_t got = 0;
    for (uint64_t o = 0; o < n;) {
        uintptr_t a = (uintptr_t)src + o; size_t m = (size_t)MIN((uint64_t)(((a & ~(pg - 1)) + pg) - a), n - o); vm_size_t r = 0;
        if (vm_read_overwrite(mach_task_self(), (vm_address_t)host_rd((const uint8_t *)a), m, (vm_address_t)(dst + o), &r) == KERN_SUCCESS && r == m) got += m; else memset(dst + o, 0, m);
        o += m;
    }
    return got;
}
// 宿主 CPU 整段读贴图存储的唯一入口（pkg 上传、初始内容掩码、局部重传、ReadTexels、诊断转储都走它）：
//   存储在已登记内存池里且按权限整段可读 → 直接用 t->mem；否则（不在池里的 CPU 回退路，或有不可读的页）→ 逐页安全拷进副本，读不了的按 0，*part 交调用方 free，记一次红。
//   诊断#f83b30 / 常驻冒烟一台测试设备上稳定复现（v0.4.3，move ← pkg_upload）：不在池里的存储按权限判「可读」、读的时候照样 SIGBUS（背后的存储已不在），所以这条路不靠判、一律安全拷。
//   副本多给 64 字节：去混排按 16 字节宽读，末尾不越出分配
static const uint8_t *tex_src(const tex_t *t, uint64_t n, uint8_t **part) {
    *part = NULL;
    void *mb; uint64_t mo;
    if (nvn_dirty_lw_hit(t->mem, n)) {   // 有一部分页在落回陷阱下（同页的别的贴图还没落回）：给一份拷贝，不放开陷阱
        if (!(*part = calloc(1, n + 64))) MDIE("texture copy of %llu bytes failed", (unsigned long long)n);
        safe_copy(*part, t->mem, n); return *part; }
    if (mem_readable(t->mem, n) >= n && nvn_be_addr((uint64_t)(uintptr_t)t->mem, n, &mb, &mo)) return t->mem;
    if (!(*part = calloc(1, n + 64))) MDIE("texture copy of %llu bytes failed", (unsigned long long)n);
    uint64_t rd = safe_copy(*part, t->mem, n);
    // 地址四件（#8f2901：崩点 / 读不到的字节都落在某页最后一个字节，疑存储地址差 1）：存储地址、池基址、池大小、偏移，定是哪一项算错
    if (rd < n) RED_ONCE(193, "texture ser=%llu %ux%u format %#x not readable from a memory pool buffer: only %llu of its %llu storage bytes are mapped; the rest is read as 0 "
             "(storage %p = pool %p + offset %#llx, pool size %#llx, pool flags %#x)", (unsigned long long)t->serial,
             t->d.width, t->d.height, t->d.format, (unsigned long long)rd, (unsigned long long)n,
             (void *)t->mem, t->pool ? (void *)t->pool->mem : NULL, (unsigned long long)t->off, t->pool ? (unsigned long long)t->pool->size : 0ull, t->pool ? t->pool->flags : 0u);
    return *part;
}
static void page_span(const tex_t *t, size_t k, const uint8_t **lo, size_t *n) {   // the texture's bytes in host page k of its storage (pages counted from the one holding t->mem)
    uintptr_t pg = nvn_dirty_page_size(), a = (uintptr_t)t->mem, e = a + tex_rd_size(t), p0 = a & ~(pg - 1);
    uintptr_t b = MAX(a, p0 + k * pg), c = MIN(e, p0 + (k + 1) * pg); *lo = (const uint8_t *)b; *n = c > b ? c - b : 0;
}
static uint32_t page_count(const tex_t *t) { uintptr_t pg = nvn_dirty_page_size(), a = (uintptr_t)t->mem; uint64_t n = tex_rd_size(t); return n ? (uint32_t)(((a + n - 1) & ~(pg - 1)) - (a & ~(pg - 1))) / (uint32_t)pg + 1 : 0; }
// 存储 [mem, mem + size) 逐宿主页哈希进 h[0..n)（后台首次上传哈希用，#956）：size 由调用方给（tex_rd_size，已截到池尾），这里不再看池
// 后台线程上读（#b5a081，v0.4.0 回归：Mac 3 / 6 局 SIGBUS）：客体页此刻可能不可访问（GPU 改过没回写、等缺页处理代读的页），游戏线程上
//   读会进缺页处理代读，ph_queue 的 GCD 线程没有代读用的别名槽、缺页处理接不住，进程直接崩（0.3.10 在提交线程上哈希，没有这条路）。
//   所以逐页用 vm_read_overwrite 读进暂存页再算（读不了回错，不碰缺页）：返回 0 = 有页读不了，调用方按「这段时间被写过」作废这份哈希（PH_BAD）
static int ph_hash_pages(const uint8_t *mem, uint64_t size, uint32_t n, uint64_t *h) {
    tex_t pt = {0}; pt.mem = (uint8_t *)mem; pt.L.size = size;   // page_span reads only these two (no pool: tex_rd_size returns size as given)
    static uint8_t page[1 << 14]; if (nvn_dirty_page_size() > sizeof page) return 0;   // 只在 ph_queue（串行）上调：一份暂存页够
    for (uint32_t k = 0; k < n; k++) {
        const uint8_t *lo; size_t m; page_span(&pt, k, &lo, &m);
        vm_size_t got = 0;
        if (m && (vm_read_overwrite(mach_task_self(), (vm_address_t)host_rd(lo), m, (vm_address_t)page, &got) != KERN_SUCCESS || got != m)) return 0;
        h[k] = span_hash(page, m);
    }
    return 1;
}
int nvn_be_test_ph_hash(const void *mem, uint64_t size, uint32_t n, uint64_t *h) { return ph_hash_pages(mem, size, n, h); }   // 单测：t_nvn_ph_hash
uint64_t nvn_be_test_mem_readable(const void *p, uint64_t n) { return mem_readable(p, n); }   // 单测：t_nvn_ph_hash
int s2a_guest_fd(void);
enum { LK_PLAIN, LK_COMPR, LK_IMAGE, LK_LINEAR, LK_SPARSE, LK_NOMEM };   // tp_kind
static os_unfair_lock g_tp_lk = OS_UNFAIR_LOCK_INIT;   // the upload-ahead state the game's threads (registration), the submit thread and the present thread (tp_take) share
static int tp_kind(const tex_t *t) {
    if (!t->mem || !t->pool) return LK_NOMEM;
    if (nvn_sparse_pool(t->pool)) return LK_SPARSE;
    if (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) return LK_LINEAR;
    if (t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) return LK_IMAGE;
    if (t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) return LK_COMPR;
    return LK_PLAIN;
}
// Fingerprint of a texture's content, independent of where it lies: the first and the last TP_FP_SPAN bytes of its storage (all of it if smaller), copied page piece by page piece
//   into a buffer and hashed there. A page the game never touched is taken as the zeros it holds, not read (mincore; reading it would make a zero page part of the footprint, see
//   mem_any_touched). The first version hashed the texture's bytes in its first and last host page, whose length follows the address's offset in the page: the same content gave another
//   value in another run, and a run's first-use list matched almost nothing of the last one's. *untouched (may be NULL): set when a piece was not read
#define TP_FP_SPAN 4096u
static uint64_t tp_fp_u(const tex_t *t, int *untouched) {
    if (untouched) *untouched = 0;
    if (!t->mem || !t->pool || nvn_sparse_pool(t->pool)) return 0;
    uint64_t len = tex_rd_size(t); if (!len) return 0;
    uintptr_t pg = (uintptr_t)getpagesize(); int file = s2a_guest_fd() >= 0; uint8_t buf[2 * TP_FP_SPAN]; size_t o = 0;
    uint64_t span = MIN((uint64_t)TP_FP_SPAN, len), st[2] = {0, len - span};
    for (int r = 0; r < (len > span ? 2 : 1); r++)
        for (uint64_t a = st[r], e = st[r] + span; a < e;) {
            const uint8_t *g = t->mem + a; uintptr_t pe = ((uintptr_t)g & ~(pg - 1)) + pg; size_t m = (size_t)MIN((uint64_t)(pe - (uintptr_t)g), e - a);
            const uint8_t *hp = host_rd(g); unsigned char v = 0;
            if (!file && !mincore((void *)((uintptr_t)hp & ~(pg - 1)), 1, (char *)&v) && !(v & (MINCORE_INCORE | MINCORE_PAGED_OUT))) { memset(buf + o, 0, m); if (untouched) *untouched = 1; }
            else if (safe_copy(buf + o, g, m) < m && untouched) *untouched = 1;   // 诊断#f83b30：驻留不等于可读、权限可读也不等于读得到（背后存储可能已不在）——安全拷，读不了按 0
            o += m; a += m;
        }
    return span_hash(buf, o) ^ len;
}
static uint64_t tp_fp(const tex_t *t) { return tp_fp_u(t, NULL); }
// Upload ahead of use from this device's first-use list (tex_pre.tsv beside pso_user.tsv; DM_TEX_PRE=0: record only, upload nothing ahead).
//   A scene switch makes its textures in one frame: on entering a menu, ~900 MB first uploaded at once (540-800 ms), from storage the game wrote ~30 s before, which the system
//   had compressed by then; the hashes and the residency commit wait for those pages. The content is the same from run to run, so:
//   Record: a frame whose first-use demand (first uploads, and first uses of textures uploaded ahead) reaches TP_BIG is kept, each texture as its description and size (the key) and the
//   fingerprint of its first and last 4 KB (tp_fp); the list is written whenever one is kept, merged with the last run's (an entry this run did not see again is kept for TP_AGE_RUNS runs).
//   Candidates: a texture registered with a listed key (tp_reg). Each frame some are fingerprinted (TP_POLL); one whose fingerprint equals a listed entry's on two looks is ready, and the
//   entry's count goes down (several textures with the same key and content pair up by count).
//   Upload: at the end of a submission (nvn_be_sub_commit), on the submit thread, through tex_mtl itself, so the texture is made, protected, hashed and stamped as at its real first use;
//   a later CPU write re-uploads it as usual, and a texture needed before it is ready is uploaded then, as before. At most TP_MS / TP_MB per frame, none while the frame is long against the
//   recent ones, while this frame already uploaded TP_SYNC_MB on its own, or while the system compressed more than TP_CMP pages since the last frame.
//   A used one gives its entry and its bytes back: the scene's next load finds them again (the list names each texture once, see tp_keep).
//   Wrong guesses cost memory only: what is uploaded ahead and not used yet is capped at the list's total, and once TP_AGE has passed for TP_JUDGE MB uploaded ahead, under 60% of it used stops it (logged)
typedef struct { uint32_t fmt, w, h, dep, lv, tgt, fl, pad; uint64_t bytes, fp; } tp_kf;   // key + fingerprint (hash key: zero padding)
typedef struct { tp_kf k; int age; } tp_ent;
typedef struct { tex_t t; uint64_t ser, last; int seen; } tp_cand;
typedef struct { uint64_t ser, ns, bytes; int hit, judged; } tp_up;
#if TARGET_OS_OSX
#define TP_BIG (32ull << 20)   // a smaller scene change also uploads from storage the system has compressed since. Not lower: steady play has 100-190 frames of 16-32 MB a run, which are not scene changes
#define TP_AGE_RUNS 8          // a scene not visited for a few runs keeps its entries
#else
#define TP_BIG (64ull << 20)
#define TP_AGE_RUNS 3
#endif
#define TP_POLL 48
#define TP_MS 3.0
#define TP_MB (32ull << 20)
#define TP_SYNC_MB (16ull << 20)
#define TP_CMP 2048
#define TP_AGE 120000000000ull
#define TP_JUDGE (256ull << 20)
static int g_tp_loaded, g_tp_on, g_tp_stopped; static int g_tp_active;   // g_tp_active: inside an upload ahead (submit thread)
static nvn_hmap g_tp_want = {.klen = sizeof(tp_kf)}, g_tp_keys = {.klen = sizeof(tp_kf)};   // listed key+fingerprint → count left; listed key (fp 0) → 1
static tp_ent *g_tp_prev; static uint32_t g_tp_nprev; static uint64_t g_tp_cap, g_tp_done_b;   // last run's list; what is uploaded ahead and not used yet may not exceed its bytes
static tp_cand *g_tp_c; static uint32_t g_tp_nc, g_tp_ccap, g_tp_cur;   // candidates (under g_tp_lk)
static tex_t *g_tp_r; static uint32_t g_tp_nr, g_tp_rcap;   // ready (submit thread)
static uint64_t g_tp_jb, g_tp_jh;   // judged bytes uploaded ahead (TP_AGE ago or more), of them used
static tp_up *g_tp_u; static uint32_t g_tp_nu, g_tp_ucap, g_tp_judged; static nvn_hmap g_tp_uix = {.klen = 8};   // uploaded ahead: ser → index + 1 (submit thread)
static tp_kf *g_tp_fr, *g_tp_run; static uint32_t g_tp_nfr, g_tp_frcap, g_tp_nrun, g_tp_runcap; static uint64_t g_tp_fr_b;   // this frame's demand; this run's kept frames (g_tp_lk)
static uint64_t g_tp_rej, g_tp_polls, g_tp_miss, g_tp_zero;   // candidates refused at the cap; looks; looks whose fingerprint is not listed (of them, with an untouched piece)
static int g_tp_mem_held; static uint64_t g_tp_w_mem_n, g_tp_w_mem_b;   // held for memory headroom (submit thread); 10 s window: frames held, bytes then waiting (g_tp_lk)
static uint64_t g_tp_f_b, g_tp_f_n, g_tp_f_ns, g_tp_f_dcmp, g_tp_f_hit, g_tp_w_b, g_tp_w_hit, g_tp_sync_b;   // per frame (tp_take) / 10 s window: bytes uploaded ahead, count, time, system decompressions, hits; this frame's own first uploads
static id<MTLTexture> tex_mtl(const tex_t *ct);
static NSString *pso_user_path(void);
static NSString *tp_path(void) { NSString *p = pso_user_path(); return p ? [[p stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"tex_pre.tsv"] : nil; }
static void tp_key(const tex_t *t, tp_kf *k, uint64_t fp) { memset(k, 0, sizeof *k); k->fmt = t->d.format; k->w = t->d.width; k->h = t->d.height; k->dep = t->d.depth; k->lv = t->d.levels; k->tgt = t->d.target; k->fl = t->d.flags; k->bytes = tex_rd_size(t); k->fp = fp; }
static void tp_load(void) {   // g_tp_lk held (first registration)
    g_tp_loaded = 1; NSString *p = tp_path(); if (!p) return;
    FILE *f = fopen(p.fileSystemRepresentation, "r"); if (!f) { MLOG("[texpre] no first-use list yet (%s): this run records one", p.UTF8String); return; }
    char ln[256]; uint64_t tot = 0;
    if (!fgets(ln, sizeof ln, f) || strncmp(ln, "# tex_pre v2", 12)) { fclose(f); MLOG("[texpre] first-use list %s is of an older version (its fingerprints depend on addresses): ignored, this run records a new one", p.UTF8String); return; }
    while (fgets(ln, sizeof ln, f)) {
        tp_ent e; memset(&e, 0, sizeof e); unsigned long long by, fp;
        if (ln[0] == '#' || sscanf(ln, "%x %u %u %u %u %u %x %llu %llx %d", &e.k.fmt, &e.k.w, &e.k.h, &e.k.dep, &e.k.lv, &e.k.tgt, &e.k.fl, &by, &fp, &e.age) != 10) continue;
        e.k.bytes = by; e.k.fp = fp;
        if (g_tp_nprev % 1024 == 0) { tp_ent *q = realloc(g_tp_prev, (g_tp_nprev + 1024) * sizeof *q); if (!q) break; g_tp_prev = q; }
        g_tp_prev[g_tp_nprev++] = e; tot += by;
        nvn_hm_put(&g_tp_want, &e.k, (void *)((uintptr_t)nvn_hm_get(&g_tp_want, &e.k) + 1));
        tp_kf k = e.k; k.fp = 0; nvn_hm_put(&g_tp_keys, &k, (void *)1);
    }
    fclose(f); g_tp_cap = tot;
    const char *e = getenv("DM_TEX_PRE"); g_tp_on = g_tp_nprev && !(e && !strcmp(e, "0"));
    MLOG("[texpre] first-use list %s: %u textures, %.0f MB%s", p.UTF8String, g_tp_nprev, tot / 1048576.0, g_tp_on ? ", uploading ahead" : g_tp_nprev ? " (DM_TEX_PRE=0: record only)" : "");
}
static void tp_save(void) {   // g_tp_lk held: this run's kept entries + the last run's whose key and content this run did not keep (age + 1, up to TP_AGE_RUNS), written to a temporary file and renamed in the background
    NSString *p = tp_path(); if (!p) return;
    nvn_hmap seen = {.klen = sizeof(tp_kf)};
    size_t cap = (size_t)(g_tp_nrun + g_tp_nprev) * 96 + 64; char *buf = malloc(cap); if (!buf) return; size_t o = 0;
    o += snprintf(buf + o, cap - o, "# tex_pre v2: format w h depth levels target flags bytes fingerprint age\n");
    for (uint32_t i = 0; i < g_tp_nrun; i++) { const tp_kf *k = &g_tp_run[i]; nvn_hm_put(&seen, k, (void *)1);
        o += snprintf(buf + o, cap - o, "%x %u %u %u %u %u %x %llu %016llx 0\n", k->fmt, k->w, k->h, k->dep, k->lv, k->tgt, k->fl, (unsigned long long)k->bytes, (unsigned long long)k->fp); }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g_tp_nprev; i++) { const tp_ent *e = &g_tp_prev[i]; if (nvn_hm_get(&seen, &e->k)) continue;
        if (e->age + 1 >= TP_AGE_RUNS) continue; kept++;
        o += snprintf(buf + o, cap - o, "%x %u %u %u %u %u %x %llu %016llx %d\n", e->k.fmt, e->k.w, e->k.h, e->k.dep, e->k.lv, e->k.tgt, e->k.fl, (unsigned long long)e->k.bytes, (unsigned long long)e->k.fp, e->age + 1); }
    nvn_hm_clear(&seen, NULL); free(seen.slots);
    NSData *d = [NSData dataWithBytesNoCopy:buf length:o freeWhenDone:YES]; uint32_t nrun = g_tp_nrun;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ NSString *tmp = [p stringByAppendingString:@".tmp"];
        if ([d writeToFile:tmp atomically:NO] && !rename(tmp.fileSystemRepresentation, p.fileSystemRepresentation)) MLOG("[texpre] first-use list written: %u from this run, %u kept from earlier runs", nrun, kept); });
}
static void tp_cand_add(const tex_t *t) {   // g_tp_lk held (tp_reg)
    if (!g_tp_loaded) tp_load();
    if (!g_tp_on || g_tp_stopped) return;
    tp_kf k; tp_key(t, &k, 0); if (!nvn_hm_get(&g_tp_keys, &k)) return;
    if (g_tp_nc == g_tp_ccap) { uint32_t lim = 4 * g_tp_nprev + 256, c = g_tp_ccap ? MIN(g_tp_ccap * 2, lim) : 256; if (c <= g_tp_ccap) { g_tp_rej++; return; }
        tp_cand *q = realloc(g_tp_c, c * sizeof *q); if (!q) { g_tp_rej++; return; } g_tp_c = q; g_tp_ccap = c; }
    tp_cand *c = &g_tp_c[g_tp_nc++]; memset(c, 0, sizeof *c); c->t = *t; c->ser = t->serial;
}
static int tp_storage_ok(const tex_t *t) {   // the texture's pool is still a pool and still registered (the object copy holds pointers into game memory)
    if (!t->pool || !span_readable(t->pool, sizeof *t->pool) || t->pool->magic != MAGIC('P', 'O', 'O', 'L') || !t->mem) return 0;   // a candidate is a copy that outlives its registration: after a snapshot restore the pool object's page may be gone (D-Q5HQ)
    hl_mutex_lock(&g_mu); int i = pool_known((uint64_t)(uintptr_t)t->mem, tex_rd_size(t)); pthread_mutex_unlock(&g_mu); return i;
}
static void tp_demand(const tex_t *t, uint64_t fp) {   // submit thread: a first use (first upload, or the first use of one uploaded ahead), for the first-use list
    int kind = tp_kind(t); if (kind == LK_SPARSE || kind == LK_NOMEM) return;
    tp_kf k; tp_key(t, &k, fp);
    hl_unfair_lock(&g_tp_lk);
    if (g_tp_nfr == g_tp_frcap) { uint32_t c = g_tp_frcap ? g_tp_frcap * 2 : 1024; tp_kf *q = realloc(g_tp_fr, c * sizeof *q); if (q) { g_tp_fr = q; g_tp_frcap = c; } }
    if (g_tp_nfr < g_tp_frcap) g_tp_fr[g_tp_nfr++] = k; g_tp_fr_b += k.bytes;
    os_unfair_lock_unlock(&g_tp_lk);
}
static void tp_hit(const tex_t *t, NvPkg *pk);
// The run keeps of one key and content as many entries as the frame that needed the most of them at once. Each frame's were added to the list before: a scene that makes its textures again
//   and again listed the same 23 textures five times in 250 frames, and the list's total, which bounds what is uploaded ahead, grew with it
static nvn_hmap g_tp_runq = {.klen = sizeof(tp_kf)};   // kept key+fingerprint → entries in g_tp_run (g_tp_lk)
static uint32_t tp_keep(void) {   // g_tp_lk held: this frame's demand into g_tp_run; how many were new
    nvn_hmap fq = {.klen = sizeof(tp_kf)}; uint32_t add = 0;
    if (g_tp_nrun + g_tp_nfr > g_tp_runcap) { uint32_t c = g_tp_runcap ? g_tp_runcap : 4096; while (c < g_tp_nrun + g_tp_nfr) c *= 2; tp_kf *q = realloc(g_tp_run, c * sizeof *q); if (!q) return 0; g_tp_run = q; g_tp_runcap = c; }
    for (uint32_t i = 0; i < g_tp_nfr; i++) { const tp_kf *k = &g_tp_fr[i]; uintptr_t n = (uintptr_t)nvn_hm_get(&fq, k) + 1; nvn_hm_put(&fq, k, (void *)n);
        if (n > (uintptr_t)nvn_hm_get(&g_tp_runq, k)) { nvn_hm_put(&g_tp_runq, k, (void *)n); g_tp_run[g_tp_nrun++] = *k; add++; } }
    nvn_hm_clear(&fq, NULL); free(fq.slots); return add;
}
static void tp_frame_end(void) {   // g_tp_lk held (tp_take): keep this frame's demand if it was large
    if (g_tp_fr_b >= TP_BIG && g_tp_nfr) {
        uint32_t add = tp_keep();
        if (add) { MLOG("[texpre] frame %llu: first-use demand %.0f MB in %u textures, %u of them new to the list for the next run", (unsigned long long)atomic_load(&g_cur_frame), g_tp_fr_b / 1048576.0, g_tp_nfr, add); tp_save(); }
    }
    g_tp_nfr = 0; g_tp_fr_b = 0;
}
static void tp_tick(void) {   // submit thread, end of a submission (nvn_be_sub_commit): once a frame
    if (!g_tp_on || g_tp_stopped) return;
    static uint64_t lastf = ~0ull, last_ns, last_cmp; static double ema = 33.3; uint64_t f = atomic_load(&g_cur_frame);
    if (f == lastf) return; lastf = f;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); double dt = last_ns ? (now - last_ns) / 1e6 : 0; last_ns = now;
    int longf = dt > 20.0 && dt > 1.4 * ema; if (dt > 0) ema += ((dt < 3 * ema ? dt : 3 * ema) - ema) / 16;
    vm_statistics64_data_t hs; mach_msg_type_number_t hc = HOST_VM_INFO64_COUNT; uint64_t cmp = 0, dcmp0 = 0;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&hs, &hc) == KERN_SUCCESS) { cmp = last_cmp ? hs.compressions - last_cmp : 0; last_cmp = hs.compressions; dcmp0 = hs.decompressions; }
    hl_unfair_lock(&g_tp_lk); uint64_t sync = g_tp_sync_b; g_tp_sync_b = 0; os_unfair_lock_unlock(&g_tp_lk);
    // judge what was uploaded ahead TP_AGE ago
    for (; g_tp_judged < g_tp_nu && now - g_tp_u[g_tp_judged].ns > TP_AGE; g_tp_judged++) { tp_up *u = &g_tp_u[g_tp_judged]; u->judged = 1; g_tp_jb += u->bytes; if (u->hit) g_tp_jh += u->bytes; }
    { uint64_t ob = g_tp_jb, oh = g_tp_jh;
      if (ob >= TP_JUDGE && oh * 10 < ob * 6) { g_tp_stopped = 1; MLOG("[texpre] stopped: of %.0f MB uploaded ahead over %.0f s ago, %.0f MB (%.0f%%) was used; nothing more is uploaded ahead this run", ob / 1048576.0, TP_AGE / 1e9, oh / 1048576.0, 100.0 * oh / ob); return; } }
    // look at some candidates
    hl_unfair_lock(&g_tp_lk);
    for (int n = 0; n < TP_POLL && g_tp_nc; n++) {
        if (g_tp_cur >= g_tp_nc) g_tp_cur = 0;
        tp_cand *c = &g_tp_c[g_tp_cur]; int drop = 0, ready = 0;
        if (!nvn_be_tex_is_live(c->ser) || tex_get(c->ser) || !tp_storage_ok(&c->t)) drop = 1;   // finalized, already made (used before ready), or its pool went
        else { int ut; uint64_t fp = tp_fp_u(&c->t, &ut); tp_kf k; tp_key(&c->t, &k, fp); uintptr_t left = (uintptr_t)nvn_hm_get(&g_tp_want, &k); g_tp_polls++; if (!left) { g_tp_miss++; g_tp_zero += ut; }
            if (left && c->seen && fp == c->last) { ready = 1; nvn_hm_put(&g_tp_want, &k, (void *)(left - 1)); if (left == 1) nvn_hm_del(&g_tp_want, &k); }
            c->seen = left != 0; c->last = fp; }
        if (ready) { if (g_tp_nr == g_tp_rcap) { uint32_t cp = g_tp_rcap ? g_tp_rcap * 2 : 256; tex_t *q = realloc(g_tp_r, cp * sizeof *q); if (q) { g_tp_r = q; g_tp_rcap = cp; } } if (g_tp_nr < g_tp_rcap) g_tp_r[g_tp_nr++] = c->t; }
        if (drop || ready) g_tp_c[g_tp_cur] = g_tp_c[--g_tp_nc]; else g_tp_cur++;
    }
    os_unfair_lock_unlock(&g_tp_lk);
    if (!g_tp_nr || longf || sync >= TP_SYNC_MB || cmp > TP_CMP) return;
    // upload some of the ready ones, oldest first. Memory headroom (mem_avail, read once a frame and counted down by what is made): a texture that would leave less than
    //   mem_margin() stops this frame's uploads and stays ready for a later frame; a texture needed before then uploads on first use as before. Not a wrong guess: the judging is untouched.
    //   Its size is tex_rd_size, an estimate of what the texture takes
    uint64_t avail = 0, mrg = mem_margin(); int lim = mem_avail(&avail);
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), b = 0; uint32_t i = 0, made = 0;
    for (; i < g_tp_nr && b < TP_MB && (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6 < TP_MS && g_tp_done_b < g_tp_cap; i++) {
        tex_t *t = &g_tp_r[i];
        if (!nvn_be_tex_is_live(t->serial) || tex_get(t->serial) || !tp_storage_ok(t)) continue;
        uint64_t need = tex_rd_size(t);
        if (lim && avail < need + mrg) {   // held: i stays on this one, so it and the rest stay ready
            uint64_t wb = 0; for (uint32_t k = i; k < g_tp_nr; k++) wb += tex_rd_size(&g_tp_r[k]);
            if (!g_tp_mem_held) MLOG("[texpre] uploads ahead held for memory headroom: %llu MB < %.1f MB + margin %llu MB; %u ready (%.0f MB) wait, textures upload on first use as before",
                                     (unsigned long long)(avail >> 20), need / 1048576.0, (unsigned long long)(mrg >> 20), g_tp_nr - i, wb / 1048576.0);
            g_tp_mem_held = 1; hl_unfair_lock(&g_tp_lk); g_tp_w_mem_n++; g_tp_w_mem_b = wb; os_unfair_lock_unlock(&g_tp_lk);
            break;
        }
        if (lim && g_tp_mem_held) { g_tp_mem_held = 0; MLOG("[texpre] uploads ahead resume: memory headroom %llu MB (margin %llu MB); %u ready", (unsigned long long)(avail >> 20), (unsigned long long)(mrg >> 20), g_tp_nr - i); }
        g_tp_active = 1; id<MTLTexture> r = tex_mtl(t); g_tp_active = 0;
        avail = avail > need ? avail - need : 0;
        __unsafe_unretained id h = tex_get(t->serial); NvPkg *pk = [h isKindOfClass:[NvPkg class]] ? (NvPkg *)h : nil;
        if (!r || !pk) continue;   // not made as a packaged texture: nothing to judge (a real use decides again)
        uint64_t by = tex_rd_size(t); pk->pre = 1; pk->pre_fp = tp_fp(t); b += by; g_tp_done_b += by; made++;
        if (g_tp_nu == g_tp_ucap) { uint32_t cp = g_tp_ucap ? g_tp_ucap * 2 : 1024; tp_up *q = realloc(g_tp_u, cp * sizeof *q); if (q) { g_tp_u = q; g_tp_ucap = cp; } }
        if (g_tp_nu < g_tp_ucap) { g_tp_u[g_tp_nu] = (tp_up){t->serial, now, by, 0, 0}; nvn_hm_put(&g_tp_uix, &t->serial, (void *)(uintptr_t)(g_tp_nu + 1)); g_tp_nu++; }
    }
    memmove(g_tp_r, g_tp_r + i, (g_tp_nr - i) * sizeof *g_tp_r); g_tp_nr -= i;
    uint64_t dcmp = 0; if (made && host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&hs, &(mach_msg_type_number_t){HOST_VM_INFO64_COUNT}) == KERN_SUCCESS) dcmp = hs.decompressions - dcmp0;
    hl_unfair_lock(&g_tp_lk); g_tp_f_b += b; g_tp_f_n += made; g_tp_f_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0; g_tp_f_dcmp += dcmp; g_tp_w_b += b; os_unfair_lock_unlock(&g_tp_lk);
    if (g_tp_done_b >= g_tp_cap) { static int once; if (!once++) MLOG("[texpre] %.0f MB uploaded ahead and not used yet, the list's total: no more until some are used", g_tp_cap / 1048576.0); }
}
static void tp_hit(const tex_t *t, NvPkg *pk) {   // submit thread (tex_mtl_): first real use of a texture uploaded ahead
    pk->pre = 2; tp_demand(t, pk->pre_fp);
    uintptr_t ix = (uintptr_t)nvn_hm_get(&g_tp_uix, &t->serial); uint64_t by = 0;
    if (ix) { tp_up *u = &g_tp_u[ix - 1]; if (!u->hit) { u->hit = 1; by = u->bytes; if (u->judged) g_tp_jh += by; } }
    g_tp_done_b -= MIN(by, g_tp_done_b); tp_kf k; tp_key(t, &k, pk->pre_fp);
    hl_unfair_lock(&g_tp_lk); g_tp_f_hit += by; g_tp_w_hit += by; if (by) nvn_hm_put(&g_tp_want, &k, (void *)((uintptr_t)nvn_hm_get(&g_tp_want, &k) + 1)); os_unfair_lock_unlock(&g_tp_lk);
}
static void tp_reg(const tex_t *t) { hl_unfair_lock(&g_tp_lk); tp_cand_add(t); os_unfair_lock_unlock(&g_tp_lk); }   // nvn_be_tex_init (the game's threads)
static void tp_first_upload(const tex_t *t) {   // submit thread (tex_mtl_): a packaged texture's first upload, before it is made
    if (g_tp_active) return;   // uploaded ahead (tp_tick counts it)
    tp_demand(t, tp_fp(t));
    hl_unfair_lock(&g_tp_lk); g_tp_sync_b += tex_rd_size(t); os_unfair_lock_unlock(&g_tp_lk);
}
static size_t tp_take(char *out, size_t n) {   // nvn_be_stall_take (present thread, once a frame): this frame's uploads ahead for the long-frame line; a [texpre] line every 10 s while uploading ahead
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); static uint64_t wns; char line[600]; line[0] = 0;
    hl_unfair_lock(&g_tp_lk);
    tp_frame_end();
    uint64_t pb = g_tp_f_b, pn = g_tp_f_n, pns = g_tp_f_ns, pdc = g_tp_f_dcmp, ph = g_tp_f_hit; g_tp_f_b = g_tp_f_n = g_tp_f_ns = g_tp_f_dcmp = g_tp_f_hit = 0;
    if (!wns) wns = now;
    if (now - wns >= 10000000000ull) {
        uint64_t pskip = atomic_exchange_explicit(&g_up_pool_skip_b, 0, memory_order_relaxed); char mem[160]; mem[0] = 0;   // held / not kept for memory headroom (mem_avail)
        if (g_tp_w_mem_n || pskip) snprintf(mem, sizeof mem, "; for memory headroom: held %llu frames (%.0f MB waiting), staging not kept in the pool %.0f MB",
                                            (unsigned long long)g_tp_w_mem_n, g_tp_w_mem_b / 1048576.0, pskip / 1048576.0);
        if (g_tp_on && (g_tp_w_b || g_tp_w_hit || g_tp_nc || mem[0]))
            snprintf(line, sizeof line, "[texpre] last 10 s (frame %llu): uploaded ahead %.1f MB, first used %.1f MB; not used yet %.0f of at most %.0f MB; candidates %u, ready %u, refused at the cap %llu; looks %llu, not listed %llu (with untouched pages %llu)%s%s",
                     (unsigned long long)atomic_load(&g_cur_frame), g_tp_w_b / 1048576.0, g_tp_w_hit / 1048576.0, g_tp_done_b / 1048576.0, g_tp_cap / 1048576.0, g_tp_nc, g_tp_nr,
                     (unsigned long long)g_tp_rej, (unsigned long long)g_tp_polls, (unsigned long long)g_tp_miss, (unsigned long long)g_tp_zero, g_tp_stopped ? " (stopped)" : "", mem);
        else if (mem[0]) snprintf(line, sizeof line, "[texpre] last 10 s (frame %llu)%s", (unsigned long long)atomic_load(&g_cur_frame), mem);
        g_tp_w_b = g_tp_w_hit = g_tp_w_mem_n = g_tp_w_mem_b = 0; wns = now;
    }
    os_unfair_lock_unlock(&g_tp_lk);
    if (line[0]) MLOG("%s", line);
    return pb || ph ? (size_t)snprintf(out, n, "ahead %.1f MB / %llu / %.1f ms, sys decompress %llu pages, first used %.1f MB", pb / 1048576.0, (unsigned long long)pn, pns / 1e6, (unsigned long long)pdc, ph / 1048576.0) : 0;
}
// Memory ledger for the long-frame line: the process footprint and its compressed part (change since the last frame), the system's compressions / decompressions in pages, and the peaks
//   since the last frame of the upload staging pool's idle blocks, the staging in flight (private blocks of submitted upload batches) and the zero-copy upload sources in flight.
//   In flight counts from the batch's flush to its completion (the open batch is not in it)
static size_t ma_take(char *out, size_t n) {
    static uint64_t pcmp, pcomp, pdec; static int have;
    task_vm_info_data_t vi; mach_msg_type_number_t vc = TASK_VM_INFO_COUNT; int ok = task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&vi, &vc) == KERN_SUCCESS;
    vm_statistics64_data_t hs; mach_msg_type_number_t hc = HOST_VM_INFO64_COUNT; int hok = host_statistics64(mach_host_self(), HOST_VM_INFO64, (host_info64_t)&hs, &hc) == KERN_SUCCESS;
    hl_unfair_lock(&g_up_pool_lk); uint64_t pool = g_up_pool_bytes; os_unfair_lock_unlock(&g_up_pool_lk);
    uint64_t pp = atomic_exchange(&g_ma_pk_pool, pool), pv = atomic_exchange(&g_ma_pk_priv, atomic_load(&g_ma_inf_priv)), ps = atomic_exchange(&g_ma_pk_src, atomic_load(&g_ma_inf_src));
    if (pool > pp) pp = pool;
    double dc = ok && have ? ((double)vi.compressed - (double)pcmp) / 1048576.0 : 0; unsigned long long dcmp = hok && have ? hs.compressions - pcomp : 0, ddec = hok && have ? hs.decompressions - pdec : 0;
    if (ok) pcmp = vi.compressed; if (hok) { pcomp = hs.compressions; pdec = hs.decompressions; } have = 1;
    uint64_t av; char avs[32] = "n/a on the Mac"; if (mem_avail(&av)) snprintf(avs, sizeof avs, "%llu MB", (unsigned long long)(av >> 20));   // headroom to the system memory limit
    return (size_t)snprintf(out, n, "mem fp %.0f MB cmpr %.0f (%+.1f) MB, sys compress %llu decompress %llu pages; peak pool %.0f inflight %.0f src %.0f MB; headroom %s",
                            ok ? vi.phys_footprint / 1048576.0 : -1.0, ok ? vi.compressed / 1048576.0 : -1.0, dc, dcmp, ddec, pp / 1048576.0, pv / 1048576.0, ps / 1048576.0, avs);
}
static unsigned tex_layers(const tex_t *t) { return (t->d.target == 4 || t->d.target == 9) ? t->d.depth : t->d.target == 8 ? 6 : t->d.target == 3 ? t->d.height : 1; }   // as pkg_upload_ (a cube array's depth counts layer-faces)
// Block-linear storage (Tegra X1): each layer holds its levels one after another; a level is rows of blocks, a block 2^tileH GOBs tall and one GOB (64 bytes x 8 rows of format blocks) wide,
// laid out GOB column after GOB column. So a byte range of one block row is a run of GOB columns: a texel rectangle. fn gets (level, layer, x, y, w, h) in texels for every rectangle [lo, hi)
// (storage offsets) touches. 3D, deep-tiled (tileD), multisampled or unlaid-out levels: the whole level
typedef void (*rect_fn)(void *u, unsigned level, unsigned layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
static void tex_bytes_rects(const tex_t *t, uint64_t lo, uint64_t hi, rect_fn fn, void *u) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh); if (!bpb || 64 % bpb) return;
    unsigned layers = tex_layers(t), nl = t->d.levels ? t->d.levels : 1; uint64_t ls = t->L.layer_size ? t->L.layer_size : t->L.size;
    for (unsigned y = 0; y < layers; y++) for (unsigned l = 0; l < nl; l++) {
        uint64_t a = (uint64_t)y * ls + nvn_tex_level_offset(&t->d, l), e = l + 1 < nl ? (uint64_t)y * ls + nvn_tex_level_offset(&t->d, l + 1) : (uint64_t)(y + 1) * ls;
        if (hi <= a || lo >= e) continue;
        uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u); unsigned th = 0, td = 0; nvn_tex_level_tiles(&t->d, l, &th, &td); uint32_t gobs = nvn_tex_level_gobs(&t->d, l);
        if (t->d.target == 2 || td || t->d.samples > 1 || !gobs) { fn(u, l, y, 0, 0, w, h); continue; }
        uint64_t blk = 512ull << th, row = (uint64_t)gobs * blk, b0 = MAX(lo, a) - a, b1 = MIN(hi, e) - a;
        uint32_t cw = (uint32_t)(64 / bpb) * (uint32_t)bw, rh = (8u << th) * (uint32_t)bh;   // texels one GOB column / one block row spans
        for (uint64_t r = b0 / row; r * row < b1; r++) {
            uint64_t c0 = (MAX(b0, r * row) - r * row) / blk, c1 = (MIN(b1, (r + 1) * row) - r * row + blk - 1) / blk;
            uint32_t x = (uint32_t)(c0 * cw), yy = (uint32_t)(r * rh);
            if (x < w && yy < h) fn(u, l, y, x, yy, MIN((uint32_t)((c1 - c0) * cw), w - x), MIN(rh, h - yy));
        }
    }
}
// The other way: the storage bytes of a texel rectangle of a level, as one byte range per block row (whole level for the cases above); fn(lo, hi)
typedef void (*range_fn)(void *u, uint64_t lo, uint64_t hi);
static void tex_rect_bytes(const tex_t *t, unsigned l, unsigned layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, range_fn fn, void *u) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh); unsigned nl = t->d.levels ? t->d.levels : 1; if (!bpb || 64 % bpb || l >= nl) return;
    uint64_t ls = t->L.layer_size ? t->L.layer_size : t->L.size, a = (uint64_t)layer * ls + nvn_tex_level_offset(&t->d, l), e = l + 1 < nl ? (uint64_t)layer * ls + nvn_tex_level_offset(&t->d, l + 1) : (uint64_t)(layer + 1) * ls;
    unsigned th = 0, td = 0; nvn_tex_level_tiles(&t->d, l, &th, &td); uint32_t gobs = nvn_tex_level_gobs(&t->d, l);
    if (t->d.target == 2 || td || t->d.samples > 1 || !gobs || !w || !h) { fn(u, a, e); return; }
    uint64_t blk = 512ull << th, row = (uint64_t)gobs * blk; uint32_t cw = (uint32_t)(64 / bpb) * (uint32_t)bw, rh = (8u << th) * (uint32_t)bh;
    for (uint32_t r = y / rh; r * rh < y + h; r++) fn(u, a + r * row + (x / cw) * blk, MIN(e, a + r * row + ((x + w + cw - 1) / cw) * blk));
}
typedef struct { const tex_t *t; uint64_t *pgpu, now; uint32_t n; } gw_ctx;
static void gw_mark(void *u, uint64_t lo, uint64_t hi) {   // pages of storage [lo, hi) get the GPU write generation
    gw_ctx *c = u; uintptr_t pg = nvn_dirty_page_size(), p0 = (uintptr_t)c->t->mem & ~(pg - 1);
    for (uintptr_t k = ((uintptr_t)c->t->mem + lo - p0) / pg; k < c->n && p0 + k * pg < (uintptr_t)c->t->mem + hi; k++) c->pgpu[k] = c->now;
}
// A copy or clear wrote texel rectangle (x, y, w, h) of layers [layer0, layer0 + nlayers) of level `level` (w / h 0 = the whole level): note the generation on its pages (see NvPkg pgpu)
static void pkg_gpu_wrote(const tex_t *t, unsigned level, unsigned layer0, unsigned nlayers, uint32_t x, uint32_t y, uint32_t w, uint32_t h);
static id<MTLTexture> pkg_upload_(const tex_t *t, uint64_t *stamp, id<MTLTexture> reuse, uint64_t **ph, uint32_t *nph, int bg_hash, const uint8_t *src_override, int initial_clear, MTLTextureUsage keep);
const uint8_t *nvn_host_ptr(uint64_t a, uint64_t n);   // hle_nvn.c: the host bytes behind a buffer address (a virtual pool's: the physical memory behind it or a copy), NULL where unmapped
int nvn_sparse_pool(const void *pool); uint64_t nvn_sparse_gen(void); uint64_t nvn_sparse_copy(const void *pool, void *dst, uint64_t a, uint64_t n);
int nvn_sparse_zero(const void *pool, uint64_t a, uint64_t n);
static id<MTLBuffer> sparse_zero_buf(size_t need);
static uint64_t g_sparse_zero_uploads;   // submission thread, as for nvn_be_upload_bytes
uint64_t nvn_be_sparse_zero_uploads(void) { return g_sparse_zero_uploads; }
static int sparse_zero_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_NVN_SPARSE_ZERO"); on = !(e && !strcmp(e, "0")); }
    return on;
}
int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp); void nvn_sparse_protect(const void *pool, uint64_t a, uint64_t n); int nvn_sparse_mapped(const void *pool, uint64_t a, uint64_t n);
// 换一张时要保留的用途（pkg_upload_ 的 keep）：旧那张的用途，原子用途按登记算（tex_atomic_usage：用途读回可能不带原子位）
static MTLTextureUsage pkg_keep_usage(id<MTLTexture> old) { return old ? old.usage | (tex_atomic_usage(old) ? MTLTextureUsageShaderAtomic : 0) : 0; }
static id<MTLTexture> pkg_upload_src(const tex_t *t, uint64_t *stamp, id<MTLTexture> reuse, uint64_t **ph, uint32_t *nph, int bg_hash, const uint8_t *src_override, int initial_clear, MTLTextureUsage keep) {
    struct timespec a, b; clock_gettime(CLOCK_MONOTONIC, &a);
    id<MTLTexture> r = pkg_upload_(t, stamp, reuse, ph, nph, bg_hash, src_override, initial_clear, keep);
    clock_gettime(CLOCK_MONOTONIC, &b); uint64_t d_ = (uint64_t)((b.tv_sec - a.tv_sec) * 1000000000ll + b.tv_nsec - a.tv_nsec);
    atomic_fetch_add(&g_upload_ns, d_); g_up_total_ns += d_;
    return r;
}
static id<MTLTexture> pkg_upload(const tex_t *t, uint64_t *stamp, id<MTLTexture> reuse, uint64_t **ph, uint32_t *nph, int bg_hash, MTLTextureUsage keep) {   // reuse: a texture of the same description, idle on the GPU, to upload into instead of a new one; ph / nph: per-page hashes (NvPkg), or NULL
    return pkg_upload_src(t, stamp, reuse, ph, nph, bg_hash, NULL, 0, keep);
}
static id<MTLTexture> pkg_upload_from(const tex_t *t, id<MTLTexture> reuse, const uint8_t *src_override) {
    return pkg_upload_src(t, NULL, reuse, NULL, NULL, 0, src_override, 0, 0);
}
uint64_t nvn_be_upload_ns_take(void) { return atomic_exchange(&g_upload_ns, 0); }
uint64_t nvn_be_upload_gpu_ns_take(void) { return atomic_exchange(&g_upload_gpu_ns, 0); }
void nvn_be_create_stats(uint64_t *lib, uint64_t *pso) { *lib = g_bp_lib_n; *pso = g_bp_pso_n; }
void nvn_be_create_ns(uint64_t *lib_ns, uint64_t *pso_ns) { *lib_ns = g_bp_lib_ns; *pso_ns = g_bp_pso_ns; }   // Cumulative submit-thread shader load (construction or shared wait) / pipeline time; the long-frame log takes per-frame differences
uint64_t nvn_be_upload_bytes(void) { return g_bp_up_bytes; }   // Cumulative texture upload bytes
// Diagnostic DM_NVN_ZBLOCK=1: all-zero 16-byte blocks of each ASTC texture uploaded on the CPU, per level (an all-zero ASTC block decodes as the error colour, magenta). tex_mtl_ logs
// a texture whose bound levels hold any (zb_report), with each level's zero blocks, its total and whether all its pages are mapped (sparse pools)
static int zblock_on(void) { static int v = -1; if (v < 0) { v = getenv("DM_NVN_ZBLOCK") != NULL; if (v) MLOG("DM_NVN_ZBLOCK: counting all-zero blocks of ASTC textures at upload (diagnostic)"); } return v; }
static uint64_t g_zb_ser; static uint32_t g_zb[16], g_zb_tot[16]; static int g_zb_n;
static void zb_report(const tex_t *t, unsigned base, const char *why) {
    if (!zblock_on() || g_zb_ser != t->serial) return;
    int bad = 0; for (int l = (int)base; l < g_zb_n; l++) bad |= g_zb[l] != 0;
    g_zb_ser = 0; if (!bad) return;
    static int nl; if (nl++ >= 400) return;
    char b[512]; size_t o = 0; int sp = t->pool && nvn_sparse_pool(t->pool);
    for (int l = 0; l < g_zb_n && o < sizeof b - 48; l++) { uint64_t lo = nvn_tex_level_offset(&t->d, (unsigned)l), hi = l + 1 < (int)t->d.levels ? nvn_tex_level_offset(&t->d, (unsigned)l + 1) : t->L.size;
        o += (size_t)snprintf(b + o, sizeof b - o, " L%d %u/%u%s", l, g_zb[l], g_zb_tot[l], sp ? (nvn_sparse_mapped(t->pool, (uint64_t)(uintptr_t)t->mem + lo, hi - lo) ? "" : " unmapped") : ""); }
    MLOG("[zb] %s ser=%llu format %#x %ux%u levels %u flags %#x mem=%p size %#llx sparse %d bound from level %u frame %llu:%s", why, (unsigned long long)t->serial, t->d.format, t->d.width, t->d.height, t->d.levels,
         t->d.flags, t->mem, (unsigned long long)t->L.size, sp, base, (unsigned long long)atomic_load(&g_cur_frame), b);
    const char *dir = getenv("DM_NVN_ZBLOCK"); static int nd; static uint64_t seen[16];   // DM_NVN_ZBLOCK=<folder>: also the raw storage of the first such texture of each format and size (up to 16), zb_<serial>.bin (unmapped pages as 0)
    uint64_t kind = (uint64_t)t->d.format << 48 | (uint64_t)t->d.width << 24 | t->d.height; int dup = 0; for (int i = 0; i < nd; i++) dup |= seen[i] == kind;
    if (dir && dir[0] == '/' && nd < 16 && !dup) { seen[nd] = kind; uint64_t n = sp ? MAX(t->L.size, 2u << 20) : t->L.size; uint8_t *m = malloc(n); char fp[1024]; FILE *f;   // a sparse texture: 2 MB, and zbm_<serial>.bin a byte per 4 KB page (1 mapped)
        if (m) { if (sp) nvn_sparse_copy(t->pool, m, (uint64_t)(uintptr_t)t->mem, n); else { uint8_t *pp; memcpy(m, tex_src(t, n, &pp), n); free(pp); }
            snprintf(fp, sizeof fp, "%s/zb_%llu.bin", dir, (unsigned long long)t->serial); if ((f = fopen(fp, "wb"))) { fwrite(m, 1, n, f); fclose(f); nd++; }
            if (sp) { for (uint64_t o = 0; o < n; o += 0x1000) m[o >> 12] = (uint8_t)nvn_sparse_mapped(t->pool, (uint64_t)(uintptr_t)t->mem + o, 0x1000);
                snprintf(fp, sizeof fp, "%s/zbm_%llu.bin", dir, (unsigned long long)t->serial); if ((f = fopen(fp, "wb"))) { fwrite(m, 1, n >> 12, f); fclose(f); } }
            free(m); }
        MLOG("[zb] ser=%llu: block height log2 %d (packaged %d), stride %u, depth %u, target %d, samples %d", (unsigned long long)t->serial, (int)t->L.tileH, t->d.pkg_layout, t->d.stride, t->d.depth, t->d.target, t->d.samples); }
}
// The GPU deswizzle's source for a texture in a pool that holds only textures (no address given out, addr_meets; not resident yet): a zero-copy buffer over just this texture's pages, held by the
// open upload batch (g_up_keep), which takes it out of the residency set when the upload has run. Looked up as usual (nvn_be_addr → pool_res), such a pool went into the residency set whole and
// stayed: iOS reads a resident zero-copy buffer in and wires it, so every pool one texture was ever uploaded from stayed wired. Upstream reference implementation (MIT) 1d4b8e82 / b1d7c707
// up_big_src: in Ocarina of Time's first scene pools that hold only textures took 4.6 GB of the working set against 1.6 GB for the textures made from them; S2Arm 11-06 on a 17 Pro Max, without
// the raw pool table, single command buffers needed 5.1-5.8 GB against the 8 GB maxWired. Large pools in chunks and placement heaps (the rest of up_big_src) are not here. nil: look it up as
// before (outside a pool, an addressed or resident pool, or the buffer refused). Call after up_begin: a flush there would retire it before the copies that read it
static uint64_t g_up_src_n, g_up_src_bytes;   // such sources made, and their bytes (the memory readout)
static id<MTLBuffer> up_tex_src(uint64_t addr, uint64_t len, uint64_t *off) {
    if (!len) return nil;
    hl_mutex_lock(&g_mu);
    int k = g_nbig ? big_of(addr) : -1, i = k >= 0 ? -1 : pool_find(addr, len), in = k >= 0 ? addr + len <= g_big[k].hi : i >= 0 && !g_pools[i].res && !addr_meets(g_pools[i].lo, g_pools[i].hi);
    uintptr_t base = !in ? 0 : k >= 0 ? g_big[k].a : g_pools[i].base, host = !in ? 0 : k >= 0 ? g_big[k].a : g_pools[i].host;   // 大池：贴图上传读自己的一块源缓冲（随上传批走），不建块、不锁整池
    pthread_mutex_unlock(&g_mu);
    if (!in) return nil;
    // the pool's host bytes as its buffer has them (a far-alias pool: its shadow, or the one view of a split shadow, pool_host); the pool's buffer keeps a view alive past this one
    uintptr_t pg = (uintptr_t)getpagesize(), a = (uintptr_t)addr & ~(pg - 1), b = ((uintptr_t)addr + len + pg - 1) & ~(pg - 1), ha = host + (a - base);
    id<MTLBuffer> buf = nocopy_buf((void *)ha, b - a, nil);
    if (!buf) return nil;
    res_add_tmp(buf); up_keep_add(buf); *off = (uint64_t)addr - a;
    g_up_src_n++; g_up_src_bytes += b - a;
    return buf;
}
#include "nvn_sparse_tex.inc"
#include "nvn_stex.inc"
// 放置式稀疏贴图块管理（nvn_stex.inc，移植自 kartnative，MIT）的胶水。Switch 2 款、Metal 4 队列上：
//   CPU 写的大稀疏贴图（NvPkg stex）原地增量同步——只映射 / 解除变了的块、只传页变过的块，一次至多 STEX_BUDGET 字节，余下挂起到下次用到；同一物理内存的块共用堆页。
//   GPU 写的大稀疏贴图（稀疏渲染目标，gstex_new）也是放置式，块只在游戏映射了内存的地方，不上传；本池映射变了时在下一次提交开头跟上（gstex_sync_all）。
//   Switch 1 款与 Metal 3 照旧（nvn_sparse_tex.inc sp_upload / 整张）。DM_NVN_STEX=0 关
enum { STEX_MIN_BYTES = 32u << 20, STEX_BUDGET = 256u << 20 };
static int stex_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DM_NVN_STEX"); v = !(e && *e == '0') && nvn_gob_switch2 && sp_m4();
        MLOG("placement-sparse tile sharing for large sparse textures (CPU- and GPU-written): %s (Switch 2 on a Metal 4 queue; DM_NVN_STEX=0 off)", v ? "on" : "off"); }
    return v;
}
uint64_t nvn_sparse_backing(const void *pool, uint64_t a);
void nvn_sparse_pool_gen(const void *pool, uint64_t *gen, uint64_t *id);
typedef struct { const void *pool; uint64_t vgen, stamp; int all; } stex_gctx;
static int stex_mapped(void *c, uint64_t a, uint64_t n) { return nvn_sparse_mapped(((stex_gctx *)c)->pool, a, n); }
static int stex_changed(void *c, uint64_t a, uint64_t n) { stex_gctx *g = c; return g->all || nvn_sparse_since(g->pool, a, n, g->vgen, g->stamp); }
static void stex_copy(void *c, void *dst, uint64_t a, uint64_t n) { nvn_sparse_copy(((stex_gctx *)c)->pool, dst, a, n); }
static uint64_t stex_backing(void *c, uint64_t a) { return nvn_sparse_backing(((stex_gctx *)c)->pool, a); }
// 暂存：共享缓冲，随上传批退役（同整张 CPU 上传的暂存）
static id<MTLBuffer> stex_stage(void *c, size_t n, size_t *off) {
    (void)c; id<MTLBuffer> b = [g_dev newBufferWithLength:n ? n : 16 options:MTLResourceStorageModeShared];
    if (!b) return nil;
    res_add_tmp(b); up_keep_add(b); *off = 0; return b;
}
static id stex_encoder(void *c) { (void)c; return g_up_ce; }
static void stex_resident(void *c, id<MTLAllocation> a) { (void)c; res_add((id<MTLResource>)a); }   // 新放置堆常驻（堆建了就不删）
static void stex_drain(void *c) { (void)c; rec_drain(); }   // 解除映射前：延后编码里已录的命令先交到队列（它们可能还读那些块）
static void stex_retire(void *c, id<MTLAllocation> a) { (void)c; defer_obj_release(a); }   // 全空的放置堆退役：用过它的提交做完后移出驻留集、放掉
static char g_stex_key;   // CPU 写的放置式稀疏贴图（stex_pkg_new）的标记
static const nvn_stex_host g_stex_host = {NULL, stex_stage, stex_encoder, stex_resident, stex_drain, stex_retire};
static void stex_pkg_free(void *s) { if (@available(macOS 26.0, iOS 26.0, *)) nvn_stex_free((nvn_stex *)s, nil, &g_stex_host); }   // 释放于用过它的提交之后（defer_obj_release）：只还页，映射随贴图走
static void stex_sync(NvPkg *pk, const tex_t *t, int all) {
    if (@available(macOS 26.0, iOS 26.0, *)) {
        uint64_t vg = nvn_sparse_gen();
        nvn_sparse_protect(t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size); uint64_t st = nvn_dirty_now();   // 先保护、再取戳、再读（同 pkg_upload_）：戳之后的写下次查得到
        up_begin();
        stex_gctx gc = {t->pool, pk->vgen, pk->stamp, all};
        nvn_stex_guest g = {&gc, (uint64_t)(uintptr_t)t->mem, stex_mapped, stex_changed, stex_copy, stex_backing};
        int64_t n = nvn_stex_sync((nvn_stex *)pk->stex, g_q4, &g, &g_stex_host, STEX_BUDGET);
        if (n < 0) RED_ONCE(202, "sparse texture sync failed ser=%llu %ux%ux%u format %#x (no tile heap or staging): its tiles stay as they were", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format);
        else g_bp_up_bytes += (uint64_t)n;
        if (!g_cb) up_flush();
        pk->stamp = st; pk->vgen = pk->vseen = vg;
    }
}
// 首次：这张大稀疏贴图走放置式块管理就建好（贴图 + 第一次同步），不走 → 0（照旧 pkg_upload）
static int stex_pkg_new(NvPkg *pk, const tex_t *t) {
    if (!pk->sparse || !stex_on()) return 0;
    uint32_t upf; int ubpp; if (fmt_unpack(t->d.format, &upf, &ubpp)) return 0;   // 要 CPU 改格式的不走（同 sp_eligible）
    if (@available(macOS 26.0, iOS 26.0, *)) {
        MTLTextureDescriptor *md = tex_desc(t, 1);
        if (!md || !nvn_stex_wanted(g_dev, &t->d, md.pixelFormat, STEX_MIN_BYTES)) return 0;
        md.usage |= MTLTextureUsagePixelFormatView | (fmt_compressed(t->d.format) ? 0 : MTLTextureUsageRenderTarget);   // tex_upgrade 不能换它（整张复制）：先带上它会加的用途
        nvn_stex *s = nvn_stex_new(g_dev, md, &t->d, 0);
        if (!s) return 0;
        pk->stex = s; pk->tex = nvn_stex_texture(s); res_add(pk->tex); objc_setAssociatedObject(pk->tex, &g_stex_key, @1, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        stex_sync(pk, t, 1);
        static int nl; if (nl++ < 24) MLOG("sparse texture ser=%llu %ux%ux%u levels %u format %#x: placement-sparse, tiles where the game maps memory (%llu MB of storage); heap pages in use %llu MB for %llu MB of tiles",
            (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.format, (unsigned long long)(t->L.size >> 20), (unsigned long long)(nvn_stex_mapped_bytes() >> 20), (unsigned long long)(nvn_stex_tile_bytes() >> 20));
        return 1;
    }
    return 0;
}
// GPU 写的稀疏贴图（flags SPARSE 的渲染目标：这款的 16384x16384 R8、8192x8192 RG16 / R16 地形贴图，整张 3.1 GB，游戏各只映射 8–26 MB）：放置式，块只在游戏映射了内存处，不上传；
//   块的页就是 GPU 写的那块内存，同一物理内存的块共用（GPU 上页表指向同一物理页），没映射的块丢写、读 0。属主挂在贴图上（关联对象），贴图走时还页。
//   本池映射变了就在下一次提交开头跟上。限制：一块物理内存所有块都解除映射后再映射回来从零开始（GPU 上保留原内容），按「丢失」计数，第一次记一行红
@interface NvGpuStex : NSObject { @public void *s; const void *pool; uint64_t mem, vgen, pid, ser; uint32_t w, h, d, fmt; } @end
static NvGpuStex *__unsafe_unretained *g_gstex; static int g_ngstex, g_cgstex;
static pthread_mutex_t g_gstex_mu = PTHREAD_RECURSIVE_MUTEX_INITIALIZER;   // 可重入：属主的 dealloc（贴图最后一次释放）可能发生在同步持锁时
static char g_gstex_key;
@implementation NvGpuStex
- (void)dealloc { hl_mutex_lock(&g_gstex_mu); for (int i = 0; i < g_ngstex; i++) if (g_gstex[i] == self) { g_gstex[i] = g_gstex[--g_ngstex]; break; } pthread_mutex_unlock(&g_gstex_mu); stex_pkg_free(s); }
@end
static int stex_backed(id<MTLTexture> t0) { id<MTLTexture> t = t0; while (t.parentTexture) t = t.parentTexture; return t && (objc_getAssociatedObject(t, &g_gstex_key) != nil || objc_getAssociatedObject(t, &g_stex_key) != nil); }   // tex_upgrade 不碰（整张复制）
static void gstex_sync(NvGpuStex *o) {   // 提交线程
    if (@available(macOS 26.0, iOS 26.0, *)) {
        uint64_t vg, pid; nvn_sparse_pool_gen(o->pool, &vg, &pid);
        if (pid != o->pid) { o->pool = NULL; return; }   // 池收尾了（或地址给了新池）：不再跟
        up_begin();
        stex_gctx gc = {o->pool, o->vgen, nvn_dirty_now(), 0};
        nvn_stex_guest g = {&gc, o->mem, stex_mapped, stex_changed, NULL, stex_backing};
        int64_t n = nvn_stex_sync((nvn_stex *)o->s, g_q4, &g, &g_stex_host, 0);
        if (n < 0) RED_ONCE(203, "GPU-written sparse texture sync failed ser=%llu (no tile heap or staging): its tiles stay as they were", (unsigned long long)o->ser);
        if (!g_cb) up_flush();
        o->vgen = vg;
    }
}
static void gstex_sync_all(void) {   // nvn_be_sub_begin：本池映射变过的
    if (!g_ngstex) return;
    hl_mutex_lock(&g_gstex_mu);
    for (int i = 0; i < g_ngstex; i++) { NvGpuStex *o = g_gstex[i]; if (!o->pool) continue; uint64_t vg, pid; nvn_sparse_pool_gen(o->pool, &vg, &pid); if (vg != o->vgen || pid != o->pid) gstex_sync(o); }
    { static uint64_t last_sub, last_kept; uint64_t kept, fresh; nvn_stex_counts(NULL, &kept, &fresh);
      if (g_sub_serial - last_sub >= 3600 && kept != last_kept) { last_sub = g_sub_serial; MLOG("GPU-written sparse textures up to frame %llu: tiles mapped back onto memory they had left, content kept %llu (+%llu), onto new memory %llu; pages kept for unmapped memory %llu MB",
          (unsigned long long)atomic_load(&g_cur_frame), (unsigned long long)kept, (unsigned long long)(kept - last_kept), (unsigned long long)fresh, (unsigned long long)(nvn_stex_retained_bytes() >> 20)); last_kept = kept; } }
    pthread_mutex_unlock(&g_gstex_mu);
}
static id<MTLTexture> gstex_new(const tex_t *t) {
    if (!t->mem || !t->pool || !(t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) || !nvn_sparse_pool(t->pool) || !stex_on() || !on_sub_thread()) return nil;
    if (@available(macOS 26.0, iOS 26.0, *)) {
        MTLTextureDescriptor *md = tex_desc(t, 0);
        if (md) md.usage |= MTLTextureUsagePixelFormatView | MTLTextureUsageRenderTarget;   // tex_upgrade 不能换它；不做无损压缩，这些用途不花钱
        if (!md || !nvn_stex_wanted(g_dev, &t->d, md.pixelFormat, STEX_MIN_BYTES)) return nil;
        nvn_stex *s = nvn_stex_new(g_dev, md, &t->d, 1); if (!s) return nil;
        id<MTLTexture> mt = nvn_stex_take(s);
        NvGpuStex *o = [NvGpuStex new]; o->s = s; o->pool = t->pool; o->mem = (uint64_t)(uintptr_t)t->mem; o->vgen = ~0ull;
        { uint64_t vg; nvn_sparse_pool_gen(t->pool, &vg, &o->pid); }
        o->ser = t->serial; o->w = t->d.width; o->h = t->d.height; o->d = t->d.depth; o->fmt = (uint32_t)t->d.format;
        objc_setAssociatedObject(mt, &g_gstex_key, o, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
        res_add(mt);
        hl_mutex_lock(&g_gstex_mu);
        if (g_ngstex == g_cgstex) {
            NvGpuStex *__unsafe_unretained *grown = (NvGpuStex *__unsafe_unretained *)realloc(g_gstex, (size_t)(g_cgstex ? 2 * g_cgstex : 16) * sizeof *g_gstex);
            if (!grown) MDIE("GPU-written sparse texture table allocation failed");
            g_gstex = grown; g_cgstex = g_cgstex ? 2 * g_cgstex : 16;
        }
        g_gstex[g_ngstex++] = o;
        gstex_sync(o);
        pthread_mutex_unlock(&g_gstex_mu);
        static int nl; if (nl++ < 16) MLOG("GPU-written sparse texture ser=%llu %ux%ux%u format %#x levels %u: placement-sparse, tiles where the game maps memory (%llu MB of storage); heap pages in use %llu MB",
            (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.levels, (unsigned long long)(t->L.size >> 20), (unsigned long long)(nvn_stex_mapped_bytes() >> 20));
        return mt;
    }
    return nil;
}
static id<MTLTexture> pkg_alloc_texture(const tex_t *t, MTLTextureDescriptor *d, id<MTLTexture> reuse, int initial_clear) {
    if (reuse && reuse.pixelFormat == d.pixelFormat && reuse.width == d.width && reuse.height == d.height &&
        reuse.mipmapLevelCount == d.mipmapLevelCount && reuse.textureType == d.textureType) return reuse;
    // A first-use clear initializes every texel. Reuse only retired heap
    // storage, with the same CPU visibility and device rules as other RTs.
    if (initial_clear) {
        id<MTLTexture> rt = rh_texture(t, d);
        if (rt) return rt;
    }
    return pkg_recycled(t, d) ?: [g_dev newTextureWithDescriptor:d];
}
static id<MTLTexture> pkg_upload_(const tex_t *t, uint64_t *stamp, id<MTLTexture> reuse, uint64_t **ph, uint32_t *nph, int bg_hash, const uint8_t *src_override, int initial_clear, MTLTextureUsage keep) {   // bg_hash: take ph on ph_queue (the first upload, see NvPkg ph)
    uint64_t stl0 = stl_now();
    MTLTextureDescriptor *d = tex_desc(t, 1);
    if (!d) return nil;
    // keep（PKG_KEEP_USAGE，D-QKAF 12-18）：NvPkg 内容变了整张重传时，新的一张带上旧那张经 tex_upgrade 加过的兼容用途（同 g_alias_usage 学的三种）。
    //   原先按描述新建、丢了升级，下次用又升一次（新建 + 整张拷贝），D-67FG 诊断「预排布贴图（NvPkg）重传换了一张，没带上升级过的用途」
    //   D-6MW2（12-26）：先当 GPU 贴图用、升级过，再因 CPU 写入转成预排布贴图时新建的那张同样要带（调用方传旧那张的 pkg_keep_usage）；
    //   原子用途也算（R32 整数格式，tex_upgrade 加的），原先不在掩码里，重传后又升一次「可写 + 原子」
    MTLTextureUsage kept = keep & (MTLTextureUsagePixelFormatView | MTLTextureUsageShaderWrite | MTLTextureUsageRenderTarget
                                   | (pf_r32i(d.pixelFormat) ? MTLTextureUsageShaderAtomic : 0)) & ~d.usage;
    if (kept) {
        d.usage |= kept;
        static _Atomic uint64_t nkept; uint64_t k = ++nkept;
        if (k <= 8 || !(k & (k - 1))) MLOG("预排布贴图新建 / 整张重传带上升级过的用途 ser=%llu %ux%u 格式 %#x 用途 +%#lx（第 %llu 次）",
                                          (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (unsigned long)kept, (unsigned long long)k);
    }
    if (t->pool && nvn_sparse_pool(t->pool) && sp_eligible(t, d)) {   // NVN 稀疏贴图：Metal 稀疏贴图，只映射 / 上传游戏映射了的页（nvn_sparse_tex.inc）
        if (stamp) { nvn_sparse_protect(t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size); *stamp = nvn_dirty_now(); }
        if (ph) { *ph = NULL; *nph = 0; }
        id<MTLTexture> st = sp_upload(t, d);
        if (st) { stl_add(STL_CREATE, stl0); return st; }
    }
    id<MTLTexture> mt = pkg_alloc_texture(t, d, reuse, initial_clear);
    stl_add(STL_CREATE, stl0);
    if (mt && (kept & MTLTextureUsageShaderAtomic)) tex_note_atomic(mt);   // 用途读回可能不带原子位（tex_atomic_usage 认登记）
    if (!mt) { RED_ONCE(2, "failed to create MTLTexture ser=%llu %ux%u format %#x target %d samples %d levels %u", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.target, t->d.samples, t->d.levels); return nil; }
    if (g_allocprof > 0) { static int n; if (n++ < 30 || n % 500 == 0) MLOG("new texture (%s) #%d ser=%llu %ux%ux%u format %#x target %d levels %u storage %p", __func__, n, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.target, t->d.levels, (void *)t->mem); }
    res_add(mt);   // Both first upload and re-upload register residency here (Metal 4 does not make resources resident automatically; a missed registration = GPU address page fault)
    int sparse = t->pool && nvn_sparse_pool(t->pool);
    // #819：存储越过所属池的末尾时记一行（只记一次）。读的长度截到池尾（tex_rd_size），不再读进池后没映射的内存
    if (t->pool && !sparse && t->pool->mem && (const uint8_t *)t->mem + t->L.size > t->pool->mem + t->pool->size)
        RED_ONCE(186, "packaged texture ser=%llu %ux%u format %#x levels %u: its storage %#llx +%llu runs %llu bytes past the end of its memory pool %#llx +%llu (read on upload)",
                 (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.levels, (unsigned long long)(uintptr_t)t->mem, (unsigned long long)t->L.size,
                 (unsigned long long)((const uint8_t *)t->mem + t->L.size - (t->pool->mem + t->pool->size)), (unsigned long long)(uintptr_t)t->pool->mem, (unsigned long long)t->pool->size);
    if (stamp) {   // no stamp: a one-time upload of content the CPU will not change (tex_init_fill), with no write tracking
        stl0 = stl_now();
        if (sparse) nvn_sparse_protect(t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size); else nvn_dirty_protect(t->mem, tex_rd_size(t));
        *stamp = nvn_dirty_now();
        stl_add(STL_TRACK, stl0); stl0 = stl_now();
        if (ph && !sparse) {   // after the stamp, before the read: a write in between is after the stamp too, so the next check sees its page (and the hash may hold it, the upload does)
            uint32_t n = page_count(t); uint64_t *h = malloc(((size_t)n + 1) * sizeof *h);   // + 1: the state word (see NvPkg ph); *ph comes in NULL (a new record or a re-upload's own array)
            if (h && bg_hash) {   // the first upload: hashed on ph_queue (see NvPkg ph)
                atomic_store_explicit(ph_state(h, n), PH_PEND, memory_order_relaxed);
                // 长度用 tex_rd_size（截到池尾，#819）：后台块里没有池，按 L.size 全长读会读进池后没映射的内存，iPad 上 SIGBUS（与写保护、页数同一个长度）
                const uint8_t *mem = t->mem; uint64_t size = tex_rd_size(t), st = *stamp; const void *span = nvn_dirty_span(mem, size);
                dispatch_async(ph_queue(), ^{
                    int ok = ph_hash_pages(mem, size, n, h);
                    if (!ok) { static _Atomic uint64_t nb; uint64_t k = atomic_fetch_add(&nb, 1) + 1; if (k <= 4 || !(k & (k - 1))) MLOG("first-upload hash: a page of %p +%llu was not readable from the background queue (GPU-written or waiting for the fault handler); the hash is dropped and the next check re-uploads the whole texture (%llu in all)", (const void *)mem, (unsigned long long)size, (unsigned long long)k); }
                    atomic_thread_fence(memory_order_seq_cst);   // the bytes read above, then the generations: a write the hash saw has its page's generation raised before it
                    atomic_store_explicit(ph_state(h, n), !ok || nvn_dirty_since_span(span, mem, size, st) ? PH_BAD : PH_OK, memory_order_release);
                });
                *ph = h; *nph = n;
            } else if (h) {   // 提交线程上直接哈希（重传）：存储读不全（诊断#a4a895：起点落在没映射的块里）就不读，这份哈希作废（下次照样整张重传，同后台读不了）
                uint64_t rs = tex_rd_size(t); int ok = mem_readable(t->mem, rs) >= rs;
                if (ok) for (uint32_t k = 0; k < n; k++) { const uint8_t *lo; size_t m; page_span(t, k, &lo, &m); h[k] = span_hash(host_rd(lo), m); }
                atomic_store_explicit(ph_state(h, n), ok ? PH_OK : PH_BAD, memory_order_relaxed); *ph = h; *nph = n; }
            else { *ph = NULL; *nph = 0; } }
        stl_add(STL_HASH, stl0); }
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    unsigned layers = (t->d.target == 4 || t->d.target == 9) ? t->d.depth : t->d.target == 8 ? 6 : t->d.target == 3 ? t->d.height : 1;   // a cube array's depth counts layer-faces (tex_desc)
    uint32_t upf; int ubpp = 0, unp = fmt_unpack(t->d.format, &upf, &ubpp);   // stored in another format (fmt_unpack: BC on a GPU without BC, or expanded): deswizzle, then convert on the CPU; the staging area is sized for the converted data
    // Only the first resolution of a virtual-pool render target with a
    // whole-color load clear may discard its initial contents. Creation,
    // residency and page tracking above still run. No staging or blit.
    if (initial_clear && sparse && !unp && !reuse && !src_override && stamp &&
        d.textureType == MTLTextureType2D && d.mipmapLevelCount == 1 && d.sampleCount == 1 &&
        (d.usage & MTLTextureUsageRenderTarget) && !fmt_compressed(t->d.format) && !mtl_fmt_depth(d.pixelFormat))
        return mt;
    int gdec = unp && bc_gpu_dec(t);   // no BC, BC1–7: GPU deswizzle + GPU decompression (bcd); the staging area then holds the compressed blocks (ctotal)
    size_t total = 0, ctotal = 0;
    for (unsigned l = 0; l < d.mipmapLevelCount; l++) {
        uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u), z = t->d.target == 2 ? MAX(t->d.depth >> l, 1u) : 1;
        total += unp ? (size_t)w * ubpp * h * z * layers : (size_t)((w + bw - 1) / bw) * bpb * ((h + bh - 1) / bh) * z * layers;
        ctotal += (size_t)((w + bw - 1) / bw) * bpb * ((h + bh - 1) / bh) * z * layers;
    }
    g_bp_up_bytes += total;
    void *mb = NULL; uint64_t mo = 0; id<MTLBuffer> upsrc = nil;
    stl0 = stl_now();
    int lin = (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != 0;   // 线性排布（tex_linear_needs_upload）只有 CPU 逐行拷，GPU 去混排不认
    if ((!unp || gdec) && !sparse && g_nvn_deswz_gpu && !lin) {
        up_begin();
        if (src_override) {
            upsrc = [g_dev newBufferWithBytes:src_override length:t->L.size ? t->L.size : 16 options:MTLResourceStorageModeShared];
            if (upsrc) { res_add_tmp(upsrc); up_keep_add(upsrc); mb = (__bridge void *)upsrc; mo = 0; }
        } else {
            upsrc = up_tex_src((uint64_t)t->mem, tex_rd_size(t), &mo); if (upsrc) mb = (__bridge void *)upsrc;   // a pool that holds only textures stays out of the residency set (up_tex_src)
        }
    }
    int use_gpu = (!unp || gdec) && !sparse && g_nvn_deswz_gpu && !lin && (upsrc || (!src_override && nvn_be_addr((uint64_t)t->mem, tex_rd_size(t), &mb, &mo)));   // a sparse pool's texture is gathered through its page table on the CPU
    if (g_nvn_deswz_gpu && !use_gpu && !sparse && !lin && !src_override && (!unp || gdec)) RED_ONCE(40, "swizzled texture storage is not in a memory pool; falling back to the CPU (ser=%llu %ux%u format %#x, storage %p = pool %p + offset %#llx, pool size %#llx, layout size %#llx)",
        (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (void *)t->mem, t->pool ? (void *)t->pool->mem : NULL, (unsigned long long)t->off,
        t->pool ? (unsigned long long)t->pool->size : 0ull, (unsigned long long)t->L.size);
    if (use_gpu) {
        // The GPU reads the memory pool at execution time, which is closer to a real Switch than a snapshot at CPU upload time; the dirty-page stamp is still taken before encoding, and later writes still trigger a re-upload.
        // The batch was opened above (up_begin): opening it again here could flush it at UP_KEEP_CAP and retire upsrc before the copies that read it
        size_t stg_off = 0;
        id<MTLBuffer> stg = up_alloc(gdec ? (ctotal ? ctotal : 16) : total ? total : 16, &stg_off);
        int nomem = stg == nil;   // 暂存块 / 参数块建不出（up_buf_new 已打黄）：不编码，下面按失败收、改走 CPU，不报「格式不支持」
        size_t off = 0; int enc_ok = g_up_ce != nil && !nomem, nb0 = g_nup_blits, nd0 = g_nup_decs;
        for (unsigned l = 0; enc_ok && l < d.mipmapLevelCount; l++) {
            uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u), z = t->d.target == 2 ? MAX(t->d.depth >> l, 1u) : 1;
            size_t pitch = (size_t)((w + bw - 1) / bw) * bpb, rows = (h + bh - 1) / bh;
            for (unsigned y = 0; y < layers; y++) {
                int rc;
                if (g_m3) rc = nvn_deswz_gpu_encode(g_up_ce, (__bridge id<MTLBuffer>)mb, mo, &t->d, l, y, stg, stg_off + off, pitch);   // Metal 3: parameters through setBytes, no argument table
                else {   // Metal 4 has no setBytes: the parameter block of each deswizzle is cut from a shared block (no new GPU buffer each time)
                    size_t poff; id<MTLBuffer> params = up_param_alloc(&poff);
                    if (!params) { nomem = 1; enc_ok = 0; break; }
                    rc = nvn_deswz_gpu_encode_m4(g_up_ce, g_up_ct, params, poff, (__bridge id<MTLBuffer>)mb, mo, &t->d, l, y, stg, stg_off + off, pitch);
                }
                if (rc) { enc_ok = 0; break; }
                if (gdec) {   // decompression job: dispatched at flush, after the deswizzles (up_flush)
                    MTLPixelFormat vf = mt.pixelFormat == MTLPixelFormatRGBA8Unorm_sRGB ? MTLPixelFormatRGBA8Unorm : mt.pixelFormat;
                    id<MTLTexture> v = mtl_view(mt, vf, MTLTextureType2D, NSMakeRange(l, 1), NSMakeRange(y, 1));
                    size_t qoff; id<MTLBuffer> q = up_param_alloc(&qoff);
                    if (!q) { if (v) defer_obj_unref(v); nomem = 1; enc_ok = 0; break; }
                    if (!v) { enc_ok = 0; break; }
                    uint32_t *pp = (uint32_t *)((uint8_t *)q.contents + qoff); pp[0] = (uint32_t)(stg_off + off); pp[1] = (uint32_t)pitch; pp[2] = w; pp[3] = h; pp[4] = (uint32_t)bcd_fmt(t->d.format); pp[5] = 0;
                    if (g_nup_decs == g_up_deccap) { size_t c = g_up_deccap ? g_up_deccap * 2 : 256; if (GROW(g_up_decs, c * sizeof *g_up_decs, "BC decode list")) g_up_deccap = c; }
                    if (g_nup_decs < g_up_deccap) g_up_decs[g_nup_decs++] = (up_dec){stg, q, qoff, (w + 3) / 4, (h + 3) / 4, v, mt}; [g_up_texs addObject:v]; defer_obj_unref(v);   // the view goes when this submission has run; the residency set holds the base texture
                    if (y == 0 && l == 0) bc_note(t->d.format, "upload, GPU");
                } else
                up_blit_add(stg, stg_off + off, pitch, pitch * rows, MTLSizeMake(w, h, z), mt, y, l);
                off += pitch * rows * z;
            }
        }
        if (enc_ok) {
            [g_up_texs addObject:mt];
            stl_add(STL_GENC, stl0); atomic_fetch_add_explicit(&g_stl_gpu_tex, 1, memory_order_relaxed);
            if (!g_cb) up_flush();
            return mt;
        }
        g_nup_blits = nb0; g_nup_decs = nd0;   // Roll back the copies / decompressions already recorded for this texture: the already-encoded deswizzle only writes the staging area and is harmless; this texture takes the CPU path below instead
        if (!g_cb) up_flush();
        if (!nomem) RED_ONCE(41, "GPU deswizzle does not support format %#x target %d; falling back to the CPU", t->d.format, t->d.target);
    }

    // A sparse pool's texture is read through a copy gathered from its page table, unmapped pages as 0 (a mip tail at a 4 KB offset has no host alias; reading the alias stopped the host with SIGBUS)
    const uint8_t *src = src_override ? src_override : t->mem; uint8_t *part = NULL;
    stl0 = stl_now(); atomic_fetch_add_explicit(&g_stl_cpu_tex, 1, memory_order_relaxed);
    // Permuting only zero bytes leaves zeros. Recheck after the write-tracking stamp, never cache a proof.
    // Bound the scan and staging by the usual minimum for a shared fill buffer. A conversion can turn a
    // zero block into nonzero texels. Keep it and explicit sources on the ordinary path.
    id<MTLBuffer> blank = nil;
    if (!src_override && sparse) {
        if (!lin && !unp && total && total <= (4u << 20) && t->L.size <= (4u << 20) &&
            t->d.target == NVN_TEXTURE_TARGET_2D && t->d.samples <= 1 && on_sub_thread() &&
            sparse_zero_on() && nvn_sparse_zero(t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size))
            blank = sparse_zero_buf(total);
        if (!blank) {
            if (!(part = malloc(t->L.size ? t->L.size : 1))) MDIE("sparse texture copy of %llu bytes failed", (unsigned long long)t->L.size);
            nvn_sparse_copy(t->pool, part, (uint64_t)(uintptr_t)t->mem, t->L.size); src = part;
        }
    }
    // #b5a081 / #8328e7（v0.4.0，3 台 3 款，Mac + iPhone）：存储不在任何内存池里的贴图（「not in a memory pool」那条红）没有池尾可截，按声明的全长读；
    //   游戏只映射了它真用到的那段，尾巴落进没映射的 2 MB 区（当前权限 ---），这里的整段拷贝读到就 SIGBUS（真机 GPU 只读用到的字节）。
    //   可读的不到全长：可读部分进副本、其余按 0（同稀疏池的未映射页），记一次红
    //   诊断#a4a895（0.4.1 仍崩）：贴图挂着池指针、存储却不在池登记的缓冲里（同样打「not in a memory pool」），起点落在没映射的块里——
    //   原先只在没有池指针时截短，这种跳过了、块线性拷贝直接从起点读，提交线程 SIGBUS。CPU 拷贝前一律先问可读长度（不看有没有池指针）
    else if (!src_override) src = tex_src(t, t->L.size, &part);
    up_begin();
    id<MTLBuffer> stg = blank ?: up_cpu_stage(total ? total : 16, t);
    if (blank) {
        // The shared buffer owns the source. Keep the target in this batch and issue every blit even on reuse.
        [g_up_texs addObject:mt];
        if (!g_sparse_zero_uploads++) MLOG("sparse upload: shared zero staging after full comparison (DM_NVN_SPARSE_ZERO=0 turns it off)");
    } else { res_add_tmp(stg); up_keep_add(stg); }
    size_t off = 0;
    int zb = zblock_on() && t->d.format >= 0x79 && t->d.format <= 0x94; if (zb) { g_zb_ser = t->serial; g_zb_n = (int)MIN(d.mipmapLevelCount, 16u); memset(g_zb, 0, sizeof g_zb); memset(g_zb_tot, 0, sizeof g_zb_tot); }
    for (unsigned l = 0; l < d.mipmapLevelCount; l++) {
        uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u), z = t->d.target == 2 ? MAX(t->d.depth >> l, 1u) : 1;
        size_t pitch = (size_t)((w + bw - 1) / bw) * bpb, rows = (h + bh - 1) / bh;
        if (unp) {   // no BC: the blocks of each layer are deswizzled into a scratch buffer and decompressed into the staging area (nvn_bc_decode, one depth slice at a time)
            size_t up = (size_t)w * ubpp; uint8_t *cb = malloc(pitch * rows * z ? pitch * rows * z : 1); bc_note(t->d.format, "upload");
            if (!cb) MDIE("BC decode scratch of %zu bytes failed", pitch * rows * z);
            for (unsigned y = 0; y < layers; y++) {
                if (nvn_deswizzle(&t->d, l, y, src, cb, pitch)) { RED_ONCE(9, "deswizzle failed format %#x target %d", t->d.format, t->d.target); break; }
                for (uint32_t zi = 0; zi < z; zi++) fmt_decode(t->d.format, cb + zi * pitch * rows, pitch, w, h, (uint8_t *)stg.contents + off + zi * up * h, up);
                up_blit_add(stg, off, up, up * h, MTLSizeMake(w, h, z), mt, y, l);
                off += up * h * z;
            }
            free(cb); continue;
        }
        for (unsigned y = 0; y < layers; y++) {
            if (!blank && nvn_deswizzle(&t->d, l, y, src, (uint8_t *)stg.contents + off, pitch)) { RED_ONCE(9, "deswizzle failed format %#x target %d", t->d.format, t->d.target); break; }
            if (zb && l < 16) { const uint64_t *q = (const uint64_t *)((const uint8_t *)stg.contents + off); size_t nb = pitch * rows * z / 16;
                for (size_t i = 0; i < nb; i++) g_zb[l] += !(q[2 * i] | q[2 * i + 1]);
                g_zb_tot[l] += (uint32_t)nb; }
            up_blit_add(stg, off, pitch, pitch * rows, MTLSizeMake(w, h, z), mt, y, l);
            off += pitch * rows * z;
        }
    }
    free(part);
    stl_add(STL_CPU, stl0);   // flush timed apart (STL_FLUSH)
    // 同 GPU 解排布那条路：在一次回放提交里就留在本批，随提交一起交（回放命令提交前先交上传批，同一条队列按序执行，首次采样前已传完）；不在提交里才当场交。
    //   原先这里无条件交：一次提交里每张 CPU 路径的贴图各成一批，3 个槽轮转，第 4 批起每批开头等前面的批在 GPU 上做完——#2393 iPad mini 8 一款大型开放世界游戏
    //   第 196907 帧 23 张拆 23 批、等槽 47.9 ms、整帧 69.9 ms，长局 ≥25 ms 的帧里 61.9% 等槽 ≥3 ms。暂存照旧挂本批，批内超 UP_KEEP_CAP 由 up_begin 先交
    if (!g_cb) up_flush();
    return mt;
}
// Zero newly created non-packaged textures: a new Metal texture's content is undefined, while a freshly mapped memory pool on the Switch reads as 0. Games depend on it: SMBW's fountain water surface uses a 512×1 RGBA16F wave texture
// that every frame is "read last frame → render into a render target → copy back" and is never cleared; the undefined initial value keeps swinging through the feedback and pushes the water vertices to the top of the screen (the tall panels above the fountain).
// Copied level by level / slice by slice from one shared all-zero buffer, executed with the upload batch (ordered before this replay). Multisample, depth / stencil and block-compressed formats are not cleared (games always clear them before use, and they cannot be copied into anyway).
// mtl_pf_bytes 与 mtl_pfv_compatible 在 nvn_pfview.h（本文件开头 include），单测单独编这个头文件。
// Shared all-zero buffer (for zeroing new textures and scissored zero clears): replaced by a bigger one when too small; the old one is released after in-flight submissions finish
static id<MTLBuffer> fill_buf_min(size_t need, int poison, size_t minimum) {   // bytes of 0, or of 0x3c (S2A_WIDEN_POISON)
    static id<MTLBuffer> zb[2]; static size_t zn[2];
    if (need > zn[poison]) {
        size_t n = MAX(need, minimum);
        id<MTLBuffer> b = [g_dev newBufferWithLength:n options:MTLResourceStorageModeShared];
        if (!b) return nil;
        memset(b.contents, poison ? 0x3c : 0, n); res_add(b);
        if (zb[poison]) defer_obj_release(zb[poison]);
        zb[poison] = b; zn[poison] = n;
    }
    return zb[poison];
}
static id<MTLBuffer> fill_buf(size_t need, int poison) { return fill_buf_min(need, poison, (size_t)4 << 20); }
// A first small upload should not initialize 4 MiB. Reuse the same backing store and grow geometrically
// in the sparse path, which is capped at 4 MiB. Other clears keep their existing allocation policy.
static id<MTLBuffer> sparse_zero_buf(size_t need) {
    size_t capacity = 1u << 16;
    while (capacity < need) capacity <<= 1;
    return fill_buf_min(need, 0, capacity);
}
static id<MTLBuffer> zero_buf(size_t need) { return fill_buf(need, 0); }
static uint64_t g_tex_zeroed;
static void tex_fill(id<MTLTexture> mt, int poison, id<MTLTexture> overlap);
static int wd_poison(void), wd_on(void);
static void tex_zero_fill(id<MTLTexture> mt) { tex_fill(mt, wd_poison() == 2, nil); }   // S2A_WIDEN_POISON=2: every new texture, not only widened storages
// Fresh depth / stencil textures over new memory (tex_fill skips their formats; ds_storage_new). On the guest GPU new memory reads 0, so such a depth texture reads depth 0 before anything writes it;
// a new Metal texture is undefined instead. The texture's first pass that attaches it clears both planes to 0 (rp_begin_ex_): same result as the Switch, and no separate pass.
static nvn_hmap g_ds_fresh = {.klen = 8};   // serials of depth / stencil textures whose Metal contents are still undefined (submit thread only)
static void ds_fresh_mark(const tex_t *t) {
    if (!t || !t->serial) return;
    if (g_ds_fresh.n > 4096) nvn_hm_clear(&g_ds_fresh, NULL);   // never expected; keeps a long run's tables bounded
    nvn_hm_put(&g_ds_fresh, &t->serial, (void *)1);
}
// Whether the texture's storage is new memory: no other host texture lived over its bytes (alias table) and no GPU write covered them (write ledger). Only new memory reads 0
//   on the guest GPU. Storage a transient allocator hands out again holds what the GPU wrote there before, and a game may draw over it without clearing: an action game
//   (12-22) rebuilds a 427x240 depth texture every frame at moving offsets of one pool and never clears it; clearing it to 0 made the fog vanish and the floor flicker while running
static int ds_storage_new(const tex_t *t) {
    alias_key ak; alias_key_of(&ak, t);
    nvn_texlayout L; nvn_tex_layout(&ak.d, &L);
    int64_t lo = ak.off, hi = ak.off + (int64_t)L.size; int over = 0;
    hl_mutex_lock(&g_smu);
    alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &ak.pool);
    for (uint32_t i = 0; pl && i < pl->n && !over; i++) { const alias_pool_ent *e = &pl->e[i]; over = e->k.off < hi && e->k.off + (int64_t)e->size > lo && memcmp(&e->k, &ak, sizeof ak); }
    pthread_mutex_unlock(&g_smu);
    if (over) return 0;
    if (t->mem && L.size) { uint64_t *runs = NULL, b = 0; gpw_stale(t->mem, L.size, &runs, &b); free(runs); if (b) return 0; }
    return 1;
}
static void ds_fresh_drop(const tex_t *t) {   // a copy or clear wrote the texture before any pass attached it: its contents are defined now and its first pass loads them
    if (t && t->serial && g_ds_fresh.n) nvn_hm_del(&g_ds_fresh, &t->serial);
}
static int ds_fresh_take(const tex_t *t) {
    if (!t || !t->serial) return 0;
    if (!nvn_hm_get(&g_ds_fresh, &t->serial)) return 0;
    nvn_hm_del(&g_ds_fresh, &t->serial);
    return 1;
}
// S2Arm widen diagnostic S2A_WIDEN_POISON=1: a widened storage starts as bytes of 0x3c instead of 0 (f16 ≈ 1.06, RGBA8 60): in a one-frame replay, columns of the widened strip that are
//   read but never written this frame show up, which on a device hold another frame's or another texture's content (11-02 Mario Party: coloured blocks top right on the device only)
static int wd_poison(void) { static int on = -1; if (on < 0) { const char *e = getenv("S2A_WIDEN_POISON"); on = e && (!strcmp(e, "1") || !strcmp(e, "2")) ? atoi(e) : 0; } return on; }
static void tex_fill(id<MTLTexture> mt, int poison, id<MTLTexture> overlap) {
    static int warned;
    if (!atomic_load(&g_sub_thread_set) || !on_sub_thread()) return;   // the upload batch belongs to the submit thread only
    MTLTextureType tt = mt.textureType;
    if (tt == MTLTextureType2DMultisample || tt == MTLTextureType2DMultisampleArray || tt == MTLTextureTypeTextureBuffer) return;
    size_t bpp = mtl_pf_bytes(mt.pixelFormat);
    if (!bpp) { if (!warned++) MLOG("new-texture zeroing: pixel format %lu not cleared (depth / stencil / compressed etc.)", (unsigned long)mt.pixelFormat); return; }
    NSUInteger slices = mt.arrayLength * (tt == MTLTextureTypeCube || tt == MTLTextureTypeCubeArray ? 6 : 1);
    size_t need = (size_t)mt.width * bpp * mt.height * mt.depth;   // level 0, one slice is the largest
    if (need > (64u << 20)) { static int big; if (!big++) MLOG("new-texture zeroing: %lux%lux%lu exceeds 64 MB, not cleared", (unsigned long)mt.width, (unsigned long)mt.height, (unsigned long)mt.depth); return; }
    // tex_resize copies the common rectangle at (0,0). If one axis already
    // fits, only one strip is exposed. Keep the full fill for two strips,
    // multiple levels and other texture types.
    NSUInteger x0 = 0, y0 = 0;
    if (overlap && tt == MTLTextureType2D && mt.mipmapLevelCount == 1) {
        if (overlap.width >= mt.width) {
            if (overlap.height >= mt.height) return;
            y0 = overlap.height;
        } else if (overlap.height >= mt.height) x0 = overlap.width;
        need = (mt.width - x0) * (mt.height - y0) * bpp;
    }
    id<MTLBuffer> zb = fill_buf(need, poison); if (!zb) return;
    up_begin();
    for (NSUInteger l = 0; l < mt.mipmapLevelCount; l++) {
        NSUInteger w = MAX(mt.width >> l, 1u), h = MAX(mt.height >> l, 1u), z = tt == MTLTextureType3D ? MAX(mt.depth >> l, 1u) : 1;
        w -= x0; h -= y0;
        for (NSUInteger y = 0; y < slices; y++)
            up_blit_add_at(zb, 0, w * bpp, w * bpp * h, MTLSizeMake(w, h, z), mt, y, l, x0, y0);
    }
    [g_up_texs addObject:mt];
    if (!g_cb) up_flush();
    if (!g_tex_zeroed++) MLOG("new-texture zeroing: on (new Metal textures are undefined; new Switch memory reads 0)");
}

// Initial content: what a memory pool's storage holds at nvnMemoryPoolInitialize is the pool's content, also in a pool the CPU cannot access afterwards (CPU_NO_ACCESS), where the
// game never writes it again. Rhythm Heaven Groove reads each texture file into memory and makes a CPU_NO_ACCESS | GPU_CACHED pool on it (245 by its first screens), with BC7 textures
// that have no packaged layout; as GPU textures of zeros its sprite shader discarded every fragment (alpha 0) and the screen stayed black. A new texture in such a pool whose storage
// holds data is filled from it once, as a GPU texture that can still be rendered into (no re-upload on page writes, unlike packaged / CPU-written ones). Left out: storage of zeros
// (the zero fill does the same), COMPRESSIBLE textures (their memory is meaningless without the compression tags), multisample, depth / stencil and sparse ones.
// In a pool the CPU can write, the same holds whether or not the game flushed it: on the Switch the GPU reads that very memory, so a texture the GPU has not written yet holds what
// its storage holds. Breath of the Wild copies its sky scattering tables into their pools and flushes them (without them the sky was brownish grey); The Witcher 3 reads its texture
// files into CPU-cached pools, then initializes the textures over them, with no flush (os::FlushDataCache runs natively): the CPU writes come before the texture is registered, so the
// write tracking (ft_add) never sees them, and 21 of its 46 128x128 BC1 / ASTC 5x5 textures sampled in Kaer Morhen were GPU textures of zeros (black floor and Geralt, magenta).
// DM_NVN_FLUSH_FILL=0 leaves the CPU-writable pools out
static int mem_any(const uint8_t *g, uint64_t n) {   // whether any byte is non-zero (stops at the first); page by page through host_rd: a page under a landing trap is looked at without lifting the trap
    const uint64_t pg = (uint64_t)getpagesize(), in = pg - ((uint64_t)(uintptr_t)g & (pg - 1));
    if (n > in) { for (uint64_t o = 0, m = in; o < n; o += m, m = MIN(pg, n - o)) if (mem_any(g + o, m)) return 1; return 0; }
    const uint8_t *p = host_rd(g); uint64_t i = 0, v;
    for (; i + 8 <= n; i += 8) { memcpy(&v, p + i, 8); if (v) return 1; }
    for (; i < n; i++) if (p[i]) return 1;
    return 0;
}
// 同 mem_any，但不读游戏从没碰过的页：客体内存是匿名页，没写过的页既不在内存也没被压缩（mincore 两位都是 0），内容一定是 0；
//   读它一下宿主内核就当场给一页零页、计进进程实占（M5 Pro 实测：512 MB 未写匿名内存逐页读一遍，phys_footprint +512 MB）。
//   11-05 时之笛 iPhone：新建的 GPU 贴图（渲染目标等）都经 tex_init_fill 判存储是否全 0，全 0 的存储被整段读过一遍，游戏从没写过的页白白进了足迹。
//   只读在内存 / 已压缩的页；mincore 失败时退回整段读（同原来）
static uint64_t g_fill_untouched_bytes, g_fill_untouched_n;   // 判全 0 时没读的未触碰页（诊断行，首 4 次后按 2 的幂）
__attribute__((weak)) int s2a_guest_fd(void) { return -1; }   // native vawin.c (S2A_GUEST_FILE); graphics unit tests have no guest window
static int mem_any_touched(const uint8_t *p, uint64_t n) {
    // 客体内存文件后备时：被内核写回文件、又从内存里丢掉的页，mincore 两位也都是 0，但内容在文件里，不能当 0；而文件页读一下不计实占，直接整段读
    if (s2a_guest_fd() >= 0) return mem_any(p, n);
    uint64_t pg = (uint64_t)getpagesize(), a0 = (uint64_t)(uintptr_t)p & ~(pg - 1), a1 = ((uint64_t)(uintptr_t)p + n + pg - 1) & ~(pg - 1), skipped = 0;
    unsigned char vec[256];
    for (uint64_t a = a0; a < a1; a += sizeof vec * pg) {
        uint64_t len = MIN(a1 - a, (uint64_t)sizeof vec * pg), np = len / pg;
        if (mincore((void *)(uintptr_t)a, (size_t)len, (char *)vec)) {   // 查不了：整段读
            uint64_t lo = MAX(a, (uint64_t)(uintptr_t)p), hi = MIN(a + len, (uint64_t)(uintptr_t)p + n);
            if (mem_any((const uint8_t *)(uintptr_t)lo, hi - lo)) return 1;
            continue;
        }
        for (uint64_t i = 0; i < np; i++) {
            uint64_t lo = MAX(a + i * pg, (uint64_t)(uintptr_t)p), hi = MIN(a + (i + 1) * pg, (uint64_t)(uintptr_t)p + n);
            if (!(vec[i] & (MINCORE_INCORE | MINCORE_PAGED_OUT))) { skipped += hi - lo; continue; }
            if (mem_any((const uint8_t *)(uintptr_t)lo, hi - lo)) return 1;
        }
    }
    if (skipped) { uint64_t k = ++g_fill_untouched_n; g_fill_untouched_bytes += skipped;
        if (k <= 4 || !(k & (k - 1)) || skipped >= (8u << 20)) MLOG("initial content: storage %p+%#llx is zero, %llu KB of it never touched by the game and not read (%llu textures, %llu MB so far)",
                                                                   (void *)p, (unsigned long long)n, (unsigned long long)(skipped >> 10), (unsigned long long)k, (unsigned long long)(g_fill_untouched_bytes >> 20)); }
    return 0;
}
// Stale guest bytes: what a GPU write to a block-linear texture (render target attachment, image store, copy / clear destination) covered. On the Switch the texture is that memory
// and the write lands in it; here it lands in a Metal texture and the guest bytes stay what they were. tex_init_fill does not take such bytes as a new texture's initial content in a
// CPU_NO_ACCESS pool (10-28 Splatoon 3: after the plaza scene switch a 256×256×78 R11G11B10F lighting volume took 0.46–1.24 M Inf / NaN from bytes an earlier GPU texture had covered,
// and the exposure locked white: 5 of 6 runs; 0 of 3 with those fills skipped). Kept by guest address across textures and pools, at the granule of block-linear storage: a GOB,
// 512 bytes (also the storage alignment of a texture, so a neighbour sharing a 4 KB page is not touched; 10-28 audit #743 P1-1: the 4 KB page granule zeroed neighbours, and one
// covered page zeroed a whole texture).
// When a write is noted (only real ones: an attachment of a pass that is opened, an image bound writable to a shader that stores to images, a copy / clear destination; not
//   SetRenderTargets alone or the IMAGE flag), each GOB it covers is marked with a hash of its guest bytes at that moment.
// What makes a GOB current again (its guest bytes are what the Switch would hold): a write into guest memory itself. Those this backend executes are exact (gpw_clear: buffer copy,
//   fill, uniform update, transform feedback, texture→buffer copy destination; through pend_add / copy_t2b); any other (the CPU, the host, a storage buffer or report written by
//   a shader) shows as different bytes: a marked GOB whose bytes no longer hash as marked is current (checked when a texture fill reads it). A GOB touched in part counts as
//   rewritten. What does not: finalizing / re-creating a pool or texture over the memory, a CPU flush, another texture's description of it (none of these changes the bytes,
//   so on the Switch they still hold the GPU's write). Linear and buffer textures are not marked: they live on the pool buffer, GPU writes land in guest memory.
// DM_NVN_STALE_FILL=1 takes stale bytes as before (A/B only)
typedef struct { uint64_t bits[8]; uint64_t h[512], st[512]; } gpw_blk;   // 256 KB of guest memory: 512 GOBs; bit = stale, h = span_hash of its bytes when marked, st = write-tracking stamp then (below)
// 落回 = 晚到的 GPU 写。Switch 上 GPU 写完、游戏才写的字节，内存里留游戏的（#3266 D-GQGC：贴图放掉后游戏把这段复用成 Havok 数据，落回把旧像素盖了上去，
//   修补读到坏偏移）。按内容哈希核不出「游戏写入与记账时相同的字节」（常见：全 0），也核不出「核过之后、写回之前」游戏才写的。
//   所以记账时给 GOB 所在页上写保护、取写跟踪戳（st）；之后 CPU 写那一页必经缺页、页的写代号前移。落回只写戳后没被 CPU 写过的页上的 GOB，
//   每段写回前再核一次。页是 16 KB：同页别处被写也算（宁可这块不落、留在 Metal 贴图里，不盖游戏数据）。查出来的记成 GPW_CPU，直到再被 GPU 写、重新记账。
//   宿主自己写 / 解保护游戏内存（落回写回、建零拷贝缓冲前解保护）也会前移页代号：前后用 gpw_host_write_begin / _end 包住，之前先把已被 CPU 写过的记成 GPW_CPU，
//   之后给同页仍陈旧的重上保护、重取戳。st = 0：这段内存没有写跟踪（远端池等），只按内容核。
enum { GPW_CPU = UINT64_MAX };
typedef struct { uint64_t gen; uint32_t n; uint64_t bits[]; } gpw_dd;   // a texture's subresources (level × layer) already marked whole since generation gen
static nvn_hmap g_gpw = {.klen = 8}, g_gpw_ser = {.klen = 8};   // guest address >> 18 → gpw_blk *; serial → gpw_dd *
static pthread_mutex_t g_gpw_mu = PTHREAD_MUTEX_INITIALIZER; static uint64_t g_gpw_skips, g_gpw_gen = 1; static _Atomic uint64_t g_gpw_nblk;
// 记账和核对时取 GOB 的哈希，不读游戏从没碰过的页（同 mem_any_touched 的判据：匿名页 mincore 两位都是 0 = 没写过，内容一定是 0，哈希就是 512 个 0 的哈希）。
//   11-13 0400486024DEC000 Mac 读档进场景：新建的渲染目标存储游戏没写过，标记时逐 GOB 读一遍：一帧 553 次标记读 154 MB、在提交线程上 52 ms，
//   另一帧 63 次标记读 320 MB；两帧的页 9,602 / 9,997 和 20,478 / 20,482 没碰过，每页缺页一次，读过的零页还都计进进程实占。
//   mincore 按段查（gob_win 缓存一段的结果，GOB 顺着走），查不了的页照读；客体内存文件后备时一律照读（写回文件后丢掉的页两位也是 0，内容在文件里）
typedef struct { uint64_t a, n, pg; int off; unsigned char v[256]; } gob_win;   // 宿主页 [a, a + n 页) 的 mincore 结果；off = 不查、一律照读
static uint64_t g_gob_untouched, g_gob_untouched_n;   // 没读的未触碰 GOB 数、有这种 GOB 的记账次数（under g_gpw_mu；诊断行，首 4 次后按 2 的幂）
static uint64_t gob_zero_hash(void) { static uint64_t h; static dispatch_once_t o; dispatch_once(&o, ^{ static const uint8_t z[512]; h = span_hash(z, sizeof z); }); return h; }
static gob_win gob_win_new(void) { return (gob_win){.pg = (uint64_t)getpagesize(), .off = s2a_guest_fd() >= 0}; }
#if NVN_MTL_IN_TEST
static uint64_t g_gob_test_queries;
#endif
static inline const uint8_t *gob_host(const uint8_t *p) {
#if NVN_MTL_IN_TEST
    g_gob_test_queries++;
#endif
    return host_rd(p);
}
static inline int gob_zero_page(gob_win *w, const uint8_t *h, uint64_t g, uint64_t ge) {
    uint64_t pg = w->pg, p = (uint64_t)(uintptr_t)h & ~(pg - 1);
    if (p < w->a || p >= w->a + w->n * pg) {
        uint64_t n = MIN(((ge - g) * 512 + pg - 1) / pg + 1, (uint64_t)sizeof w->v);
        if (w->off) memset(w->v, MINCORE_INCORE, (size_t)n);   // 文件后备：不按驻留判（文件页总算碰过），只按下面的可读判
        else if (mincore((void *)(uintptr_t)p, (size_t)(n * pg), (char *)w->v) && (n = 1, mincore((void *)(uintptr_t)p, (size_t)pg, (char *)w->v))) w->v[0] = MINCORE_INCORE;   // 查不了：当碰过，再看可读
        pages_mask_readable((uintptr_t)p, n, (uintptr_t)pg, w->v);   // 诊断#f83b30：驻留不等于可读，不可读的页按「没碰过」= 0，不读
        w->a = p; w->n = n;
    }
    return !(w->v[(p - w->a) / pg] & (MINCORE_INCORE | MINCORE_PAGED_OUT));
}
// Only for an already readable 512-byte block. Inspect both ends first so
// ordinary data exits early. Reuse the zero result only after testing every byte.
static inline uint64_t gob_readable_hash(const uint8_t *p) {
#if defined(__aarch64__)
    uint8x16_t a = vld1q_u8(p), b = vld1q_u8(p + 496);
    if (!vmaxvq_u8(vorrq_u8(a, b))) {
        for (unsigned j = 16; j < 496; j += 32) {
            a = vorrq_u8(a, vld1q_u8(p + j));
            b = vorrq_u8(b, vld1q_u8(p + j + 16));
        }
        if (!vmaxvq_u8(vorrq_u8(a, b))) return gob_zero_hash();
    }
#endif
    return gob_bytes_hash(p);
}
static uint64_t gob_hash_w(gob_win *w, uint64_t g, uint64_t ge) {   // = gob_hash(g)；ge：调用方这一趟走到哪个 GOB 为止（决定往前查多少页）
    const uint8_t *h = gob_host((const uint8_t *)(uintptr_t)(g << 9));
    if (gob_zero_page(w, h, g, ge)) { g_gob_untouched++; return gob_zero_hash(); }
    return gob_bytes_hash(h);
}
static void gpw_add(void *u, uint64_t lo, uint64_t hi) {   // under g_gpw_mu; u = the texture's storage base: [lo, hi) are offsets from it
    uint64_t base = (uint64_t)(uintptr_t)u, u0 = g_gob_untouched, st = 0; gob_win w = gob_win_new();
    const void *m = (const void *)(uintptr_t)(base + lo);
    if (hi > lo && nvn_dirty_span(m, hi - lo)) { nvn_dirty_protect(m, hi - lo); st = nvn_dirty_now(); }   // 先上保护再取戳（同上传）：戳之后的 CPU 写都查得到
    // 同页、同一个记账字内的 GOB 只查一次地址和页状态。各块仍分别核对内容、保存写戳。
    for (uint64_t g = (base + lo) >> 9, ge = (base + hi + 511) >> 9; g < ge;) {
        uint64_t k = g >> 9, stop = MIN(ge, (k + 1) << 9);
        gpw_blk *b = nvn_hm_get(&g_gpw, &k);
        if (!b) { if (!(b = calloc(1, sizeof *b))) MDIE("stale-byte table allocation failed"); nvn_hm_put(&g_gpw, &k, b); atomic_fetch_add(&g_gpw_nblk, 1); }
        while (g < stop) {
            const uint8_t *addr = (const uint8_t *)(uintptr_t)(g << 9);
            const uint8_t *h = gob_host(addr);
            unsigned i = (unsigned)(g & 511), bit = i & 63;
            unsigned count = (unsigned)MIN(stop - g, 64u - bit);
            // host_rd 只保证单页连续。保护别名、远端影子与原地址都不能跨页沿用。
            uintptr_t offset = MAX((uintptr_t)h & (w.pg - 1), (uintptr_t)addr & (w.pg - 1));
            unsigned room = (unsigned)((w.pg - offset) >> 9);
            count = room ? MIN(count, room) : 1;
            b->bits[i >> 6] |= (UINT64_MAX >> (64 - count)) << bit;
            if (gob_zero_page(&w, h, g, ge)) {
                uint64_t z = gob_zero_hash();
                g_gob_untouched += count;
                for (unsigned j = 0; j < count; j++) b->h[i + j] = z;
            } else {
                // The previous value is only a hint. Even on a hit, read
                // every current byte before accepting the all-zero case.
                uint64_t z = gob_zero_hash();
                for (unsigned j = 0; j < count; j++) {
                    const uint8_t *data = h + j * 512;
                    b->h[i + j] = b->h[i + j] == z ? gob_readable_hash(data) : gob_bytes_hash(data);
                }
            }
            for (unsigned j = 0; j < count; j++) b->st[i + j] = st;
            g += count;
        }
    }
    if (g_gob_untouched != u0) { uint64_t k = ++g_gob_untouched_n;
        if (k <= 4 || !(k & (k - 1))) MLOG("stale-byte ledger: GPU write over %p+%#llx, %llu KB of it never touched by the game and not read (%llu marks, %llu MB so far)", (void *)u, (unsigned long long)lo,
                                         (unsigned long long)((g_gob_untouched - u0) >> 1), (unsigned long long)k, (unsigned long long)(g_gob_untouched >> 11)); }
}
// Called once per changed block. Keep the generation advance identical to
// individual unmarks, including partial words and already cleared bits.
static void gpw_removed(uint64_t k, gpw_blk *b, unsigned count) {
    if (!count) return;
    g_gpw_gen += count;
    for (int w = 0; w < 8; w++) if (b->bits[w]) return;
    nvn_hm_del(&g_gpw, &k);
    free(b);
    atomic_fetch_sub(&g_gpw_nblk, 1);
}
static void gpw_clear(uint64_t lo, uint64_t n) {   // this backend's GPU wrote guest memory [lo, lo + n) (buffer copy / fill / update, transform feedback, texture→buffer copy)
    if (!n || !atomic_load_explicit(&g_gpw_nblk, memory_order_relaxed)) return;
    hl_mutex_lock(&g_gpw_mu);
    for (uint64_t g = lo >> 9, ge = (lo + n + 511) >> 9; g < ge;) {
        uint64_t k = g >> 9, stop = MIN(ge, (k + 1) << 9);
        gpw_blk *b = nvn_hm_get(&g_gpw, &k);
        if (b) {
            unsigned first = (unsigned)(g & 511), last = (unsigned)((stop - 1) & 511), removed = 0;
            for (unsigned w = first >> 6; w <= (last >> 6); w++) {
                uint64_t mask = UINT64_MAX;
                if (w == (first >> 6)) mask <<= first & 63;
                if (w == (last >> 6)) mask &= UINT64_MAX >> (63 - (last & 63));
                removed += __builtin_popcountll(b->bits[w] & mask);
                b->bits[w] &= ~mask;
            }
            gpw_removed(k, b, removed);
        }
        g = stop;
    }
    pthread_mutex_unlock(&g_gpw_mu);
}
// 记账之后 CPU 写过这个 GOB 所在的页（under g_gpw_mu）：写过的记成 GPW_CPU。c 缓存上一页的结果（同页同戳的 GOB 连着走）
typedef struct { uintptr_t pg; uint64_t st; int w; } gpw_wc;
static int gpw_cpu_wrote(gpw_wc *c, gpw_blk *b, unsigned i, uint64_t g) {
    const uint64_t st = b->st[i];
    if (st == GPW_CPU) return 1;
    if (!st) return 0;
    const uintptr_t a = (uintptr_t)(g << 9), pg = a & ~(uintptr_t)(nvn_dirty_page_size() - 1);
    if (c->pg != pg || c->st != st) { c->pg = pg; c->st = st; c->w = nvn_dirty_since((const void *)a, 512, st); }
    if (c->w) { b->st[i] = GPW_CPU; g_gpw_gen++; }   // 代号前移：整级记账（gpw_dd）不再跳过，下一次 GPU 写重新记账、重取戳，照常落回
    return c->w;
}
// 落回前的末次核对：从 p 起连续多少字节仍可写回（GOB 仍陈旧、戳后没被 CPU 写过）。0 = 第一个 GOB 就不能写
static uint64_t gpw_land_ok(const uint8_t *p, uint64_t n) {
    const uint64_t a = (uint64_t)(uintptr_t)p, e = a + n; uint64_t g = a >> 9;
    gpw_wc c = {1, 0, 0};
    hl_mutex_lock(&g_gpw_mu);
    gpw_blk *b = NULL; uint64_t bk = UINT64_MAX;
    for (; g < (e + 511) >> 9; g++) {
        uint64_t k = g >> 9; unsigned i = (unsigned)(g & 511);
        if (k != bk) { bk = k; b = nvn_hm_get(&g_gpw, &k); }
        if (!b || !(b->bits[i >> 6] >> (i & 63) & 1) || gpw_cpu_wrote(&c, b, i, g)) break;
    }
    pthread_mutex_unlock(&g_gpw_mu);
    return MIN(e, MAX(a, g << 9)) - a;
}
// 落回写进 / 跳过的客体内存范围各记一行（常开）：同一范围同一种只记一次，全局最多 LAND_RANGE_LINES 行。每次落回本身是毫秒级，这里只多一次加锁查表，开销可忽略。
//   玩家日志里宿主崩溃给的是坏地址；有了这几行，就能直接对上坏地址是不是落在某次落回写过的那片里（#3266：偏移表被写坏，
//   落回行只有字节总数、没有地址，对不上是不是落回盖的）。种类：landed / skipped（戳后被 CPU 写过、没落）/ orphan landed / orphan skipped
//   行数有上限，次数另计总数（g_lr_n / g_lr_b，按种类），随每 3000 帧的显存工作集那行打出（12-18 #3266：一局踩到几次跳过，要看总数，不只看前 200 行）
enum { LR_LANDED, LR_SKIPPED, LR_ORPH_LANDED, LR_ORPH_SKIPPED, LR_N };
static _Atomic uint64_t g_lr_n[LR_N], g_lr_b[LR_N];
static void land_range_note(const char *kind, uint64_t lo, uint64_t hi, uint64_t bytes) {
    enum { LAND_RANGE_LINES = 200 };
    if (lo < hi) { const int k = !strcmp(kind, "landed") ? LR_LANDED : !strcmp(kind, "skipped") ? LR_SKIPPED : !strcmp(kind, "orphan landed") ? LR_ORPH_LANDED : LR_ORPH_SKIPPED;
        atomic_fetch_add(&g_lr_n[k], 1); atomic_fetch_add(&g_lr_b[k], bytes); }
    static _Atomic int nlog; static uint64_t seen[4096]; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    if (lo >= hi || atomic_load(&nlog) >= LAND_RANGE_LINES) return;
    uint64_t k = (lo * 0x9E3779B97F4A7C15ull) ^ (hi * 0xC2B2AE3D27D4EB4Full) ^ (uint64_t)(uintptr_t)kind; if (!k) k = 1;
    hl_mutex_lock(&mu);
    unsigned h = (unsigned)(k >> 52), probe = 0; int fresh = 0;
    for (; probe < 4096; probe++, h = (h + 1) & 4095) { if (seen[h] == k) break; if (!seen[h]) { seen[h] = k; fresh = 1; break; } }
    pthread_mutex_unlock(&mu);
    if (!fresh) return;   // seen before, or the table is full (4096 distinct ranges: past that only the cap matters)
    if (atomic_fetch_add(&nlog, 1) >= LAND_RANGE_LINES) return;
    MLOG("land range %s: %#llx..%#llx (%llu KB span, %llu bytes of it), frame %llu", kind, (unsigned long long)lo, (unsigned long long)hi,
         (unsigned long long)((hi - lo) >> 10), (unsigned long long)bytes, (unsigned long long)atomic_load(&g_cur_frame));
}
// 宿主写 / 解保护 [p, p + n) 所在的页：之前（begin）先把这些页上已被 CPU 写过的陈旧 GOB 记成 GPW_CPU，之后（end）给其余仍陈旧的重上保护、重取戳。
//   begin 与宿主写之间、宿主写与 end 之间游戏若写了同页，查不出（微秒级）
static void gpw_host_pages(const void *p, uint64_t n, int end) {
    if (!n || !atomic_load_explicit(&g_gpw_nblk, memory_order_relaxed)) return;
    const uintptr_t pg = nvn_dirty_page_size(), lo = (uintptr_t)p & ~(pg - 1), hi = ((uintptr_t)p + n + pg - 1) & ~(pg - 1);
    gpw_wc c = {1, 0, 0}; uintptr_t r0 = 0, r1 = 0; int any = 0;
    hl_mutex_lock(&g_gpw_mu);
    for (int pass = 0; pass < (end ? 2 : 1); pass++) {   // end：第一趟按页合段上保护，取戳，第二趟写戳
        const uint64_t st = pass ? nvn_dirty_now() : 0;
        for (uintptr_t q = lo; q < hi; q += pg) {
            int stale = 0;
            gpw_blk *b = NULL; uint64_t bk = UINT64_MAX;
            for (uint64_t g = q >> 9; g < (q + pg) >> 9; g++) {
                uint64_t k = g >> 9; unsigned i = (unsigned)(g & 511);
                if (k != bk) { bk = k; b = nvn_hm_get(&g_gpw, &k); }
                if (!b || !(b->bits[i >> 6] >> (i & 63) & 1) || !b->st[i] || b->st[i] == GPW_CPU) continue;
                if (!end) { gpw_cpu_wrote(&c, b, i, g); continue; }
                if (pass) b->st[i] = st; else stale = 1;
            }
            if (!end || pass) continue;
            if (stale && r1 == q) r1 = q + pg;
            else if (stale) { if (r1 > r0) nvn_dirty_protect((const void *)r0, r1 - r0); r0 = q; r1 = q + pg; any = 1; }
        }
        if (end && !pass) { if (r1 > r0) nvn_dirty_protect((const void *)r0, r1 - r0); if (!any) break; }
    }
    pthread_mutex_unlock(&g_gpw_mu);
}
static void gpw_host_write_begin(const void *p, uint64_t n) { gpw_host_pages(p, n, 0); }
static void gpw_host_write_end(const void *p, uint64_t n) { gpw_host_pages(p, n, 1); }
// The storage bytes of a texel rectangle of a level at GOB precision (tex_rect_bytes gives whole block rows; a block is 2^tileH GOBs stacked vertically): fn(lo, hi) per run
static void tex_rect_gobs(const tex_t *t, unsigned l, unsigned layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h, range_fn fn, void *u) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh); unsigned nl = t->d.levels ? t->d.levels : 1; if (!bpb || 64 % bpb || l >= nl) return;
    uint64_t ls = t->L.layer_size ? t->L.layer_size : t->L.size, a = (uint64_t)layer * ls + nvn_tex_level_offset(&t->d, l), e = l + 1 < nl ? (uint64_t)layer * ls + nvn_tex_level_offset(&t->d, l + 1) : (uint64_t)(layer + 1) * ls;
    unsigned th = 0, td = 0; nvn_tex_level_tiles(&t->d, l, &th, &td); uint32_t gobs = nvn_tex_level_gobs(&t->d, l);
    uint32_t lw = MAX(t->d.width >> l, 1u), lh = MAX(t->d.height >> l, 1u);
    if (!w || !h) { x = y = 0; w = lw; h = lh; }
    if (t->d.target == 2 || td || t->d.samples > 1 || !gobs || (x == 0 && y == 0 && w >= lw && h >= lh)) { fn(u, a, e); return; }
    uint64_t blk = 512ull << th, row = (uint64_t)gobs * blk; uint32_t cw = (uint32_t)(64 / bpb) * (uint32_t)bw, gh = 8u * (uint32_t)bh, rh = gh << th;
    for (uint32_t r = y / rh; r * rh < y + h; r++) {
        uint32_t y0 = MAX(y, r * rh) - r * rh, y1 = MIN(y + h, (r + 1) * rh) - r * rh, g0 = y0 / gh, g1 = (y1 + gh - 1) / gh;
        uint64_t c0 = x / cw, c1 = (x + w + cw - 1) / cw, rb = a + r * row;
        if (g0 == 0 && g1 == (1u << th)) { fn(u, rb + c0 * blk, MIN(e, rb + c1 * blk)); continue; }
        for (uint64_t c = c0; c < c1; c++) fn(u, rb + c * blk + g0 * 512ull, MIN(e, rb + c * blk + g1 * 512ull));
    }
}
// The other way at GOB precision: storage offsets [lo, hi) → texel rectangles fn(level, layer, x, y, w, h); a GOB touched in part counts whole. Whole level for the cases tex_rect_gobs takes whole
static void tex_bytes_gobs(const tex_t *t, uint64_t lo, uint64_t hi, rect_fn fn, void *u) {
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh); if (!bpb || 64 % bpb) return;
    unsigned layers = tex_layers(t), nl = t->d.levels ? t->d.levels : 1; uint64_t ls = t->L.layer_size ? t->L.layer_size : t->L.size;
    for (unsigned y = 0; y < layers; y++) for (unsigned l = 0; l < nl; l++) {
        uint64_t a = (uint64_t)y * ls + nvn_tex_level_offset(&t->d, l), e = l + 1 < nl ? (uint64_t)y * ls + nvn_tex_level_offset(&t->d, l + 1) : (uint64_t)(y + 1) * ls;
        if (hi <= a || lo >= e) continue;
        uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u); unsigned th = 0, td = 0; nvn_tex_level_tiles(&t->d, l, &th, &td); uint32_t gobs = nvn_tex_level_gobs(&t->d, l);
        if (t->d.target == 2 || td || t->d.samples > 1 || !gobs) { fn(u, l, y, 0, 0, w, h); continue; }
        uint64_t blk = 512ull << th, b0 = MAX(lo, a) - a, b1 = MIN(hi, e) - a; uint32_t cw = (uint32_t)(64 / bpb) * (uint32_t)bw, gh = 8u * (uint32_t)bh, rh = gh << th;
        uint64_t run_c = 0, run_n = 0, run_r = 0; uint32_t run_g0 = 0, run_g1 = 0;
        for (uint64_t B = b0 / blk; B * blk < b1; B++) {
            uint32_t g0 = (uint32_t)((MAX(b0, B * blk) - B * blk) / 512), g1 = (uint32_t)((MIN(b1, (B + 1) * blk) - B * blk + 511) / 512);
            uint64_t r = B / gobs, c = B % gobs;
            if (run_n && r == run_r && c == run_c + run_n && g0 == run_g0 && g1 == run_g1) { run_n++; continue; }
            if (run_n) { uint32_t rx = (uint32_t)(run_c * cw), ry = (uint32_t)(run_r * rh) + run_g0 * gh; if (rx < w && ry < h) fn(u, l, y, rx, ry, MIN((uint32_t)(run_n * cw), w - rx), MIN((run_g1 - run_g0) * gh, h - ry)); }
            run_c = c; run_n = 1; run_r = r; run_g0 = g0; run_g1 = g1;
        }
        if (run_n) { uint32_t rx = (uint32_t)(run_c * cw), ry = (uint32_t)(run_r * rh) + run_g0 * gh; if (rx < w && ry < h) fn(u, l, y, rx, ry, MIN((uint32_t)(run_n * cw), w - rx), MIN((run_g1 - run_g0) * gh, h - ry)); }
    }
}
// Which textures the GPU wrote (nvn_be_tex_gpu_owned asks): serial → its storage range, noted by gpw_mark. size 0 = written where the ledger keeps no GOBs (no pool, a virtual / sparse pool):
//   such a texture counts as GPU content for good. Dropped with the texture (gpw_forget)
typedef struct { const uint8_t *mem; uint64_t size; } gpw_own;
static nvn_hmap g_gpw_own = {.klen = 8};
static void gpw_own_note(const tex_t *t, uint64_t size) {   // under g_gpw_mu
    gpw_own *o = nvn_hm_get(&g_gpw_own, &t->serial);
    if (!o) { if (!(o = calloc(1, sizeof *o))) MDIE("GPU-written texture table allocation failed"); nvn_hm_put(&g_gpw_own, &t->serial, o); }
    o->mem = t->mem; o->size = size;
}
// 块压缩贴图的未压缩别名（11-06 无人深空：植物 / 晶体 / 树干表面彩虹噪点）。游戏在 GPU 上压缩程序生成的贴图：计算着色器 genmipmap_comp_compressbc1 / 5 / 7
//   往一张 RG32UI / RGBA32UI 图像里写，一个像素正好是一个 BC 块，每层一个图像视图；采样的是同一段存储上的 BC1 / BC5 / BC7 贴图。Switch 上两者就是同一段内存，这里是两张
//   Metal 贴图：BC 贴图拿的是游戏内存里的旧字节（tex_cpu_content 把它当 CPU 写过的），解出来是噪点。按 Ryujinx 贴图缓存「格式不同、可按字节拷的重叠贴图」的做法：
//   ① 写：未压缩贴图被 GPU 写过（gpw_mark：附件、图像写、拷贝 / 清除目的）时，若它的像素字节数可能等于某种块的字节数（8 / 16），按存储地址记下这一层的写入代数和写它的贴图（g_bcal）；
//   ② 读：BC 贴图解析时（tex_mtl），同 pool、同偏移、每层块数一致、像素字节 = 块字节、块高一致的写入里，比它已同步的代数新的层，按层「未压缩贴图 → 缓冲 → BC 贴图」逐字节拷过来
//      （bcal_sync，与 bcrt_flush 同一手法，在命令顺序里排在那次写之后）；游戏内存在那之后被 CPU 改写过的层（gpw_stale 认为已不陈旧）不拷，以 CPU 的为准；
//   ③ 有 BC 贴图解析过的存储（g_bcal_seen，不论那时有没有写过）再被写时 g_ser_gen 前进，贴图编号的视图缓存走慢路径重新解析，增量同步；
//      tex_cpu_content 不再把这种存储上的 BC 贴图当 CPU 写过的。
//   热路径（11-06 维护者审）：tex_mtl 每帧几千次解析 BC 贴图、gpw_mark 每遍都记 RGBA16F 之类的写，常规情形都不加全局锁：
//   写侧按存储地址的直接映射缓存（g_bcal_wc）找到记账，同一写入者、同一形状只原子地记代数；解析侧「这段存储登记过」「这里没记账」「这张已同步到最新」各一个无锁判定，
//   只在第一次、或真有新写时走 g_bcal_mu 下的慢路。
enum { BCAL_C = 4096 };   // 直接映射缓存的槽数（存储地址按 GOB 取散列；撞槽只是多走一次慢路）
typedef struct bcal_e {
    uint64_t key;                        // 存储地址（0 = 空闲，在 g_bcal_free 里）
    _Atomic uint64_t seq;                // w 的顺序锁：奇数 = 正在改（慢路，g_bcal_mu 下）
    tex_t w; const pool_t *wpool; uint64_t wshape;   // 最近一次写它的贴图（描述 + 存储）与形状键；写入者序号另存 wser
    _Atomic uint64_t wser, lgen[16], maxgen;          // 各层最近一次写的代数（0 = 没写过）、其中最大的
    _Atomic int seen;                    // 这段存储上解析过 BC 贴图：再写时 g_ser_gen 前进（③）
    _Atomic uint64_t s_ser, s_gen; const void *_Atomic s_r;   // 最近一次同步：哪张 BC 贴图、同步到的代数、它当时解析成的 Metal 贴图（无锁的「已是最新」判定）
    _Atomic uint64_t wfence;             // 写入者最近一次写时的提交号（g_fence + 1）：之后别的贴图 GPU 写过这段存储，字节就不是它的了（bcal_sweep_overwritten）
    void *wtex;                          // 写入者的 Metal 贴图（CFBridgingRetain，g_bcal_mu 下换）：游戏画完就把那张未压缩贴图 Finalize 了，字节只在 GPU 上，按序号 / 共享表都取不到时从这里拷
                                         //   （11-13 #951：菜单缩略图 320×270 写完即释放，BC 贴图读成全黑）
    struct bcal_e *next_free;
} bcal_e;
typedef struct { const void *dst; uint64_t lgen[16]; } bcal_s;   // 一张 BC 贴图已同步到的各层代数：目标 Metal 贴图变了（整张重新上传）就从头来
static nvn_hmap g_bcal = {.klen = 8}, g_bcal_sync = {.klen = 8}, g_bcal_seen = {.klen = 8};   // 存储地址 → bcal_e *；BC 贴图序号 → bcal_s *；解析过 BC 贴图的存储地址 → 它的内存池（都在 g_bcal_mu 下）
static pthread_mutex_t g_bcal_mu = PTHREAD_MUTEX_INITIALIZER; static _Atomic uint64_t g_bcal_n, g_bcal_gen, g_bcal_cgen; static uint64_t g_bcal_copies; static bcal_e *g_bcal_free;
static bcal_e *_Atomic g_bcal_wc[BCAL_C];          // 存储地址 → 记账（正向缓存；以 key 核对）
static _Atomic uint64_t g_bcal_neg[BCAL_C], g_bcal_seen_c[BCAL_C];   // 「这里没记账」：地址 | 建账代数 << 48（建了新账就整体失效）；「登记过」：地址
static int g_bcal_off;   // 单测负对照：关掉同步
static inline unsigned bcal_h(uint64_t k) { return (unsigned)(((k >> 9) * 0x9E3779B97F4A7C15ull) >> 52) & (BCAL_C - 1); }
static inline uint64_t bcal_shape(const tex_t *t) { return (uint64_t)(t->d.format & 0xff) | (uint64_t)(t->d.width & 0xffff) << 8 | (uint64_t)(t->d.height & 0xffff) << 24 | (uint64_t)(t->d.levels & 31) << 40 | (uint64_t)(t->L.tileH & 7) << 45; }
static int bcal_writer(const tex_t *t) {
    int bw = 1, bh = 1, b = t->mem && !fmt_compressed(t->d.format) ? nvn_fmt_bpb(t->d.format, &bw, &bh) : 0;
    return (b == 8 || b == 16) && bw == 1 && bh == 1 && t->d.target == NVN_TEXTURE_TARGET_2D && t->d.samples <= 1 && t->d.levels <= 16;
}
static id<MTLTexture> bcal_src(const tex_t *w);
static void bcal_note(const tex_t *t, unsigned level) {
    if (g_bcal_off || level >= 16 || !bcal_writer(t)) return;
    uint64_t k = (uint64_t)(uintptr_t)t->mem, sh = bcal_shape(t); unsigned h = bcal_h(k);
    bcal_e *e = atomic_load_explicit(&g_bcal_wc[h], memory_order_acquire);
    if (!e || e->key != k || atomic_load_explicit(&e->wser, memory_order_relaxed) != t->serial || e->wshape != sh || e->wpool != t->pool) {   // 慢路：新存储、换写入者或换形状
        hl_mutex_lock(&g_bcal_mu);
        if (!(e = nvn_hm_get(&g_bcal, &k))) {
            if ((e = g_bcal_free)) { g_bcal_free = e->next_free; memset(e, 0, sizeof *e); } else if (!(e = calloc(1, sizeof *e))) MDIE("block-compressed alias table allocation failed");
            e->key = k; nvn_hm_put(&g_bcal, &k, e); atomic_fetch_add(&g_bcal_n, 1); atomic_fetch_add(&g_bcal_cgen, 1);
            atomic_store(&e->seen, nvn_hm_get(&g_bcal_seen, &k) != NULL);
        }
        if (e->wser && (e->wpool != t->pool || e->wshape != sh)) { for (int l = 0; l < 16; l++) atomic_store(&e->lgen[l], 0); }   // 另一种形状占了这段存储：之前各层的写不再按它的形状算
        atomic_fetch_add(&e->seq, 1); e->w = *t; e->wpool = t->pool; e->wshape = sh; atomic_store(&e->wser, t->serial); atomic_fetch_add(&e->seq, 1);
        { id<MTLTexture> m = bcal_src(t); void *old = e->wtex; e->wtex = m ? (void *)CFBridgingRetain(m) : NULL; if (old) CFRelease(old); }   // 换写入者：留住新的那张
        atomic_store_explicit(&g_bcal_wc[h], e, memory_order_release);
        pthread_mutex_unlock(&g_bcal_mu);
    }
    uint64_t g = atomic_fetch_add(&g_bcal_gen, 1) + 1; atomic_store(&e->lgen[level], g); atomic_store(&e->maxgen, g); atomic_store_explicit(&e->wfence, g_fence + 1, memory_order_relaxed);
    if (atomic_load_explicit(&e->seen, memory_order_relaxed)) { hl_mutex_lock(&g_smu); g_ser_gen++; pthread_mutex_unlock(&g_smu); }   // ③ 已解析过的 BC 贴图从视图缓存的慢路径重新解析
}
static void bcal_snap(bcal_e *e, tex_t *w, uint64_t lgen[16]) {   // 顺序锁下取写入者描述与各层代数
    for (;;) { uint64_t s1 = atomic_load(&e->seq); if (s1 & 1) continue; *w = e->w; for (int l = 0; l < 16; l++) lgen[l] = atomic_load(&e->lgen[l]); if (atomic_load(&e->seq) == s1) return; }
}
// 写 w 的第 l 层能不能按字节当成 BC 贴图 t 的第 l 层：同 pool、同存储、像素字节 = 块字节、块高一致、这一层的块数一致
static int bcal_level_ok(const tex_t *w, const tex_t *t, unsigned l) {
    int bw = 1, bh = 1, b = nvn_fmt_bpb(t->d.format, &bw, &bh), uw = 1, uh = 1, ub = nvn_fmt_bpb(w->d.format, &uw, &uh);
    if (!b || b != ub || bw < 2 || w->pool != t->pool || w->mem != t->mem || w->L.tileH != t->L.tileH || w->d.target != t->d.target) return 0;
    if (l >= (w->d.levels ? w->d.levels : 1) || l >= (t->d.levels ? t->d.levels : 1)) return 0;
    uint32_t tw = (MAX(t->d.width >> l, 1u) + (uint32_t)bw - 1) / (uint32_t)bw, th = (MAX(t->d.height >> l, 1u) + (uint32_t)bh - 1) / (uint32_t)bh;
    return l ? tw == MAX(w->d.width >> l, 1u) && th == MAX(w->d.height >> l, 1u) : tw == w->d.width && th == w->d.height;
}
static int gpw_stale(const uint8_t *mem, uint64_t size, uint64_t **runs, uint64_t *bytes);
static int gpw_stale_land(const uint8_t *mem, uint64_t size, uint64_t **runs, uint64_t *bytes);   // the stale runs a landing may write (see GPW_CPU)
// t（块压缩）的存储有可按字节同步过来、且之后没被 CPU 改写的 GPU 写（tex_cpu_content）：CPU 后来写进的（游戏把这段存储换给了从文件读的贴图）照旧按 CPU 写过的上传
static int bcal_has(const tex_t *t) {
    if (!atomic_load_explicit(&g_bcal_n, memory_order_relaxed) || !t->mem || !fmt_compressed(t->d.format)) return 0;
    uint64_t k = (uint64_t)(uintptr_t)t->mem; int r = 0;
    hl_mutex_lock(&g_bcal_mu); bcal_e *e = nvn_hm_get(&g_bcal, &k);
    if (e) { tex_t w; uint64_t lg[16]; bcal_snap(e, &w, lg); for (unsigned l = 0; l < 16 && !r; l++) r = lg[l] && bcal_level_ok(&w, t, l); }
    pthread_mutex_unlock(&g_bcal_mu);
    if (r) { uint64_t *runs = NULL, bytes = 0; gpw_stale(t->mem, t->L.size, &runs, &bytes); free(runs); r = bytes != 0; }
    return r;
}
static void bcal_drop_pool(const void *pool) {   // 内存池 Finalize：这段存储上的记账作废（记账进空闲表复用，不释放：无锁读者手里的指针按 key 核对）
    hl_mutex_lock(&g_bcal_mu);
    for (uint32_t i = 0; i < g_bcal.cap;) { bcal_e *e = nvn_hm_val_at(&g_bcal, i); uint64_t k; memcpy(&k, nvn_hm_key_at_c(&g_bcal, i), 8);
        if (e && (const void *)e->wpool == pool) { nvn_hm_del(&g_bcal, &k); if (e->wtex) { CFRelease(e->wtex); e->wtex = NULL; } e->key = 0; e->next_free = g_bcal_free; g_bcal_free = e; atomic_fetch_sub(&g_bcal_n, 1); } else i++; }
    for (uint32_t i = 0; i < g_bcal_seen.cap;) { uint64_t k; memcpy(&k, nvn_hm_key_at_c(&g_bcal_seen, i), 8);
        if (nvn_hm_val_at(&g_bcal_seen, i) == pool) nvn_hm_del(&g_bcal_seen, &k); else i++; }
    for (unsigned h = 0; h < BCAL_C; h++) { atomic_store(&g_bcal_wc[h], NULL); atomic_store(&g_bcal_neg[h], 0); atomic_store(&g_bcal_seen_c[h], 0); }
    atomic_fetch_add(&g_bcal_cgen, 1);
    pthread_mutex_unlock(&g_bcal_mu);
}
// 记账留住的写入者贴图只在它的字节还在这段存储上时有用：别的贴图在它最后一次写之后 GPU 写过这段存储（与存储接管 alias_take_over 同一判据），
//   字节已不是它的，放掉贴图、这一项的各层写入作废（BC 贴图照常按游戏内存取）。不放的话，每帧换尺寸、换位置的渲染目标一张张被这里留住，
//   直到内存池释放才走：11-14 Duo 长局 18 分钟实占 1.3 → 7.9 GB、图形内存压缩部分 74 → 3960 MB 后被系统杀。提交末尾每 16 次扫一遍；先 g_bcal_mu 后 g_smu（与 bcal_note 同序）
static uint64_t g_bcal_dropped, g_bcal_dropped_b, g_bcal_dropped_live, g_bcal_dropped_alias;   // live：放掉时仍被序号 / 定稿 / 共享存储表点名，只放引用的；alias：连同共享存储表里过期的同键一项一起摘掉的
static void bcal_sweep_overwritten(void) {
    if (!atomic_load_explicit(&g_bcal_n, memory_order_relaxed) || (g_fence & 15)) return;
    void **drop = NULL; uint8_t *live = NULL; uint32_t nd = 0, cap = 0;
    hl_mutex_lock(&g_bcal_mu); hl_mutex_lock(&g_smu);
    for (uint32_t i = 0; i < g_bcal.cap; i++) { bcal_e *e = nvn_hm_val_at(&g_bcal, i); if (!e || !e->wtex) continue;
        alias_key k; alias_key_of(&k, &e->w); nvn_texlayout L; nvn_tex_layout(&e->w.d, &L);
        if (!L.size || !alias_overwritten(&k, k.off, k.off + (int64_t)L.size, atomic_load_explicit(&e->wfence, memory_order_relaxed))) continue;
        if (nd == cap) { uint32_t c = cap ? 2 * cap : 64; void **q = realloc(drop, c * sizeof *q); if (!q) break; drop = q; uint8_t *lq = realloc(live, c); if (!lq) break; live = lq; cap = c; }
        // #1220：别名表只放掉自己那份引用。写入贴图常常仍是某个序号 / 定稿记录 / 共享存储表的现行贴图（之后照样被取用、绑定）：那时只能 unref，
        //   留在驻留集；原先一律 defer_obj_release，GPU 做完那次提交就出驻留集，之后的绘制读它 → 缺页 / 挂死（诊断开关实测同一张贴图退役后又被取用上百次）。
        //   没有别处点名的照旧退役（11-14 长局内存涨到被系统杀的那条修复不变）
        id wo = (__bridge id)e->wtex; live[nd] = (uint8_t)(serial_holds(&g_by_serial, wo) || serial_holds(&g_ghost, wo) || serial_holds(&g_ghost_active, wo));
        //   共享存储表同一个键上挂的就是它：这一项也过期了（同存储接管 alias_take_over 的判据：字节已被别的贴图写过），一并摘掉（下次同描述的贴图按游戏内存新建）；
        //   挂在别的键上的照样算被点名、只放引用
        if (!live[nd] && nvn_hm_get(&g_alias, &k) == e->wtex) {
            void *old = alias_del_locked(&k);
            if (old) CFRelease(old); g_ser_gen++; g_bcal_dropped_alias++;   // 引用在 drop 里还有一份（下面 defer_obj_release 等那次提交做完才放）
        } else if (!live[nd]) live[nd] = (uint8_t)serial_holds(&g_alias, wo);
        drop[nd++] = e->wtex; e->wtex = NULL;
        atomic_fetch_add(&e->seq, 1); for (int l = 0; l < 16; l++) atomic_store(&e->lgen[l], 0); atomic_fetch_add(&e->seq, 1); }
    pthread_mutex_unlock(&g_smu); pthread_mutex_unlock(&g_bcal_mu);
    for (uint32_t i = 0; i < nd; i++) { id<MTLTexture> w = CFBridgingRelease(drop[i]); g_bcal_dropped++; g_bcal_dropped_b += w.allocatedSize;
        if (live[i]) { g_bcal_dropped_live++; defer_obj_unref(w); } else defer_obj_release(w); }   // GPU 可能还在用：做完再放（还被点名的只放引用）
    free(drop); free(live);
}
static void bcal_forget(uint64_t serial) {   // BC 贴图对象没了：它的同步记录作废
    if (!atomic_load(&g_bcal_n)) return;
    hl_mutex_lock(&g_bcal_mu); bcal_s *s = nvn_hm_get(&g_bcal_sync, &serial); if (s) { nvn_hm_del(&g_bcal_sync, &serial); free(s); } pthread_mutex_unlock(&g_bcal_mu);
}
// Note a GPU write to texel rectangle (x, y, w, h) of layers [layer0, layer0 + nlayers) of `level` (w / h 0 = the whole level). Only once its Metal texture exists (no Metal texture: nothing
// was written, and its own initial content is still to be taken). A whole-subresource mark is not repeated until a GOB turns current somewhere (g_gpw_gen)
static void gpw_mark(const tex_t *t, unsigned level, unsigned layer0, unsigned nlayers, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (!t || !t->serial || !t->mem || !t->L.size || t->d.target == NVN_TEXTURE_TARGET_BUFFER || (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return;
    id cur = tex_get(t->serial);
    if (cur == nil) return;
    // A packaged texture written by the GPU holds live GPU-baked content over its storage; register it in g_alias so a later non-packaged texture object rebuilt over the same storage resolves to it instead of a zero-filled texture (#674)
    if ([cur isKindOfClass:[NvPkg class]]) {
        NvPkg *pk = cur;
        id<MTLTexture> mt = pk->view ? nil : pk->tex;
        if (mt && !pk->sparse && t->pool && !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) {
            alias_key ak; alias_key_of(&ak, t);
            hl_mutex_lock(&g_smu);
            __unsafe_unretained id ex = hm_get_id(&g_alias, &ak);
            if (!ex) {   // only an empty key: another texture under it is someone's (replacing it here released it at once, outside the deferred retirement)
                alias_take_over(&ak);
                alias_put_locked(&ak, mt);
                pk->tex_shared = 1; ex = mt;
            }
            if (ex == mt) { nvn_hm_put(&g_alias_seen, &ak, (void *)(uintptr_t)(g_fence + 1)); nvn_hm_put(&g_alias_wrote, &ak, (void *)(uintptr_t)(g_fence + 1)); }
            pthread_mutex_unlock(&g_smu);
        }
    }
    alias_note_write(t);   // its storage's earlier tenants are overwritten (alias_overwritten)
    bcal_note(t, level);   // a block-compressed texture over the same storage reads these bytes (g_bcal)
    if (!t->pool || (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || nvn_sparse_pool(t->pool)) { hl_mutex_lock(&g_gpw_mu); gpw_own_note(t, 0); pthread_mutex_unlock(&g_gpw_mu); return; }   // a virtual pool's pages may be unmapped (and its fills are left out)
    unsigned layers = tex_layers(t), nl = t->d.levels ? t->d.levels : 1; if (!nlayers) nlayers = 1; if (t->d.target == 2) { layer0 = 0; nlayers = 1; }
    if (level >= nl || layer0 >= layers) return; if (layer0 + nlayers > layers) nlayers = layers - layer0;
    uint32_t lw = MAX(t->d.width >> level, 1u), lh = MAX(t->d.height >> level, 1u); int whole = !w || !h || (x == 0 && y == 0 && w >= lw && h >= lh);
    hl_mutex_lock(&g_gpw_mu); gpw_own_note(t, t->L.size);
    gpw_dd *dd = whole ? nvn_hm_get(&g_gpw_ser, &t->serial) : NULL;
    if (whole && !dd && (dd = calloc(1, sizeof *dd + ((size_t)nl * layers + 63) / 64 * 8))) { dd->n = nl * layers; nvn_hm_put(&g_gpw_ser, &t->serial, dd); }
    if (dd && dd->gen != g_gpw_gen) { memset(dd->bits, 0, (dd->n + 63) / 64 * 8); dd->gen = g_gpw_gen; }
    for (unsigned k = layer0; k < layer0 + nlayers; k++) {
        unsigned bi = level * layers + k;
        if (dd && bi < dd->n && (dd->bits[bi >> 6] >> (bi & 63) & 1)) continue;
        tex_rect_gobs(t, level, k, x, y, w, h, gpw_add, (void *)t->mem);
        if (dd && bi < dd->n) dd->bits[bi >> 6] |= 1ull << (bi & 63);
    }
    pthread_mutex_unlock(&g_gpw_mu);
}
// A texture read through a virtual pool's page table (vpkg in tex_mtl_: no use flags) that the GPU draws into or stores to: what was drawn is only in its own Metal texture, and the same
//   storage's other descriptors must read it (#2382, 01007EF00011E000's hero path: target and sampled texture both without flags, each with its own swizzle). It stops being an NvPkg and
//   becomes the sharing table's texture, as the target of a pool's first GPU write does (cpu_unc_drop); vpkg_gpu_shared then gives it to every descriptor of the storage while no page
//   behind it changed, and after a change both read their pages again. The last texture written is the table's: an earlier one under the key holds what the pages held before
static int tex_cpu_written(uint64_t serial);
static id<MTLTexture> vpkg_gpu_written(const tex_t *t) {   // → the table's texture when t is read through the page table (see vpkg_note_writer), else nil
    if (!t || !t->serial || !t->mem || !t->pool || !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || t->has_layout || t->d.target == NVN_TEXTURE_TARGET_BUFFER
        || (t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return nil;
    id cur = tex_get(t->serial); NvPkg *pk = [cur isKindOfClass:[NvPkg class]] ? cur : nil; id<MTLTexture> mt = nil;
    if (pk) { if (pk->sparse && !pk->stex && !pk->view && !tex_cpu_written(t->serial)) mt = pk->tex; }
    else if ([cur conformsToProtocol:@protocol(MTLTexture)] && !((id<MTLTexture>)cur).parentTexture) mt = cur;
    if (!mt) return nil;
    id<MTLTexture> mine = (t->d.flags & (NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_IMAGE)) ? nil : mt;
    alias_key ak; alias_key_of(&ak, t);
    hl_mutex_lock(&g_smu);
    __unsafe_unretained id ex = hm_get_id(&g_alias, &ak);
    if (!pk && (!ex || ex == mt)) { pthread_mutex_unlock(&g_smu); return ex ? mine : nil; }   // a GPU texture that is the table's already (or not in it at all)
    if (ex != mt) {
        if (ex) {
            id o = CFBridgingRelease(alias_del_locked(&ak));
            alias_release_locked(o);
        }
        alias_take_over(&ak);
        alias_put_locked(&ak, mt);
    }
    nvn_hm_put(&g_alias_seen, &ak, (void *)(uintptr_t)(g_fence + 1));
    if (pk) { rev_pkg_rebind_locked(pk, mt, nil); pk->tex = nil; tex_put_locked(t->serial, mt); }
    pthread_mutex_unlock(&g_smu);
    static _Atomic uint64_t nl; if (pk && atomic_fetch_add(&nl, 1) < 4) MLOG("texture ser=%llu %ux%u format %#x read through a virtual pool's page table: the GPU writes it, shared with its storage's other descriptors (#2382)",
                                                                           (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format);
    return mine;
}
// The writer itself resolved in this check period before it drew: it keeps its texture until the period ends, as an NvPkg does (a CPU write next to it on the same page must not replace
//   a target earlier draws wrote, t_nvn_pkg_epoch). After gpw_mark, whose record may have moved g_vpw_fresh
static void vpkg_note_writer(const tex_t *t, id<MTLTexture> mt) {
    uint64_t g = nvn_sparse_gen(), st = nvn_dirty_now();
    hl_mutex_lock(&g_smu);
    vpsh_rec *r = nvn_hm_get(&g_vpsh, &t->serial);
    if (!r) { if (!(r = calloc(1, sizeof *r))) MDIE("virtual-pool shared texture table allocation failed"); nvn_hm_put(&g_vpsh, &t->serial, r); atomic_fetch_add(&g_vpsh_n, 1); }
    *r = (vpsh_rec){t->pool, (uint64_t)(uintptr_t)t->mem, t->L.size, g, st, (__bridge const void *)mt, g_cb && on_sub_thread() ? g_pkg_epoch : 0, g_vpw_fresh};
    pthread_mutex_unlock(&g_smu);
}
static void gpw_mark_view(const tex_t *t, const view_t *v, int hv, int all_layers) {   // an attachment / image through its view: its base level, its first layer (all_layers: every layer it has)
    unsigned lv = hv && v->set_levels ? v->base_level : 0, l0 = hv && v->set_layers ? v->min_layer : 0, n = all_layers ? (hv && v->set_layers && v->nlayers ? v->nlayers : tex_layers(t) - MIN(l0, tex_layers(t))) : 1;
    // Render / image writes must also protect an existing NvPkg's GPU pages from a later partial CPU update.
    // The global stale-byte ledger alone is only consulted when storage first becomes packaged (carry_gpu).
    id<MTLTexture> vw = vpkg_gpu_written(t);
    pkg_gpu_wrote(t, lv, l0, n, 0, 0, 0, 0);
    if (vw) vpkg_note_writer(t, vw);
}
static void gpw_forget(uint64_t serial) {   // the texture is gone: its bytes stay as they are (a later texture over that memory checks the GOBs, not the serial)
    bcal_forget(serial);
    hl_mutex_lock(&g_gpw_mu); gpw_dd *dd = nvn_hm_get(&g_gpw_ser, &serial); if (dd) { nvn_hm_del(&g_gpw_ser, &serial); free(dd); }
    gpw_own *o = nvn_hm_get(&g_gpw_own, &serial); if (o) { nvn_hm_del(&g_gpw_own, &serial); free(o); } pthread_mutex_unlock(&g_gpw_mu);
}
// 异步回写在提交线程先判是否可能有脏块。按记账位图取保守范围，
// 不碰客体页，也不改标记。CPU 后写的字节仍由 land_finish 的 gpw_stale 逐块排除。
static int gpw_bounds(const uint8_t *mem, uint64_t size, uint64_t *begin, uint64_t *end) {
    uint64_t a = (uintptr_t)mem;
    if (!size || size > UINT64_MAX - a || !atomic_load_explicit(&g_gpw_nblk, memory_order_relaxed)) return 0;
    uint64_t first = UINT64_MAX, last = 0;
    hl_mutex_lock(&g_gpw_mu);
    for (uint64_t g = a >> 9, ge = ((a + size - 1) >> 9) + 1; g < ge;) {
        uint64_t key = g >> 9, stop = MIN(ge, (key + 1) << 9);
        const gpw_blk *b = nvn_hm_get(&g_gpw, &key);
        if (b) {
            unsigned lo = g & 511, hi = (stop - 1) & 511;
            for (unsigned w = lo >> 6; w <= (hi >> 6); w++) {
                uint64_t bits = b->bits[w];
                if (w == (lo >> 6)) bits &= UINT64_MAX << (lo & 63);
                if (w == (hi >> 6)) bits &= UINT64_MAX >> (63 - (hi & 63));
                if (!bits) continue;
                uint64_t base = (key << 9) + w * 64;
                if (first == UINT64_MAX) first = base + __builtin_ctzll(bits);
                last = base + 63 - __builtin_clzll(bits);
            }
        }
        g = stop;
    }
    pthread_mutex_unlock(&g_gpw_mu);
    if (first == UINT64_MAX) return 0;
    *begin = MAX(first << 9, a) - a;
    *end = MIN((last << 9) | 511, a + size - 1) - a + 1;
    return 1;
}

// The stale runs of [mem, mem + size) as offsets (malloc'd pairs, the caller frees), after dropping GOBs whose bytes changed since they were marked (current again); returns the run count, *bytes their total
static void gpw_remark(uint64_t lo, uint64_t n) {   // [lo, lo + n) 刚落进一份内容，但还有更新的 GPU 写在后面：仍记过期，比对用的哈希换成现在的字节（不换会被当成 CPU 改过而销账）
    hl_mutex_lock(&g_gpw_mu); gob_win w = gob_win_new();
    for (uint64_t g = lo >> 9, ge = (lo + n + 511) >> 9; g < ge; g++) { uint64_t k = g >> 9; gpw_blk *b = nvn_hm_get(&g_gpw, &k); if (!b) { g = (k << 9) + 511; continue; }
        unsigned i = (unsigned)(g & 511); if (b->bits[i >> 6] >> (i & 63) & 1) b->h[i] = gob_hash_w(&w, g, ge); }
    pthread_mutex_unlock(&g_gpw_mu);
}
// 保护窗口只问还有没有陈旧内容（first 非空），核实一块就够了。查过但内容已变的块照常销账，
// 没找到仍须查完整段。实际回写仍枚举全部区间、核对写戳（land），不使用 first。
static int gpw_stale_x(const uint8_t *mem, uint64_t size, uint64_t **runs, uint64_t *bytes, int land, uintptr_t *first) {
    uint64_t a = (uintptr_t)mem, e = a + size, *r = NULL; int n = 0, cap = 0;
    if (!first) { *runs = NULL; *bytes = 0; }
    if (!size || e < a || !atomic_load_explicit(&g_gpw_nblk, memory_order_relaxed)) return 0;
    hl_mutex_lock(&g_gpw_mu); gob_win w = gob_win_new(); gpw_wc c = {1, 0, 0};
    for (uint64_t g = a >> 9, ge = ((e - 1) >> 9) + 1; g < ge;) {
        uint64_t k = g >> 9, stop = MIN(ge, (k + 1) << 9);
        gpw_blk *b = nvn_hm_get(&g_gpw, &k);
        if (!b) { g = stop; continue; }
        unsigned removed = 0;
        for (; g < stop; g++) {
            unsigned i = (unsigned)(g & 511);
            uint64_t mask = 1ull << (i & 63);
            if (!(b->bits[i >> 6] & mask)) continue;
            if (land && gpw_cpu_wrote(&c, b, i, g)) continue;   // 仍陈旧（Metal 贴图里的是 GPU 内容），但这段游戏已写过：不落
            // 只问有无时，首个候选先按一块查询页状态。块已变才按原窗口批量查后续页。
            if (gob_hash_w(&w, g, first && !removed ? g + 1 : ge) != b->h[i]) {
                b->bits[i >> 6] &= ~mask;
                removed++;
                continue;
            }
            if (first) {
                *first = MAX(g << 9, a);
                gpw_removed(k, b, removed);
                pthread_mutex_unlock(&g_gpw_mu);
                return 1;
            }
            uint64_t lo = MAX(g << 9, a) - a, hi = MIN((g + 1) << 9, e) - a;
            if (n && r[2 * n - 1] == lo) r[2 * n - 1] = hi;
            else { if (n == cap) { cap = cap ? cap * 2 : 16; if (!(r = realloc(r, (size_t)cap * 2 * sizeof *r))) MDIE("stale run list allocation failed"); } r[2 * n] = lo; r[2 * n + 1] = hi; n++; }
            *bytes += hi - lo;
        }
        gpw_removed(k, b, removed);
    }
    pthread_mutex_unlock(&g_gpw_mu);
    if (!first) *runs = r;
    return n;
}
static int gpw_stale(const uint8_t *mem, uint64_t size, uint64_t **runs, uint64_t *bytes) { return gpw_stale_x(mem, size, runs, bytes, 0, NULL); }
static int gpw_stale_land(const uint8_t *mem, uint64_t size, uint64_t **runs, uint64_t *bytes) { return gpw_stale_x(mem, size, runs, bytes, 1, NULL); }
static int gpw_any_stale(const uint8_t *mem, uint64_t size) {
    uintptr_t first;
    return gpw_stale_x(mem, size, NULL, NULL, 0, &first);
}
// A texture's content is in the guest's bit order (what its packed-format swizzle is for, nvn_fmt_to_mtl): built on the pool buffer (tex_linear), packaged (NvPkg), or holding only
//   what was taken from its storage — no GPU write on record over its bytes (the write ledger, gpw_stale). Anything the GPU wrote into it is in Metal's order
static int tex_guest_order(const tex_t *t, id<MTLTexture> base) {
    if (base.buffer || [tex_get(t->serial) isKindOfClass:[NvPkg class]]) return 1;
    if (!t->mem || !t->L.size) return 0;
    uint64_t *runs = NULL, b = 0; int n = gpw_stale(t->mem, t->L.size, &runs, &b); free(runs);
    return n == 0;
}
// Whether the storage of a floating-point texture holds an Inf / NaN (stops at the first; other formats: 0). Splatoon 3 (10-28, test device 1 and the Mac): at the plaza switch the game
// frees its lobby pools and builds a 256×256 R11G11B10F cube map array (13 cubes, 6 levels) for its reflections over that memory; what the CPU had left there gave it 0.30–1.60 M
// Inf / NaN of 6.87 M. Every level and face is drawn over that same frame, and still the exposure locked white: 25 runs on the Mac, all 15 that locked had that fill, none of the 10
// that did not (the array landed on fresh memory, all zero). Bytes earlier GPU textures covered are left out by gpw_stale already; these no texture had ever covered.
// No finite float image data holds these encodings, so such storage is not taken as initial content (DM_NVN_NONFINITE_FILL=1 takes it as before, A/B only)
static int fill_nonfinite(const tex_t *t, const uint8_t *p, uint64_t len, id<MTLTexture> mt) {   // p: the bytes the fill would take (the storage up to tex_rd_size, or its copy with the stale runs zeroed); len: how many
    int pf = (int)mt.pixelFormat; uint64_t n; (void)t;
    if (pf == MTLPixelFormatRG11B10Float) { n = len / 4; for (uint64_t i = 0; i < n; i++) { uint32_t v; memcpy(&v, p + i * 4, 4); if (((v >> 6) & 31) == 31 || ((v >> 17) & 31) == 31 || ((v >> 27) & 31) == 31) return 1; } }
    else if (pf == MTLPixelFormatRGBA16Float || pf == MTLPixelFormatRG16Float || pf == MTLPixelFormatR16Float) { n = len / 2; for (uint64_t i = 0; i < n; i++) { uint16_t v; memcpy(&v, p + i * 2, 2); if (((v >> 10) & 31) == 31) return 1; } }
    else if (pf == MTLPixelFormatRGBA32Float || pf == MTLPixelFormatRG32Float || pf == MTLPixelFormatR32Float) { n = len / 4; for (uint64_t i = 0; i < n; i++) { uint32_t v; memcpy(&v, p + i * 4, 4); if (((v >> 23) & 255) == 255) return 1; } }
    return 0;
}
#include "nvn_texture_storage.inc"
// #674: write back GPU-written unreferenced shared textures queued by alias_orph_evict (why=2) to their guest pool storage before releasing the Metal texture,
//   so rebuilding a texture over the same untouched storage (e.g. cached terrain normal maps) reloads the GPU-computed content instead of all zeros, while still
//   releasing the Metal texture under low-VA pressure (#357).
// scaled_ok (gpu_land only): a storage at another size (internal resolution S2A_RES_SCALE, RS_SCALED) counts too when rs_read_down can draw it back to the game's size
//   (2D / 2D array, colour formats it samples: not integer / depth / block-compressed); the eviction writeback (alias_wb) reads by blit and still takes the game's size only
static int fmt_int_or_ds(MTLPixelFormat f);
static int alias_wb_eligible(const alias_key *k, id o, int scaled_ok) {
    if (!k || !o || ![o conformsToProtocol:@protocol(MTLTexture)]) return 0;
    id<MTLTexture> mt = o;
    if (k->d.samples > 1 || k->d.target == NVN_TEXTURE_TARGET_BUFFER || (k->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET))) return 0;
    const int scaled = rs_state(mt) == RS_SCALED;
    if (mtl_fmt_depth(mt.pixelFormat) || (scaled && (!scaled_ok || k->d.target == NVN_TEXTURE_TARGET_3D || fmt_int_or_ds(mt.pixelFormat) || !(mt.usage & MTLTextureUsageShaderRead)))) return 0;
    uint32_t upf; int ubpp;
    if (fmt_unpack(k->d.format, &upf, &ubpp)) return 0;
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(k->d.format, &bw, &bh);
    if (!bpb) return 0;
    if (bw == 1 && bh == 1 && (int)mtl_pf_bytes(mt.pixelFormat) != bpb) return 0;
    const pool_t *p = (const pool_t *)(uintptr_t)k->pool;
    if (!p || !p->mem || (p->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || nvn_sparse_pool(p) || k->off < 0) return 0;
    if ((p->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) && (k->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE)) return 0;
    nvn_texlayout L; nvn_tex_layout(&k->d, &L);
    if (!L.size || (uint64_t)k->off + L.size > p->size) return 0;
    unsigned nl = k->d.levels ? k->d.levels : 1;
    if (scaled ? (rs_cw(mt) != k->d.width || rs_ch(mt) != k->d.height || bw != 1 || bh != 1) : (mt.width != k->d.width || mt.height != k->d.height)) return 0;
    if (mt.mipmapLevelCount < nl || mt.arrayLength < L.layers) return 0;
    return 1;
}
// Order and cost (review on #2046): the evicted texture was GPU-written, and the writes may still be on the main queue g_cq while the readback goes on g_q (q_cb: no
//   ordering between the two). So an entry is read back only once its last write fence (wf) is done — CPU-observed completion orders it before anything committed after.
//   wait = 0 (each submission): entries whose write is still in flight stay queued for a later submission, nothing waits on the GPU for them.
//   wait = 1 (tex_init_fill, a rebuild may sit over the evicted storage): wait for those fences first.
//   All entries of one drain are copied in one command buffer and one staging buffer, waited once; at most ALIAS_WB_BATCH bytes per drain (the first entry always),
//   the rest stay queued — eviction happens because the low region is short, so the staging allocation is kept bounded.
#define ALIAS_WB_BATCH (16u << 20)
static uint64_t g_alias_wb_deferred, g_alias_wb_drains;   // read-only counters (t_nvn_alias_orphan): entries left queued because their write was in flight; drains that encoded a batch
static size_t alias_wb_bytes(const alias_key *k) {   // staging bytes for all levels and layers (0 = cannot be laid out)
    nvn_texlayout L; nvn_tex_layout(&k->d, &L);
    unsigned nl = k->d.levels ? k->d.levels : 1, layers = L.layers ? L.layers : 1; size_t tot = 0;
    for (unsigned ly = 0; ly < layers; ly++) for (unsigned lv = 0; lv < nl; lv++) {
        uint32_t rb, rows, slices, bpb; uint64_t base; unsigned th, td;
        if (nvn_deswizzle_geom(&k->d, lv, ly, &rb, &rows, &slices, &base, &th, &td, &bpb)) return 0;
        tot += (size_t)rb * (size_t)rows * (size_t)slices;
    }
    return tot;
}
static void alias_wb_drain(int wait) {
    if (!atomic_load_explicit(&g_alias_wb_cnt, memory_order_acquire)) return;
    if (!atomic_load(&g_sub_thread_set) || !on_sub_thread()) return;
    hl_mutex_lock(&g_mu); uint64_t done = g_done; pthread_mutex_unlock(&g_mu);
    // take what this drain handles; the rest stays in g_alias_wb (in place, under g_smu)
    hl_mutex_lock(&g_smu);
    uint32_t n = 0, keep = 0; alias_wb_e *list = g_alias_wb_n ? malloc(g_alias_wb_n * sizeof *list) : NULL; size_t *sz = g_alias_wb_n ? malloc(g_alias_wb_n * sizeof *sz) : NULL;
    size_t tot = 0; uint64_t wmax = 0, gen0 = g_alias_pool_drop_gen;
    for (uint32_t i = 0; i < g_alias_wb_n; i++) {
        alias_wb_e e = g_alias_wb[i]; size_t b = list ? alias_wb_bytes(&e.k) : 0;
        int ready = e.wf <= done || (wait && e.wf <= g_fence), fits = !n || tot + b <= ALIAS_WB_BATCH;   // a write in the submission still being recorded (wf = g_fence + 1) cannot be waited for here
        if (list && ready && fits) { list[n] = e; sz[n++] = b; tot += b; if (e.wf > wmax) wmax = e.wf; }
        else { if (!ready) g_alias_wb_deferred++; g_alias_wb[keep++] = e; }
    }
    g_alias_wb_n = keep;
    atomic_store_explicit(&g_alias_wb_cnt, g_alias_wb_n, memory_order_release);
    pthread_mutex_unlock(&g_smu);
    if (!n) { free(list); free(sz); return; }
    int ok = !wmax || wmax <= done || nvn_be_wait(wmax, 2000000000ull);   // wait = 1 only: the last write of every taken entry has completed
    if (!ok) {   // the GPU did not get there (stopping session / hang): put them back for a later drain rather than read early
        hl_mutex_lock(&g_smu);
        for (uint32_t i = 0; i < n; i++) {
            if (g_alias_wb_n == g_alias_wb_cap) { uint32_t nc = g_alias_wb_cap ? 2 * g_alias_wb_cap : 16; alias_wb_e *q = realloc(g_alias_wb, nc * sizeof *q); if (!q) break; g_alias_wb = q; g_alias_wb_cap = nc; }
            g_alias_wb[g_alias_wb_n++] = list[i]; list[i].o = NULL;
        }
        atomic_store_explicit(&g_alias_wb_cnt, g_alias_wb_n, memory_order_release);
        pthread_mutex_unlock(&g_smu);
        for (uint32_t i = 0; i < n; i++) if (list[i].o) defer_obj_release(CFBridgingRelease(list[i].o));
        free(list); free(sz); return;
    }
    id<MTLBuffer> buf = ok && tot ? [g_dev newBufferWithLength:tot options:MTLResourceStorageModeShared] : nil;
    if (buf) {
        id<MTLCommandBuffer> cb = q_cb(); id<MTLBlitCommandEncoder> b = enc_b_begin(cb);
        size_t off = 0;
        for (uint32_t i = 0; i < n; i++) {
            if (!sz[i]) continue;
            alias_key *k = &list[i].k; id<MTLTexture> mt = (__bridge id<MTLTexture>)list[i].o;
            nvn_texlayout L; nvn_tex_layout(&k->d, &L);
            unsigned nl = k->d.levels ? k->d.levels : 1, layers = L.layers ? L.layers : 1; int is3d = (k->d.target == NVN_TEXTURE_TARGET_3D);
            for (unsigned ly = 0; ly < layers; ly++) for (unsigned lv = 0; lv < nl; lv++) {
                uint32_t rb, rows, slices, bpb; uint64_t base; unsigned th, td;
                nvn_deswizzle_geom(&k->d, lv, ly, &rb, &rows, &slices, &base, &th, &td, &bpb);
                uint32_t lw = MAX(k->d.width >> lv, 1u), lh = (k->d.target == 0 || k->d.target == 3) ? 1u : MAX(k->d.height >> lv, 1u);
                size_t img = (size_t)rb * (size_t)rows;
                for (uint32_t z = 0; z < slices; z++)
                    [b copyFromTexture:mt sourceSlice:is3d ? 0 : ly sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, is3d ? z : 0)
                            sourceSize:MTLSizeMake(lw, lh, 1) toBuffer:buf destinationOffset:off + (size_t)z * img
                    destinationBytesPerRow:rb destinationBytesPerImage:img];
                off += img * (size_t)slices;
            }
        }
        [b endEncoding]; DM_BLOCK_BEGIN(); ok = cb_run(cb); DM_BLOCK_END();   // one GPU round trip for the whole batch
        g_alias_wb_drains++;
    } else ok = 0;
    size_t off = 0;
    for (uint32_t i = 0; i < n; i++) {
        alias_key k = list[i].k; id<MTLTexture> mt = CFBridgingRelease(list[i].o);
        if (ok && sz[i]) {
            nvn_texlayout L; nvn_tex_layout(&k.d, &L);
            unsigned nl = k.d.levels ? k.d.levels : 1, layers = L.layers ? L.layers : 1;
            hl_mutex_lock(&g_wb_mu);
            const pool_t *p = (const pool_t *)(uintptr_t)k.pool;
            if (g_alias_pool_drop_gen == gen0 && p && p->mem && (uint64_t)k.off + L.size <= p->size) {
                uint8_t *dst = p->mem + k.off;
                uint64_t *runs = NULL, sb = 0; int nr = gpw_stale_land(dst, L.size, &runs, &sb); free(runs);
                if (nr > 0 && sb == L.size) gpw_host_write_begin(dst, L.size);
                const int wb_ok = nr > 0 && sb == L.size && gpw_land_ok(dst, L.size) == L.size;
                if (nr > 0 && sb == L.size && !wb_ok) land_range_note("orphan skipped", (uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)dst + L.size, L.size);
                if (wb_ok) {   // entire texture is still GPU-written and untouched by CPU: write back without clobbering any CPU writes
                    size_t o2 = off; int swz_ok = 1;
                    for (unsigned ly = 0; ly < layers && swz_ok; ly++) for (unsigned lv = 0; lv < nl && swz_ok; lv++) {
                        uint32_t rb, rows, slices, bpb; uint64_t base; unsigned th, td;
                        nvn_deswizzle_geom(&k.d, lv, ly, &rb, &rows, &slices, &base, &th, &td, &bpb);
                        if (nvn_swizzle(&k.d, lv, ly, (const uint8_t *)buf.contents + o2, rb, dst)) swz_ok = 0;
                        o2 += (size_t)rb * (size_t)rows * (size_t)slices;
                    }
                    if (swz_ok) { gpw_clear((uint64_t)(uintptr_t)dst, L.size); g_alias_orph_wb_ok++; g_alias_orph_wb_b += L.size; land_range_note("orphan landed", (uint64_t)(uintptr_t)dst, (uint64_t)(uintptr_t)dst + L.size, L.size); }
                    gpw_host_write_end(dst, L.size);
                }
            }
            pthread_mutex_unlock(&g_wb_mu);
        }
        off += sz[i];
        defer_obj_release(mt);
    }
    free(list); free(sz);
}
// GPU-written content a new texture object over the same memory reads (12-02 Tears of the Kingdom grass, D-8D8D): the game renders normal maps into pool memory as colour
//   attachments while loading, then reads parts of that memory through new texture objects that start elsewhere (a 260x260 tile overlapping two rendered ones by
//   211968 of its 214528 bytes). On the Switch the rendering is in the memory; here it stays in the writer's Metal texture, the guest bytes keep what was there
//   before (gpw_stale), so the new object took zeros at its first upload and the grass vanished. Harmony has the same cause (the shared criterion with the Harmony line:
//   GPU rendering lands in guest memory before anything uploads from that memory; CPU-accessible pools only, see below).
// So before any upload from guest memory (first upload / re-upload of a packaged texture, a GPU texture's initial content), the stale runs of its window are landed:
//   every shared texture over that pool range the GPU wrote (g_alias_wrote) is read back once (all in one command buffer, after its last write) and its bytes go into
//   the guest GOBs that are still stale (the CPU has not rewritten them since: those stay), the latest writer first. Landed GOBs are current again (gpw_clear), so the same
//   content is not landed twice, and the host-write notice (dm_guest_write_prepare) marks the pages written for any other object already uploaded from them (re-uploaded at
//   its next use). Writes in the submission still being recorded cannot be waited for here: those runs stay as before (zero in a GPU texture's fill).
// DM_NVN_GPU_LAND=0 turns it off (A/B only)
static uint64_t g_land_calls, g_land_tex, g_land_b, g_land_ns, g_land_left_b, g_land_unreadable_b;
static land_log_win g_land_log;   // 明细行的打印规则（nvn_land_log.h，#3028）：慢回写按 10 秒窗汇总、破纪录才单打
static pthread_mutex_t g_land_log_mu = PTHREAD_MUTEX_INITIALIZER;
static int g_land_off = -1;   // DM_NVN_GPU_LAND=0 (read once); a test may set it around a negative control
typedef struct { alias_key k; void *o; uint64_t wf; size_t sz; int scaled, bad; unsigned first, count; } land_e;   // scaled: storage at another size, read through rs_read_down; bad: that read failed (not landed)
static int land_cmp(const void *a, const void *b) { uint64_t x = ((const land_e *)a)->wf, y = ((const land_e *)b)->wf; return x < y ? 1 : x > y ? -1 : 0; }   // latest write first
static uint64_t g_land_scaled, g_land_scaled_bad;   // read-only counters (t_nvn_rscale group 37): textures landed from a storage at another size / whose draw back failed
static id<MTLBuffer> rs_read_down(id<MTLTexture> mt, unsigned level, unsigned layer0, const NVNcopyRegion *r, int nz, double scx, double scy, size_t bpb);
static int rs_read_down_enc(id<MTLCommandBuffer> cb, id<MTLTexture> mt, unsigned level, unsigned layer0, const NVNcopyRegion *r, int z, double scx, double scy, size_t bpb, id<MTLBuffer> out, size_t off, size_t row);
static const char *g_land_why = "before an upload";   // the log line's reason: before an upload (gpu_land's callers) / after its writes completed (gpu_land_eager)
// 一次落回的读回结果 → 游戏内存（gpu_land 的写段）。同步：提交线程上 cb_run 之后直接调；异步（主动回写）：读回的命令缓冲做完后在后台串行队列上调。
//   异步时多一道核对：读回之后这张贴图又被 GPU 写过（g_alias_wrote 的围栏变了）就不落、不清过期标记，留给下一轮——否则旧内容会盖进过期段并被当成已落回
typedef struct { land_e *L; uint32_t n; void *buf; uint64_t gen0, t0, t1, serial; uint32_t w, h, fmt; uint8_t *mem; uint64_t size; const char *why; int async; uint64_t completed, owner, stamp, fence0; } land_job;   // async：0 上传前同步 1 主动（后台） 2 有人读到了（落回线程上同步）；fence0：读到时已交出的最后一次提交
static uint64_t g_land_async_n, g_land_async_ns, g_land_stale_skip;
#if NVN_MTL_IN_TEST
// 单测固定交错点。生产库直接编译本文件，不包含这个回调。
typedef void (*land_test_hook)(const alias_key *, uint64_t);
static land_test_hook g_land_before_piece;
static size_t g_land_test_bytes, g_land_test_seed;
static void (*g_eager_test_collected)(void);   // gpu_land_eager 收集完 zs/ws/ks、尚未访问任何池前的固定交错点（单测在回调里 drop + free 池，验证后续循环不读悬垂页）
static void (*g_eager_test_before_gpw)(void);  // zn 已在 g_smu 内确认别名并把 g_land_rd_inflight 自增、gpw_stale 读 storage 前的固定交错点（单测在此并发 drop：修前关屏障同步 drop+free → 读悬垂红；修后开屏障异步 drop 卡屏障 → 读安全绿）
#endif
static dispatch_queue_t land_queue(void) { static dispatch_queue_t q; static dispatch_once_t o; dispatch_once(&o, ^{ q = dispatch_queue_create("s2a.gpu_land", DISPATCH_QUEUE_SERIAL); }); return q; }
static dispatch_group_t land_group(void) { static dispatch_group_t g; static dispatch_once_t o; dispatch_once(&o, ^{ g = dispatch_group_create(); }); return g; }
void nvn_be_land_drain(void) { hl_group_wait(land_group(), DISPATCH_TIME_FOREVER); }   // 等在途的异步落回都写完（单测、收局前用）
// 持 g_smu。重排可能跨过后续提交，第一次核对只能提前放弃已过期的读回。
// 最终核对、写游戏内存和清过期标记必须与 alias_note_write 登记新写互斥。
// 只在发布一小段时持锁，不把整张图的读回和重排挡在提交线程上。
enum { LAND_PIECE_BYTES = 64u << 10 };
// 提交线程取这次读回的唯一活引用。多引用、换存储、整张重传过的都沿用逐页检查。
static uint64_t land_owner_locked(const land_e *e, uint64_t *stamp) {
    if (e->scaled) return 0;
    uintptr_t rv = (uintptr_t)nvn_hm_get(&g_rev[SR_LIVE], &e->o);
    if (!(rv & 1)) return 0;
    uint64_t ser = rv >> 1;
    __unsafe_unretained id obj = hm_get_id(&g_by_serial, &ser);
    if (![obj isKindOfClass:[NvPkg class]]) return 0;
    __unsafe_unretained NvPkg *pk = obj;
    if (!pk->tex_shared || pk->sparse || !pk->ph || !pk->pgpu || !pk->span || (__bridge void *)pk->tex != e->o) return 0;
    *stamp = pk->stamp;
    return ser;
}
// 只收完全落在本次写回范围内的页。源是重排完的私有暂存，不在后台直接读客体页。
static land_pages *land_hash_range(uint8_t *dst, uint64_t size, const uint8_t *tmp, uint64_t a, uint64_t e, const land_job *job) {
    size_t pg = nvn_dirty_page_size(), pad = (uintptr_t)dst % pg;
    if (job->n != 1 || !job->owner || e > size || a >= e) return NULL;
    uint64_t first = a ? (a + pad + pg - 1) / pg : 0;
    uint64_t past = (e + pad + (e == size ? pg - 1 : 0)) / pg;
    if (past <= first || past > UINT32_MAX) return NULL;
    land_pages *r = malloc(sizeof *r + (past - first) * sizeof *r->hash);
    if (!r) return NULL;
    *r = (land_pages){dst, size, job->L[0].wf, job->stamp, (uint32_t)first, (uint32_t)(past - first)};
    for (uint64_t k = first; k < past; k++) {
        uint64_t b = k ? k * pg - pad : 0, end = MIN(size, (k + 1) * pg - pad);
        r->hash[k - first] = span_hash(tmp + b, end - b);
    }
    return r;
}
// g_smu 保护指纹交接。只发布给同一序号；消费时再核对 Metal 对象、区域、写围栏和上次上传代号。
static void land_publish_pages_locked(const land_job *job, land_pages *r) {
    __unsafe_unretained id obj = hm_get_id(&g_by_serial, &job->owner);
    if ([obj isKindOfClass:[NvPkg class]]) {
        __unsafe_unretained NvPkg *pk = obj;
        free(pk->landed); pk->landed = r;
    } else free(r);
}
static land_pages *land_take_pages(const tex_t *t, NvPkg *pk) {
    if (!pk->tex_shared || !pk->pgpu) return NULL;
    hl_mutex_lock(&g_smu);
    land_pages *r = pk->landed; pk->landed = NULL;
    if (r) {
        alias_key k; alias_key_of(&k, t);
        if (r->mem != t->mem || r->size != tex_rd_size(t) || r->stamp != pk->stamp ||
            nvn_hm_get(&g_alias, &k) != (__bridge void *)pk->tex ||
            (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_wrote, &k) != r->wf) {
            free(r); r = NULL;
        }
    }
    pthread_mutex_unlock(&g_smu);
    return r;
}
static int land_current_locked(const land_e *e) {
    return (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_wrote, &e->k) == e->wf && nvn_hm_get(&g_alias, &e->k) == e->o;
}
// 单级的块线性存储，行宽恰好占满所有 GOB 时，每排完整的块都会被
// nvn_swizzle 写满。最后一排的填充在每个块列内，不能按线性字节数截断。
static uint64_t land_layer_prefix(const nvn_texdesc *d, uint64_t layer_size) {
    uint32_t rb, rows, slices, bpb; uint64_t base; unsigned th, td;
    if (d->levels > 1 || nvn_deswizzle_geom(d, 0, 0, &rb, &rows, &slices, &base, &th, &td, &bpb) ||
        base || td || slices != 1 || th >= 29 || rb != (uint64_t)nvn_tex_level_gobs(d, 0) * 64) return 0;
    uint32_t block_rows = 8u << th;
    uint64_t prefix = (uint64_t)(rows - rows % block_rows) * rb;
    return prefix <= layer_size ? prefix : 0;
}
static __thread int t_lw_back;   // 落回线程 / 落回队列：自己写游戏内存时不等自己
static uint64_t g_lazy_n, g_lazy_b, g_lazy_ns;   // 有人读才落的那一路：次数 / 字节 / 用时
// 落进游戏内存的一段：陷阱盖着的页经别名写（解除前游戏读不到写了一半的内容），其余照旧先通知再写。返回 1 = 有页在陷阱下，全部写完后还要补一次写前通知（解除 + 记脏）
static int land_put(uint8_t *dst, const uint8_t *src, uint64_t n) {
    if (!nvn_dirty_lw_hit(dst, n)) { dm_guest_write_prepare(dst, n); memcpy(dst, src, n); return 0; }
    uintptr_t pg = nvn_dirty_page_size(); int def = 0;
    for (uint64_t o = 0; o < n; ) { uintptr_t a = (uintptr_t)dst + o; size_t m = (size_t)MIN((uint64_t)(((a & ~(pg - 1)) + pg) - a), n - o); uint8_t *h = (uint8_t *)(uintptr_t)nvn_dirty_lw_host((void *)a);
        if (h) { memcpy(h, src + o, m); def = 1; } else { dm_guest_write_prepare((void *)a, m); memcpy((void *)a, src + o, m); }
        o += m; }
    return def;
}
static int land_window_pending(uintptr_t lo, uintptr_t hi, uintptr_t *hint) {
    // 通知可能改变窗口或消掉最后一块。任务内只记位置，每次重查范围、标记及所在 GOB 的 512 字节。
    // 恰好在起点时直接从头找，首块命中同样立即返回。候选失效时，前面也可能有新写入。
    if (*hint > lo && *hint < hi && gpw_any_stale((const uint8_t *)*hint, 1)) return 1;
    *hint = 0;
    return hi > lo && gpw_stale_x((const uint8_t *)lo, hi - lo, NULL, NULL, 0, hint);
}
static void land_finish(land_job *j, int ok) {
    struct { uint8_t *p; uint64_t n; } *df = NULL; uint32_t dn = 0, dc = 0;   // 经别名写好、等全部写完再通知的段
    const int back0 = t_lw_back; t_lw_back = 1;
    land_e *L = j->L; uint32_t n = j->n; id<MTLBuffer> buf = j->buf ? CFBridgingRelease(j->buf) : nil; uint64_t gen0 = j->gen0, t0 = j->t0, t1 = j->t1;
    uint64_t t2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    size_t o2 = 0; uint64_t landed = 0, skipped = 0;
    uint64_t rg_lo = UINT64_MAX, rg_hi = 0, sk_lo = UINT64_MAX, sk_hi = 0, sk_b = 0;   // land_range_note：这次落回写进 / 跳过的地址范围（外包）
    uint64_t w_rd = 0, w_swz = 0, w_chk = 0, w_prep = 0, w_cpy = 0, w_clr = 0, w_runs = 0;   // 写段分步（#2583）：读游戏内存 / 重排 / 可读判定 / 写跟踪准备 / 拷贝 / 清过期标记，过期段数
    for (uint32_t i = 0; i < n; i++) {
        alias_key k = L[i].k; __attribute__((objc_precise_lifetime)) id mt = CFBridgingRelease(L[i].o); (void)mt;
        if (L[i].bad) { __atomic_fetch_add(&g_land_scaled_bad, 1, __ATOMIC_RELAXED);
            RED_ONCE(217, "GPU content to land: texture at internal resolution over ser=%llu (%ux%u format %#x) could not be drawn back to the game's size: its window stays as before", (unsigned long long)j->serial, k.d.width, k.d.height, k.d.format); }
        const uint64_t landed0 = landed;   // g_land_scaled 只数真落了字节的：戳后被 CPU 写过的页一个 GOB 都不落时，GPU 写的内容由随包转换带过去（t_nvn_rscale 36）
        if (ok && buf && !L[i].bad) {
            nvn_texlayout TL; nvn_tex_layout(&k.d, &TL); unsigned nl = k.d.levels ? k.d.levels : 1, layers = TL.layers ? TL.layers : 1;
            hl_mutex_lock(&g_wb_mu); int late = 0;
            if (j->async == 2) { hl_mutex_lock(&g_smu); late = !land_current_locked(&L[i]) || L[i].wf > j->fence0; pthread_mutex_unlock(&g_smu); }   // 有人等着读：照落，但后面还有更新的写（或对象换了）就把过期标记补回去，下次读再落
            if (j->async == 1) { hl_mutex_lock(&g_smu); int current = land_current_locked(&L[i]); pthread_mutex_unlock(&g_smu);
                if (!current) { skipped++; pthread_mutex_unlock(&g_wb_mu); o2 += L[i].sz; continue; } }   // 读回之后又被 GPU 写过：这份是旧的，不落
            const pool_t *p = (const pool_t *)(uintptr_t)k.pool;
            uint8_t *tmp = g_alias_pool_drop_gen == gen0 && p && p->mem && (uint64_t)k.off + TL.size <= p->size ? malloc(TL.size) : NULL;
            if (tmp) {
                unsigned first = L[i].first, past = L[i].count ? first + L[i].count : layers;
                uint64_t start = TL.layer_size * first, span = L[i].count ? TL.layer_size * L[i].count : TL.size;
                uint8_t *dst = p->mem + k.off; uint64_t *runs = NULL, sb = 0;
                int nr = gpw_stale_land(dst + start, span, &runs, &sb), swz = 1;
                // 读游戏内存走安全拷、写回只落整段可读的过期字节（12-05 D-G6MA 电车 GO iPad：游戏把窗口里一页改成不可访问（--- / 最大 rwx，这款一局解除物理映射 7.9 万次），
                //   原先整段 memcpy 读它，提交线程 SIGBUS 在 gpu_land_eager。同 tex_src 一族 #b5a081 / #a4a895 / #f83b30：宿主读客体存储前先按当前权限判可读）
                if (nr) {
                    uint64_t q0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                    // 线性各级有效字节之和等于存储跨度时，块线性重排会覆盖每一字节。
                    // 有行、级或层填充时保留原存储中的填充。缩放和三维存储仍按原路径处理。
                    int plain = j->async && !L[i].scaled && k.d.target != NVN_TEXTURE_TARGET_3D;
                    if (!plain || L[i].sz != span) {
                        uint64_t prefix = plain && TL.layer_size * (past - first) == span ? land_layer_prefix(&k.d, TL.layer_size) : 0;
                        if (!prefix) safe_copy(tmp + start, dst + start, span);
                        else for (unsigned ly = first; ly < past; ly++) {
                            uint64_t a = TL.layer_size * ly + prefix;
                            safe_copy(tmp + a, dst + a, TL.layer_size - prefix);
                        }
#if NVN_MTL_IN_TEST
                        g_land_test_seed += span - prefix * (past - first);
#endif
                    }
                    size_t o3 = o2; uint64_t q1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); w_rd += q1 - q0;
                    for (unsigned ly = first; ly < past && swz; ly++) for (unsigned lv = 0; lv < nl && swz; lv++) {
                        uint32_t rb, rows, slices, bpb; uint64_t base; unsigned th, td;
                        nvn_deswizzle_geom(&k.d, lv, ly, &rb, &rows, &slices, &base, &th, &td, &bpb);
                        if (nvn_swizzle(&k.d, lv, ly, (const uint8_t *)buf.contents + o3, rb, tmp)) swz = 0;
                        o3 += (size_t)rb * rows * slices; }
                    uint64_t q2 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); w_swz += q2 - q1; w_runs += (uint64_t)nr;
                    int conflicted = 0;
                    for (int r = 0; swz && r < nr; r++) { uint64_t a = start + runs[2 * r], e = start + runs[2 * r + 1];
                        uint64_t q3 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); int rd_ok = span_readable(dst + a, e - a); uint64_t q4 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); w_chk += q4 - q3;
                        if (!rd_ok) {   // 游戏已不让访问的那段：不落（落了也没人读），记数、首次报红
                            __atomic_fetch_add(&g_land_unreadable_b, e - a, __ATOMIC_RELAXED); static int once; if (!once++) MLOG("【红】 GPU content to land: guest bytes %p +%llu of ser=%llu are not accessible now (the game unmapped or protected them): not landed there", (void *)(dst + a), (unsigned long long)(e - a), (unsigned long long)j->serial);
                            continue; }
                        // 用最终写回区间，不能把子区间内的相对偏移当成整张贴图的页号。
                        land_pages *pages = j->owner && nr == 1 ? land_hash_range(dst, TL.size, tmp, a, e, j) : NULL;
                        while (a < e) {
                            uint64_t nbytes = e - a; int pl = late;
                            if (j->async) {
                                // g_wb_mu → g_smu。每次最多 64 KiB，分段处不切开一个过期位对应的 GOB（#3131）。
                                //   主动回写（1）：对象换了 / 这段有更新的写就不落；有人等着读（2）：照落，但那段补回过期标记（pl），下次读再落新的
                                int64_t lo = k.off + (int64_t)a;
                                if (nbytes > LAND_PIECE_BYTES) nbytes = LAND_PIECE_BYTES - (lo & 511);
#if NVN_MTL_IN_TEST
                                if (g_land_before_piece) g_land_before_piece(&k, a);
#endif
                                hl_mutex_lock(&g_smu);
                                if (!land_current_locked(&L[i])) {
                                    if (j->async == 1) { pthread_mutex_unlock(&g_smu); conflicted = 1; swz = 0; break; }
                                    pl = 1;
                                } else {
                                    int64_t end;
                                    if (alias_newer_write(&k, lo, lo + (int64_t)nbytes, j->completed, &end)) {
                                        if (j->async == 1) { pthread_mutex_unlock(&g_smu); conflicted = 1; a += (uint64_t)(end - lo); continue; }
                                        pl = 1;
                                    }
                                    nbytes = (uint64_t)(end - lo);
                                }
                            }
                            gpw_host_write_begin(dst + a, nbytes);
                            const uint64_t ok = gpw_land_ok(dst + a, nbytes);   // 末次核对：核过之后游戏才写的（或别处已写回的）GOB 不盖
                            if (ok < nbytes) {
                                conflicted = 1;
                                if (!ok) {
                                    if (j->async) pthread_mutex_unlock(&g_smu);
                                    { uint64_t g0 = (uint64_t)(uintptr_t)(dst + a), g1 = g0 + MIN(e - a, 512 - (g0 & 511)); sk_lo = MIN(sk_lo, g0); sk_hi = MAX(sk_hi, g1); sk_b += g1 - g0; }
                                    a += MIN(e - a, 512 - ((uint64_t)(uintptr_t)(dst + a) & 511));
                                    continue;
                                }
                                nbytes = ok;
                            }
                            uint64_t q5 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                            if (land_put(dst + a, tmp + a, nbytes)) { if (dn == dc) { dc = dc ? 2 * dc : 16; if (!(df = realloc(df, dc * sizeof *df))) MDIE("landing run list allocation failed"); } df[dn].p = dst + a; df[dn++].n = nbytes; }
                            uint64_t q6 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                            if (pl) gpw_remark((uint64_t)(uintptr_t)dst + a, nbytes); else gpw_clear((uint64_t)(uintptr_t)dst + a, nbytes);
                            gpw_host_write_end(dst + a, nbytes);
                            // 中间若有新别名写入，暂存的整段指纹包含了实际未写回的字节，必须丢掉。
                            if (pages && !conflicted && a + nbytes == e) {
                                land_publish_pages_locked(j, pages); pages = NULL;
                            }
                            if (j->async) pthread_mutex_unlock(&g_smu);
                            uint64_t q7 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
                            w_prep += q5 - q4; w_cpy += q6 - q5; w_clr += q7 - q6;
                            rg_lo = MIN(rg_lo, (uint64_t)(uintptr_t)(dst + a)); rg_hi = MAX(rg_hi, (uint64_t)(uintptr_t)(dst + a) + nbytes);
                            landed += nbytes; a += nbytes; q4 = q7;
                        }
                        free(pages);
                    }
                    skipped += conflicted;
                }
                free(runs); free(tmp);
            }
            pthread_mutex_unlock(&g_wb_mu);
        }
        if (L[i].scaled && landed > landed0) __atomic_fetch_add(&g_land_scaled, 1, __ATOMIC_RELAXED);
        o2 += L[i].sz;
    }
    // 全部写完才解除陷阱：等着的游戏线程从这里放行。主动落 / 上传前落的这张只是和别人同页，那段陷阱里还有没落的内容：只记脏、陷阱留着（解除了，邻居的旧内容就露给游戏）
    uintptr_t hint = 0;
    for (uint32_t i = 0; i < dn; i++) { uintptr_t wl = 0, wh = 0; int keep = 0;
        if (j->async != 2 && nvn_dirty_lw_win(df[i].p, &wl, &wh)) keep = land_window_pending(wl, wh, &hint);
        // 通知会记写：同页仍陈旧的 GOB 要在通知之后重取戳（gpw_host_write_end），否则下次核对把这次落回当成游戏写、邻居的 GPU 内容再也不落
        gpw_host_write_begin(df[i].p, df[i].n);
        if (keep) nvn_dirty_lw_note(df[i].p, df[i].n); else dm_guest_write_prepare(df[i].p, df[i].n);
        gpw_host_write_end(df[i].p, df[i].n); }
    free(df); t_lw_back = back0;
    free(L);
    if (landed) { __atomic_fetch_add(&g_land_tex, 1, __ATOMIC_RELAXED); __atomic_fetch_add(&g_land_b, landed, __ATOMIC_RELAXED); }
    if (skipped) __atomic_fetch_add(&g_land_stale_skip, skipped, __ATOMIC_RELAXED);
    land_range_note("landed", rg_lo, rg_hi, landed); land_range_note("skipped", sk_lo, sk_hi, sk_b);
    uint64_t t3 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (j->async == 2) { __atomic_fetch_add(&g_lazy_n, 1, __ATOMIC_RELAXED); __atomic_fetch_add(&g_lazy_b, landed, __ATOMIC_RELAXED); __atomic_fetch_add(&g_lazy_ns, t3 - t0, __ATOMIC_RELAXED); }
    else if (j->async) { __atomic_fetch_add(&g_land_async_n, 1, __ATOMIC_RELAXED); __atomic_fetch_add(&g_land_async_ns, t3 - t0, __ATOMIC_RELAXED); }
    else __atomic_fetch_add(&g_land_ns, t3 - t0, __ATOMIC_RELAXED);   // 提交线程上花的时间只算同步那一路
    uint64_t *r1 = NULL, left = 0; gpw_stale(j->mem, j->size, &r1, &left); free(r1); __atomic_fetch_add(&g_land_left_b, left, __ATOMIC_RELAXED);   // stale bytes no known GPU texture covered (or a write still being recorded)
    // the first 256 calls and every call over 2 ms get their line (frame number and the stall it adds to that frame, to set against frames.tsv): wait for the writers' last write / read back / lay out and write the guest bytes
    //   异步那一路（主动回写）不占提交线程：行里写「off the submit thread」，合计时间另记（g_land_async_ns）
    uint64_t c = g_land_calls; land_log_sum ls; hl_mutex_lock(&g_land_log_mu); int lr = land_log_note(&g_land_log, c, t3, t3 - t0, &ls); pthread_mutex_unlock(&g_land_log_mu);
    if (lr & LAND_LOG_SUM) MLOG("GPU content landed in guest memory, slow ones (over %.0f ms) in the last %.0f s: %llu, %.1f ms in all, longest %.2f ms (only record-breaking ones get their own line)",
        LAND_LOG_SLOW_NS / 1e6, LAND_LOG_WIN_NS / 1e9, (unsigned long long)ls.n, ls.ns / 1e6, ls.max / 1e6);
    if (lr & LAND_LOG_LINE) MLOG("GPU content landed in guest memory %s: ser=%llu %ux%u format %#x, %u GPU texture(s) over its window, %llu bytes landed, %llu stale bytes left, %llu skipped as rewritten since the read back, frame %llu, "
        "%.2f ms %s (wait %.2f, read back %.2f, write %.2f = guest read %.2f + swizzle %.2f + readable check %.2f + write prepare %.2f + copy %.2f + stale clear %.2f over %llu runs) (%llu calls, %llu MB, %.1f ms on the submit thread, %llu off it %.1f ms so far; %llu textures drawn back from internal resolution, %llu could not be)",
        j->why, (unsigned long long)j->serial, j->w, j->h, j->fmt, n, (unsigned long long)landed, (unsigned long long)left, (unsigned long long)skipped, (unsigned long long)atomic_load(&g_cur_frame),
        (t3 - t0) / 1e6, j->async ? "off the submit thread" : "on the submit thread", (t1 - t0) / 1e6, (t2 - t1) / 1e6, (t3 - t2) / 1e6, w_rd / 1e6, w_swz / 1e6, w_chk / 1e6, w_prep / 1e6, w_cpy / 1e6, w_clr / 1e6, (unsigned long long)w_runs,
        (unsigned long long)c, (unsigned long long)(g_land_b >> 20), g_land_ns / 1e6, (unsigned long long)g_land_async_n, g_land_async_ns / 1e6, (unsigned long long)g_land_scaled, (unsigned long long)g_land_scaled_bad);
    free(j);
}
// 只有一张等大的未缩放数组贴图覆盖这个窗口时，取首尾待回写块之间的层。
// 层内仍按完整 mip 链拷贝。多个存储别名、缩放读回和 3D 贴图沿用整图。
static void land_trim_layers(land_e *e, const tex_t *t, uint64_t begin, uint64_t end) {
    if (e->scaled || e->k.off != t->off || e->k.d.target != NVN_TEXTURE_TARGET_2D_ARRAY ||
        !end || begin >= end || end > t->L.size) return;
    nvn_texlayout l; nvn_tex_layout(&e->k.d, &l);
    if (l.layers < 2 || !l.layer_size || l.size != t->L.size || l.layer_size * l.layers != l.size ||
        e->sz % l.layers) return;
    unsigned first = (unsigned)(begin / l.layer_size), last = (unsigned)((end - 1) / l.layer_size);
    if (!first && last + 1 == l.layers) return;
    e->first = first;
    e->count = last + 1 - first;
    e->sz = e->sz / l.layers * e->count;
}
static void gpu_land_x(const tex_t *t, int async) {
    if (g_land_off < 0) { const char *e = getenv("DM_NVN_GPU_LAND"); g_land_off = e && atoi(e) == 0; }
    int off = g_land_off;
    // A CPU_NO_ACCESS pool too, but only before an upload (async = 0): the CPU cannot read such a pool, so the eager landing (async, for CPU reads) leaves it alone; a texture
    //   uploading its initial content from it reads it on the Switch just like a CPU-accessible one. #2227 (D-YJH9, 0.7.3, two cricket games on iPad): the players' skin /
    //   kit textures (256x256 0x2f, 512x512 0x25) are first used over storage the GPU had rendered into through another description (near-miss: other format / size);
    //   the writer's texels stayed in its Metal texture, the guest bytes were stale, and 15–44 textures a run were built all zero → black players. A compressed layout
    //   stays out on both sides (a COMPRESSIBLE writer: alias_wb_eligible; a COMPRESSIBLE reader: tex_init_fill), and Inf / NaN landed into such a pool is still
    //   refused as initial content (fill_nonfinite, the 10-28 lighting volume case)
    if (off || !t->mem || !t->pool || !t->L.size || (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || (async && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) || nvn_sparse_pool(t->pool)) return;
    if (async != 2 && (!atomic_load(&g_sub_thread_set) || !on_sub_thread())) return;
    uint64_t begin = 0, end = 0;
    if (async == 1) {   // 主动回写在提交线程：按记账位图取保守范围（不碰客体页）
        if (!gpw_bounds(t->mem, t->L.size, &begin, &end)) return;
    } else {   // 上传前（0）/ 有人读到了（2，可在任意线程）：逐块核
        uint64_t *runs = NULL, bytes = 0;
        int n = gpw_stale(t->mem, t->L.size, &runs, &bytes);
        free(runs);
        if (!n) return;
    }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    hl_mutex_lock(&g_mu); uint64_t done = g_done, sub0 = g_fence; pthread_mutex_unlock(&g_mu);
    int64_t lo = t->off, hi = t->off + (int64_t)t->L.size; uint64_t pk = (uint64_t)(uintptr_t)t->pool;
    land_e *L = NULL; uint32_t n = 0, cap = 0; size_t tot = 0; uint64_t wmax = 0, gen0;
    hl_mutex_lock(&g_smu); gen0 = g_alias_pool_drop_gen;
    alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &pk);
    for (uint32_t i = 0; pl && i < pl->n; i++) {
        const alias_pool_ent *e = &pl->e[i];
        if (e->k.off >= hi || e->k.off + (int64_t)e->size <= lo) continue;
        void *o = nvn_hm_get(&g_alias, &e->k); uint64_t wf = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_wrote, &e->k);
        if (!o || !wf || (async != 2 && wf > done && wf > g_fence) || !alias_wb_eligible(&e->k, (__bridge id)o, 1)) continue;   // never GPU-written / written in the submission being recorded / not laid out plainly
        size_t b = alias_wb_bytes(&e->k); if (!b) continue;
        if (n == cap) { uint32_t nc = cap ? 2 * cap : 4; land_e *q = realloc(L, nc * sizeof *q); if (!q) break; L = q; cap = nc; }
        L[n++] = (land_e){e->k, (void *)CFBridgingRetain((__bridge id)o), wf, b, rs_state((id<MTLTexture>)(__bridge id)o) == RS_SCALED, 0, 0, 0}; tot += b; if (wf > wmax) wmax = wf;
    }
    uint64_t stamp = 0, owner = async == 1 && n == 1 ? land_owner_locked(L, &stamp) : 0;
    if (async == 2) wmax = MIN(wmax, sub0);   // 还在录、没交给 GPU 的写等不来：读到的是已交出去的那些写之后的内容（真机同样）
    pthread_mutex_unlock(&g_smu);
    if (!n) { free(L); uint64_t *r1 = NULL, b1 = 0; gpw_stale(t->mem, t->L.size, &r1, &b1); free(r1); g_land_left_b += b1;
        static uint64_t nw; if (++nw <= 4 || !(nw & (nw - 1))) MLOG("GPU content to land before an upload: ser=%llu %ux%u format %#x: %llu stale bytes in its window, no GPU texture known over them (left as before; %llu such calls, %llu MB so far)",
            (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (unsigned long long)b1, (unsigned long long)nw, (unsigned long long)(g_land_left_b >> 20));
        return; }
    if (async == 1 && n == 1) { land_trim_layers(L, t, begin, end); tot = L[0].sz; }
    __atomic_fetch_add(&g_land_calls, 1, __ATOMIC_RELAXED);
    qsort(L, n, sizeof *L, land_cmp);
    int ok = wmax <= done || (async != 1 && nvn_be_wait(wmax, 2000000000ull));   // 异步（主动回写）只收已完成的写，不在提交线程上等
    uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#if NVN_MTL_IN_TEST
    if (async) g_land_test_bytes += tot;
#endif
    land_job *j = calloc(1, sizeof *j);
    if (!j) MDIE("GPU content landing job: out of memory");
    *j = (land_job){L, n, NULL, gen0, t0, t1, t->serial, t->d.width, t->d.height, t->d.format, t->mem, t->L.size, async == 2 ? "because the game read them" : g_land_why, async, async == 2 ? MAX(done, wmax) : done, owner, stamp, sub0};
    id<MTLBuffer> buf = ok ? [g_dev newBufferWithLength:tot options:MTLResourceStorageModeShared] : nil;
    if (buf) {
        j->buf = (void *)CFBridgingRetain(buf);
        id<MTLCommandBuffer> cb = q_cb(); id<MTLBlitCommandEncoder> b = enc_b_begin(cb); size_t o2 = 0;
        for (uint32_t i = 0; i < n; i++) {
            alias_key *k = &L[i].k; id<MTLTexture> mt = (__bridge id<MTLTexture>)L[i].o;
            if (L[i].scaled) { o2 += L[i].sz; continue; }   // drawn back to the game's size after this command buffer (rs_read_down, below)
            nvn_texlayout TL; nvn_tex_layout(&k->d, &TL);
            unsigned nl = k->d.levels ? k->d.levels : 1, layers = TL.layers ? TL.layers : 1; int is3d = k->d.target == NVN_TEXTURE_TARGET_3D;
            unsigned past = L[i].count ? L[i].first + L[i].count : layers;
            for (unsigned ly = L[i].first; ly < past; ly++) for (unsigned lv = 0; lv < nl; lv++) {
                uint32_t rb, rows, slices, bpb; uint64_t base; unsigned th, td;
                nvn_deswizzle_geom(&k->d, lv, ly, &rb, &rows, &slices, &base, &th, &td, &bpb);
                uint32_t lw = MAX(k->d.width >> lv, 1u), lh = (k->d.target == 0 || k->d.target == 3) ? 1u : MAX(k->d.height >> lv, 1u); size_t img = (size_t)rb * rows;
                for (uint32_t z = 0; z < slices; z++)
                    [b copyFromTexture:mt sourceSlice:is3d ? 0 : ly sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, is3d ? z : 0) sourceSize:MTLSizeMake(lw, lh, 1)
                              toBuffer:buf destinationOffset:o2 + (size_t)z * img destinationBytesPerRow:rb destinationBytesPerImage:img];
                o2 += img * slices;
            }
        }
        [b endEncoding];
        // D-AE6B / #2560 (1.5x: colour bars from the boot notice on): a render target at internal resolution has storage = game size × scale, so the blit above cannot read it
        //   at the game's layout; it used to be left out (alias_wb_eligible), its window stayed stale ("no GPU texture known over them": 856x480 targets in the 1.5x run, landed in
        //   the 1x run of the same game) and an upload over it took the bytes from before the rendering. Each level / layer is drawn back linearly to the game's size, as ReadTexels does.
        //   #2583: the draw back is encoded into this same command buffer (rs_read_down_enc, straight into the staging rows), so the eager landing lands these off the submit thread too
        size_t o5 = 0;
        for (uint32_t i = 0; i < n; o5 += L[i].sz, i++) {
            if (!L[i].scaled) continue;
            alias_key *k = &L[i].k; id<MTLTexture> mt = (__bridge id<MTLTexture>)L[i].o;
            nvn_texlayout TL; nvn_tex_layout(&k->d, &TL);
            unsigned nl = k->d.levels ? k->d.levels : 1, layers = TL.layers ? TL.layers : 1; size_t o6 = o5;
            for (unsigned ly = 0; ly < layers && !L[i].bad; ly++) for (unsigned lv = 0; lv < nl && !L[i].bad; lv++) {
                uint32_t rb, rows, slices, bpb; uint64_t base; unsigned th, td;
                nvn_deswizzle_geom(&k->d, lv, ly, &rb, &rows, &slices, &base, &th, &td, &bpb);
                uint32_t lw = MAX(k->d.width >> lv, 1u), lh = (k->d.target == 0 || k->d.target == 3) ? 1u : MAX(k->d.height >> lv, 1u); NSUInteger cw = 0, ch = 0; rs_canvas(mt, lv, &cw, &ch);
                NVNcopyRegion r = {0, 0, 0, (int)lw, (int)lh, 1};
                if (!(cw && ch && rows >= lh && rb >= (size_t)lw * bpb) ||
                    !rs_read_down_enc(cb, mt, lv, ly, &r, 0, (double)MAX(mt.width >> lv, 1u) / (double)cw, (double)MAX(mt.height >> lv, 1u) / (double)ch, bpb, buf, o6, rb)) { L[i].bad = 1; break; }
                o6 += (size_t)rb * rows * slices;
            }
        }
        if (async == 1) {   // #2583：读回之后的重排与写回不在提交线程上做（01007EF00011E000 iPad 每 30 帧一张 1024×1024，提交线程上 20–28 ms，每秒顿一下）
            dispatch_group_enter(land_group());
            if (!cb_put_then(cb, ^(id<MTLCommandBuffer> c) { int done_ok = c.status == MTLCommandBufferStatusCompleted;
                dispatch_async(land_queue(), ^{ land_finish(j, done_ok); dispatch_group_leave(land_group()); }); })) { dispatch_async(land_queue(), ^{ land_finish(j, 0); dispatch_group_leave(land_group()); }); }
            return;
        }
        DM_BLOCK_BEGIN(); ok = cb_run(cb); DM_BLOCK_END();
    } else ok = 0;
    land_finish(j, ok);
}
static void gpu_land(const tex_t *t) { gpu_land_x(t, 0); }   // 上传前落回：同步（紧接着就要从这段内存上传）
// GPU-written content the game reads with the CPU, no texture uploading from that memory (12-02 0100F2C0115B6000 grass, D-8D8D, after gpu_land): on the Switch the GPU's
//   rendering is in the memory as soon as the work is done, and the game reads it with the CPU (the grass streaming copies tiles out of rendered storage); gpu_land only
//   lands it when a texture is about to upload from that memory, so a CPU read before that (or with no such texture at all) got the bytes from before the rendering, and the
//   09:30 batch of grass tiles stayed zero (Mac and iPhone: grass ratio 0.52–0.74 with gpu_land only; landed each frame, 1.0). Ryujinx's GPU emulation had this as
//   8a1e542566 (a read flush registered on every GPU-modified buffer / texture group); the direct path never went through it. Harmony has the same cause and fix (5a4b1e113d).
// So at the start of each frame's first submission every shared texture whose last GPU write has completed (g_alias_wrote, fence ≤ g_done) is landed through gpu_land over its own
//   storage: only the GOBs still stale since that write go to guest memory (the CPU's later writes stay), the same criterion and the same CPU-accessible pools as gpu_land.
//   A texture is landed again at most once per 30 frames (a render target the GPU rewrites every frame would otherwise be read back every frame); its first completed write
//   lands at once. DM_NVN_LAND_EAGER=0 turns this off (A/B only); DM_NVN_GPU_LAND=0 turns off both.
static nvn_hmap g_eager_at = {.klen = sizeof(alias_key)};   // key → 1 + the frame it was last landed eagerly (under g_smu)
static nvn_hmap g_eager_wf = {.klen = sizeof(alias_key)};   // key → last g_alias_wrote fence landed eagerly (under g_smu)
static uint64_t g_eager_frames, g_eager_tex, g_eager_b0;
static int g_eager_off = -1;   // DM_NVN_LAND_EAGER=0 (read once); a test may set it around a negative control
enum { EAGER_EVERY = 30, EAGER_PRUNE = 600 };
// 没人读就不落（#2560，0.8.4）：上面的主动落回每 30 帧把所有 GPU 写过的共享贴图读回、重排、写回一遍，而绝大多数从来没人用 CPU 读
//   （0100ACB0187C0000 iPhone 一局 14170 帧：落 107 张 5632 次 15.6 GB，游戏读过 0 张；提交线程和后台都在为它付钱）。
// 改成：写完只给那段页设读陷阱（nvn_dirty_lw_arm），武装着就一直不落，GPU 再写多少遍都不用管；有人读到（含游戏拿指针直接读，靠缺页认，不靠接口计数）
//   → 落回线程当场落完再放行；被读过的贴图（g_lazy_rd）从此回到上面的主动落回。武装不上的（不在写跟踪里、游戏改过权限、跨两个池）照旧主动落。
//   DM_NVN_LAND_LAZY=0 关（只做对照：回到全部主动落回）
typedef struct { uint64_t id; pool_t *pool; uint8_t *mem; uint64_t lo, hi; int served, tries, wo; uint64_t sz; } lazy_win;   // sz：池存储长度（陷阱的整页不许伸出存储，见 lazy_try）   // 窗口 [lo, hi) = 池内偏移；wo = 只拦写（读过的贴图，见 GPW-PAGE）
//   pool 只当身份键用、不解引用：池对象在客体内存里，游戏收掉池后那页可能已经没了（12-23 iOS 四份 SIGBUS 在 lazy_tick 读 w.pool->mem）。
//   mem = 建窗口时池的存储起点，由调用方在 g_smu 内、别名仍登记时取（同 gpu_land_eager 的规矩）
static lazy_win *g_lzw; static uint32_t g_lzw_n, g_lzw_cap; static pthread_mutex_t g_lzw_mu = PTHREAD_MUTEX_INITIALIZER;   // 锁序：g_wb_mu -> g_smu -> g_lzw_mu
static nvn_hmap g_lazy_rd = {.klen = sizeof(alias_key)};   // 有人读过的贴图（under g_smu）
static nvn_hmap g_lazy_wn = {.klen = sizeof(alias_key)};   // 只被写碰过的贴图：碰了几次（under g_smu）
// 读过的贴图（g_lazy_rd）照旧每 30 帧主动落一轮；两轮之间游戏写进它所在的页，原先那页上的陈旧 GOB 记成 GPW_CPU、以后都不落（宁可不落、不盖游戏数据），
//   同页没被游戏碰过的字节就一直留着 GPU 写之前的旧内容。Switch 上是 GPU 先写完、游戏后写：游戏写的字节是游戏的，其余是 GPU 的。
//   所以 GPU 每写完一次，给它挂一个只拦写的陷阱（nvn_dirty_lw_arm_wo，页保持可读）：游戏 / 宿主写进来先落完整张再放行。g_eager_wo = 为哪次 GPU 写挂过（under g_smu）
static nvn_hmap g_eager_wo = {.klen = sizeof(alias_key)};
enum { LAZY_WRITES = 2 };   // 写陷阱同时武装的上限见 nvn_dirty.h NVN_LW_WO_CAP（只数写陷阱，读陷阱占满不挤它）   // 写过、GPU 又重画了、又来写：是反复写，不是一次性的初始化
static uint64_t g_lzt_ns, g_lzt_max, g_lzt_n, g_wo_n, g_wo_fail;   // g_wo_*：挂上 / 挂不上的写陷阱（提交线程上）   // 设 / 查陷阱自己的开销：累计、最长一帧、帧数（提交线程上）
static int g_lazy_off = -1; static uint64_t g_lazy_id; static semaphore_t g_lazy_sem;
static _Atomic int g_lazy_busy;   // 落回线程正在处理读 / 写陷阱事件：取到事件起，到这一批的落回、记账、标「读过」、放行都做完止。游戏线程在中途就被放行，单测等它归 0 再数，不按墙钟猜
static void lazy_poke(void) { semaphore_signal(g_lazy_sem); }   // 缺页里调：mach 陷入，信号安全
static int lazy_backend(void) { return t_lw_back || (atomic_load(&g_sub_thread_set) && on_sub_thread()); }
// 碰到哪几页只算那几页上的贴图，同一窗口里别的贴图不跟着走（12-14 真机：0100ACB0187C0000 一局 3 次「写其中一段」把 46 张贴图全拉回主动落回，一局又落 475 MB）。
//   读过的从此主动落回。写不算读：第一次只记着，GPU 重画之后又被写（LAZY_WRITES）才主动落回——每帧都往同一页写的，次次当场等落完更贵
static void lazy_mark(pool_t *pool, uint64_t lo, uint64_t hi, int wr) {
    uint64_t pk = (uint64_t)(uintptr_t)pool; hl_mutex_lock(&g_smu); alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &pk);
    for (uint32_t i = 0; pl && i < pl->n; i++) { const alias_pool_ent *e = &pl->e[i]; if (e->k.off >= (int64_t)hi || e->k.off + (int64_t)e->size <= (int64_t)lo) continue;
        if (wr) { uintptr_t c = (uintptr_t)nvn_hm_get(&g_lazy_wn, &e->k) + 1; nvn_hm_put(&g_lazy_wn, &e->k, (void *)c); if (c < LAZY_WRITES) continue; }
        nvn_hm_put(&g_lazy_rd, &e->k, (void *)1); }
    pthread_mutex_unlock(&g_smu);
}
static void lazy_again(pool_t *pool, uint64_t lo, uint64_t hi) {   // 窗口里还有没落的内容：清掉「已处理到哪次写」，下一帧重新分（没人读过的重设陷阱，读过的主动落）
    uint64_t pk = (uint64_t)(uintptr_t)pool; hl_mutex_lock(&g_smu); alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &pk);
    for (uint32_t i = 0; pl && i < pl->n; i++) { const alias_pool_ent *e = &pl->e[i]; if (e->k.off < (int64_t)hi && e->k.off + (int64_t)e->size > (int64_t)lo) nvn_hm_del(&g_eager_wf, &e->k); }
    pthread_mutex_unlock(&g_smu);
}
static void lazy_rel(const uint8_t *mem, uintptr_t a, uintptr_t e, uint64_t *lo, uint64_t *hi) { uintptr_t b = (uintptr_t)mem; *lo = a > b ? a - b : 0; *hi = e > b ? e - b : 0; }   // 地址段 → 池内偏移
static void *lazy_thread(void *u) {
    (void)u; pthread_setname_np("s2a.land_read"); pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); t_lw_back = 1;   // 游戏线程正等着
    for (;;) { semaphore_wait(g_lazy_sem); uint64_t id; int ev; uintptr_t ta, te;
        while (nvn_dirty_lw_take(&id, &ev, &ta, &te)) @autoreleasepool { atomic_store(&g_lazy_busy, 1);
            uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), b0 = __atomic_load_n(&g_lazy_b, __ATOMIC_RELAXED); lazy_win w = {0};
            hl_mutex_lock(&g_lzw_mu); for (uint32_t i = 0; i < g_lzw_n; i++) if (g_lzw[i].id == id) { g_lzw[i].served = 1; w = g_lzw[i]; } pthread_mutex_unlock(&g_lzw_mu);
            if (w.id) {
                tex_t t; memset(&t, 0, sizeof t); t.pool = w.pool; t.off = (int64_t)w.lo; t.mem = w.mem + w.lo; t.L.size = w.hi - w.lo; gpu_land_x(&t, 2);
                uint64_t *r = NULL, left = 0; int ns = gpw_stale(t.mem, t.L.size, &r, &left); free(r); uint64_t tl, th; lazy_rel(w.mem, ta, te, &tl, &th);
                if (ev & ~NVN_LW_EV_SAVE) lazy_mark(w.pool, tl, th, (ev & ~NVN_LW_EV_SAVE) == NVN_LW_EV_WRITE); if (ns > 0) lazy_again(w.pool, w.lo, w.hi); }
            {   // 宿主代码等到上限就先放行的：说清是哪段代码、哪几张贴图（它这次可能读到旧内容）
                static uint64_t seen; uint64_t v[NVN_LW_ST_N]; nvn_dirty_lw_stats(v);
                if (v[NVN_LW_LETGO] != seen && w.id) { seen = v[NVN_LW_LETGO]; Dl_info di = {0}; void *pc = (void *)(uintptr_t)v[NVN_LW_LETGO_PC]; int got = dladdr(pc, &di); char s[512]; int k = 0; s[0] = 0; char fnb[96]; const char *fnm = NULL; uintptr_t ffrom = 0;
                    uint64_t pkey = (uint64_t)(uintptr_t)w.pool; hl_mutex_lock(&g_smu); alias_pool_list *pl = nvn_hm_get(&g_alias_pool, &pkey);
                    for (uint32_t i = 0; pl && i < pl->n && k < (int)sizeof s - 96; i++) { const alias_pool_ent *e = &pl->e[i]; if (e->k.off >= (int64_t)w.hi || e->k.off + (int64_t)e->size <= (int64_t)w.lo) continue;
                        k += snprintf(s + k, sizeof s - k, " %ux%u format %#x at +%#llx;", e->k.d.width, e->k.d.height, e->k.d.format, (long long)e->k.off); }
                    pthread_mutex_unlock(&g_smu);
                    MLOG("【红】 landing on read: host code went on after 100 ms without waiting for the landing (%llu so far): %s %s+%#lx, frame %llu, textures held there:%s", (unsigned long long)seen, got && di.dli_fname ? strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : di.dli_fname : "?", got && (fnm = s2a_func_name(&di, (uintptr_t)pc, fnb, sizeof fnb, &ffrom)) ? fnm : "?", got && fnm && ffrom ? (unsigned long)((uintptr_t)pc - ffrom) : 0ul, (unsigned long long)atomic_load(&g_cur_frame), s); } }
            nvn_dirty_lw_release(id);   // 没有要落的（已被上传前落回等落过）也放行
            static uint64_t n; uint64_t c = ++n; if (c <= 64 || !(c & (c - 1))) { uint64_t v[NVN_LW_ST_N]; nvn_dirty_lw_stats(v);
                MLOG("GPU content landed on the first read (%s): pool %p+%#llx..%#llx, %llu KB landed in %.2f ms, frame %llu, %llu KB of it touched; %s (%llu so far, waited %.1f ms in all, longest %.2f ms)",
                    ev & NVN_LW_EV_READ ? "game read" : ev & NVN_LW_EV_WRITE ? "write over part of it" : ev & NVN_LW_EV_SYS ? "a service takes it" : ev & NVN_LW_EV_SAVE ? "a save state, not counted as a read" : "host code", (void *)w.pool, (unsigned long long)w.lo, (unsigned long long)w.hi,
                    (unsigned long long)((__atomic_load_n(&g_lazy_b, __ATOMIC_RELAXED) - b0) >> 10), (clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0) / 1e6, (unsigned long long)atomic_load(&g_cur_frame), (unsigned long long)((te - ta) >> 10), ev == NVN_LW_EV_WRITE ? "the textures on that page still count as never read until it happens again" : ev == NVN_LW_EV_SAVE ? "its textures still count as never read" : "the textures on that page land ahead of reads from now on", (unsigned long long)c, v[NVN_LW_WAIT_US] / 1e3, v[NVN_LW_WAIT_MAX] / 1e3); } }
        atomic_store(&g_lazy_busy, 0); }
    return NULL;
}
static int lazy_on(void) {
    if (g_lazy_off < 0) { const char *e = getenv("DM_NVN_LAND_LAZY"); g_lazy_off = e && atoi(e) == 0; MLOG("GPU content lands in guest memory %s", g_lazy_off ? "ahead of reads for every texture (DM_NVN_LAND_LAZY=0)" : "only once something reads it (a read waits for the landing)"); }
    if (g_lazy_off) return 0;
    static int up; if (!up) { up = semaphore_create(mach_task_self(), &g_lazy_sem, SYNC_POLICY_FIFO, 0) == KERN_SUCCESS ? 1 : -1; pthread_t th;
        if (up > 0 && pthread_create(&th, NULL, lazy_thread, NULL)) up = -1;
        if (up > 0) { pthread_detach(th); nvn_dirty_lw_enable(lazy_poke, lazy_backend);
            void (*reg)(void (*)(const void *, size_t), void (*)(const void *, size_t)) = (void (*)(void (*)(const void *, size_t), void (*)(const void *, size_t)))dlsym(RTLD_DEFAULT, "s2a_guest_land_hooks_register");
            if (reg) reg(nvn_dirty_lw_read_prep, nvn_dirty_lw_forget); else MLOG("landing on read: the runtime's read / protection hooks are not linked (unit tests only)"); }
        else MLOG("【红】 landing on read: no landing thread, every texture lands ahead of reads as before"); }
    return up > 0;
}
static void (*g_lazy_gap)(void);   // 单测停顿点：新窗口已登记、旧窗口还武装着、新陷阱还没设
static uint64_t g_lazy_edge;   // 陷阱的整页会伸出池存储、改走主动落回的次数
static int lazy_try(uint64_t pool, uint8_t *mem, uint64_t sz, uint64_t lo, uint64_t hi, int tries, int wo) {   // 给 [lo, hi) 设陷阱，碰到的旧窗口并进来。1 = 已盖住 0 = 不行（旧窗口原样留着）。wo：只拦写；并进读陷阱就整段拦读写
    pool_t *p = (pool_t *)(uintptr_t)pool; uint64_t pg = nvn_dirty_page_size(), base = (uint64_t)(uintptr_t)mem, sw[16]; int n = 0, again;   // mem：调用方取好的池存储起点（不读 p，见 lazy_win）
    // 陷阱以宿主整页为单位。池存储只按 4 KB 对齐，整页会伸出存储，罩住紧挨着的客体内存（别的池对象等）：宿主读那里（落回线程 gpu_land_x 读池对象 flags）
    //   算「自己碰到」、当场摘陷阱且不落回，这一窗口之后谁读都是 GPU 写之前的旧字节（#3574 角色身上的噪点）。伸出去的不设陷阱，照旧主动落
    if (((base + lo) & ~(pg - 1)) < base || ((base + hi + pg - 1) & ~(pg - 1)) > base + sz) { g_lazy_edge++; return 0; }
    hl_mutex_lock(&g_lzw_mu);
    do { again = 0; uint64_t pl = (base + lo) & ~(pg - 1), ph = (base + hi + pg - 1) & ~(pg - 1);   // 按整页算碰没碰到：陷阱以页为单位
        for (uint32_t i = 0; i < g_lzw_n; i++) { lazy_win *w = &g_lzw[i]; if (w->pool != p || w->served || ((base + w->hi + pg - 1) & ~(pg - 1)) <= pl || ((base + w->lo) & ~(pg - 1)) >= ph) continue;
            int in = 0; for (int k = 0; k < n; k++) in |= sw[k] == w->id; if (in) continue;
            if (w->lo <= lo && w->hi >= hi && (wo || !w->wo) && nvn_dirty_lw_armed(w->id)) { pthread_mutex_unlock(&g_lzw_mu); return 1; }   // 只拦写的盖不住要拦读的
            if (n == 16) { pthread_mutex_unlock(&g_lzw_mu); return 0; }
            sw[n++] = w->id; lo = MIN(lo, w->lo); hi = MAX(hi, w->hi); tries = MAX(tries, w->tries); wo &= w->wo; again = 1; break; } } while (again);
    uint64_t id = ++g_lazy_id; if (g_lzw_n == g_lzw_cap) { g_lzw_cap = g_lzw_cap ? 2 * g_lzw_cap : 64; if (!(g_lzw = realloc(g_lzw, g_lzw_cap * sizeof *g_lzw))) MDIE("landing window table allocation failed"); }
    g_lzw[g_lzw_n++] = (lazy_win){id, p, mem, lo, hi, 0, tries, wo, sz};   // 先登记再武装：一武装就可能有人读
    pthread_mutex_unlock(&g_lzw_mu);
    if (g_lazy_gap) g_lazy_gap();
    int ok = wo ? nvn_dirty_lw_arm_wo(mem + lo, hi - lo, id) : nvn_dirty_lw_arm(mem + lo, hi - lo, id);
    hl_mutex_lock(&g_lzw_mu);   // 旧窗口要到这时才摘：新陷阱设好之前它还武装着，有人读到它，落回线程得查得到它才会先落再放行（早摘 = 直接放行旧内容）
    for (uint32_t i = 0; i < g_lzw_n; ) { int del = !ok && g_lzw[i].id == id; for (int k = 0; k < n && ok; k++) del |= sw[k] == g_lzw[i].id; if (del) g_lzw[i] = g_lzw[--g_lzw_n]; else i++; }
    pthread_mutex_unlock(&g_lzw_mu);
    return ok;
}
static void lazy_tick_win(lazy_win w, int gone);
static void lazy_tick(void) {   // 每帧一次：被放开（宿主写、权限被改）却没落过的窗口，还有过期内容就重新武装；几次不成就把碰到的那几页上的贴图交回主动落回
    nvn_dirty_lw_reap();
    // 读存储前要证池还在：取窗口与「在途读」自增同在 g_smu 内。窗口还在表里 = 池没走收尾（lazy_pool_gone 在 g_smu 内摘窗口；池收尾先注销脏页区间，
    //   之后 lazy_try 武装必败、当场摘掉自己刚登记的窗口，且 lazy_try 与本函数同在提交线程，看不到那一瞬）；
    //   自增之后池收尾的屏障（nvn_be_alias_drop_pool 末尾等 g_land_rd_inflight 归零）要等这一窗口处理完，游戏才放存储。同 gpu_land_eager 的 zn / wn
    for (uint32_t i = 0; ; i++) { lazy_win w; hl_mutex_lock(&g_smu); hl_mutex_lock(&g_lzw_mu); if (i >= g_lzw_n) { pthread_mutex_unlock(&g_lzw_mu); pthread_mutex_unlock(&g_smu); break; }
        w = g_lzw[i]; int gone = !nvn_dirty_lw_armed(w.id); if (gone) { g_lzw[i] = g_lzw[--g_lzw_n]; i--; }
        int rd = !w.served && w.mem && (gone || w.wo); if (rd) atomic_fetch_add_explicit(&g_land_rd_inflight, 1, memory_order_acq_rel);
        pthread_mutex_unlock(&g_lzw_mu); pthread_mutex_unlock(&g_smu);
        if (rd) { lazy_tick_win(w, gone); atomic_fetch_sub_explicit(&g_land_rd_inflight, 1, memory_order_acq_rel); } }
}
static void lazy_tick_win(lazy_win w, int gone) {   // lazy_tick 的一个窗口：调用方已计入在途读
        if (!gone && w.wo && !w.served && w.mem) {   // 写陷阱：按轮主动落回已把内容落好（经别名写、陷阱留着），没有要等的了：摘掉，让出槽
            if (!gpw_any_stale(w.mem + w.lo, w.hi - w.lo)) nvn_dirty_lw_release(w.id); return; }
        if (!gone || w.served || !w.mem) return;
        if (!gpw_any_stale(w.mem + w.lo, w.hi - w.lo)) return;
        if (w.tries < 4 && lazy_try((uint64_t)(uintptr_t)w.pool, w.mem, w.sz, w.lo, w.hi, w.tries + 1, w.wo)) return;
        if (w.wo) return;   // 只拦写的挂不上：照旧按轮主动落（它本来就读过）
        uintptr_t ta, te; uint64_t tl = w.lo, th = w.hi; if (nvn_dirty_lw_touched(w.id, &ta, &te)) lazy_rel(w.mem, ta, te, &tl, &th);
        lazy_mark(w.pool, tl, th, 0); lazy_again(w.pool, w.lo, w.hi);
}
static void lazy_flush_all(void) {   // 即时存档（游戏已冻结、GPU 已做完）：压着没落的全部落进游戏内存，存下来的才是真机那一刻的内容
    uint32_t n = 0; for (uint32_t i = 0; ; i++) { hl_mutex_lock(&g_lzw_mu); if (i >= g_lzw_n) { pthread_mutex_unlock(&g_lzw_mu); break; } lazy_win w = g_lzw[i]; pthread_mutex_unlock(&g_lzw_mu);
        if (w.served || !w.mem) continue;
        nvn_dirty_lw_flush(w.mem + w.lo, w.hi - w.lo); n++; }
    if (n) MLOG("save state: %u window(s) of GPU content held back landed in guest memory first", n);
}
static void lazy_pool_gone(const void *pool) {   // under g_smu：池没了，它的窗口一起没（陷阱由 nvn_dirty_remove_range 解除）
    hl_mutex_lock(&g_lzw_mu); for (uint32_t i = 0; i < g_lzw_n; ) if (g_lzw[i].pool == pool) { nvn_dirty_lw_release(g_lzw[i].id); g_lzw[i] = g_lzw[--g_lzw_n]; } else i++; pthread_mutex_unlock(&g_lzw_mu);
}
static void gpu_land_eager(void) {
    if (g_eager_off < 0) { const char *e = getenv("DM_NVN_LAND_EAGER"); g_eager_off = e && atoi(e) == 0; }
    if (g_eager_off || !on_sub_thread()) return;
    static uint64_t last = UINT64_MAX; uint64_t f = atomic_load(&g_cur_frame); if (f == last) return; last = f; g_eager_frames++;
    hl_mutex_lock(&g_mu); uint64_t done = g_done; pthread_mutex_unlock(&g_mu);
    const int lazy = lazy_on(); uint64_t lt0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW), lt = 0; if (lazy) lazy_tick();
    lt += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - lt0;
    alias_key *ks = NULL, *zs = NULL, *ws = NULL; uint32_t n = 0, cap = 0, zn = 0, zc = 0, wn = 0, wc = 0;
    hl_mutex_lock(&g_smu);
    for (uint32_t i = 0; i < g_alias_wrote.cap; i++) {
        void *v = nvn_hm_val_at(&g_alias_wrote, i); uint64_t wf = (uint64_t)(uintptr_t)v;
        if (!wf || wf > done) continue;   // never written / last write not completed yet
        const alias_key *k = (const alias_key *)(nvn_hm_key_at_c(&g_alias_wrote, i));
        uint64_t lwf = (uint64_t)(uintptr_t)nvn_hm_get(&g_eager_wf, k);
        if (lwf >= wf) continue;   // no new completed GPU write since last eager land: do not re-check or burn cooldown
        if (lazy && !nvn_hm_get(&g_lazy_rd, k)) {   // 没人读过：不落，下面设陷阱
            if (zn == zc) { uint32_t nc = zc ? 2 * zc : 64; alias_key *q = realloc(zs, nc * sizeof *q); if (!q) break; zs = q; zc = nc; }
            zs[zn++] = *k; nvn_hm_put(&g_eager_wf, k, (void *)(uintptr_t)wf); continue; }
        uint64_t at = (uint64_t)(uintptr_t)nvn_hm_get(&g_eager_at, k);
        if (at && f + 1 - at < EAGER_EVERY) {   // 这帧不落（两轮之间）：读过的这次 GPU 写挂一次写陷阱（下面挂）；这帧就落的不挂
            if (lazy && (uint64_t)(uintptr_t)nvn_hm_get(&g_eager_wo, k) < wf) {
                if (wn == wc) { uint32_t nc = wc ? 2 * wc : 64; alias_key *q = realloc(ws, nc * sizeof *q); if (!q) break; ws = q; wc = nc; }
                ws[wn++] = *k; nvn_hm_put(&g_eager_wo, k, (void *)(uintptr_t)wf); }
            continue; }
        if (n == cap) { uint32_t nc = cap ? 2 * cap : 64; alias_key *q = realloc(ks, nc * sizeof *q); if (!q) break; ks = q; cap = nc; }
        ks[n++] = *k; nvn_hm_put(&g_eager_at, k, (void *)(uintptr_t)(f + 1)); nvn_hm_put(&g_eager_wf, k, (void *)(uintptr_t)wf);
    }
    if (!(g_eager_frames % EAGER_PRUNE)) {   // 「有人读过」的记号不清：同一描述的贴图重建后仍当有人读
        alias_key *dk = NULL; uint32_t dn = 0, dc = 0;
        for (uint32_t i = 0; i < g_eager_wf.cap; i++) { if (!nvn_hm_val_at(&g_eager_wf, i)) continue; const alias_key *k = (const alias_key *)(nvn_hm_key_at_c(&g_eager_wf, i));   // 没落过、只设过陷阱的也在这张表里（g_eager_at 是它的子集）
            if (nvn_hm_get(&g_alias_wrote, k)) continue;
            if (dn == dc) { uint32_t nc = dc ? 2 * dc : 64; alias_key *q = realloc(dk, nc * sizeof *q); if (!q) break; dk = q; dc = nc; }
            dk[dn++] = *k; }
        for (uint32_t i = 0; i < dn; i++) { nvn_hm_del(&g_eager_at, &dk[i]); nvn_hm_del(&g_eager_wf, &dk[i]); nvn_hm_del(&g_eager_wo, &dk[i]); }
        free(dk);
    }
    pthread_mutex_unlock(&g_smu);
    lt0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#if NVN_MTL_IN_TEST
    if (g_eager_test_collected) g_eager_test_collected();   // 单测固定交错点：收集完、访问池前并发 drop + free 池
#endif
    for (uint32_t i = 0; i < zn; i++) {
        pool_t *p = (pool_t *)(uintptr_t)zs[i].pool; nvn_texlayout TL; nvn_tex_layout(&zs[i].d, &TL);
        if (!p || !TL.size || zs[i].off < 0) continue;
        // 池对象是客体内存，释放后那页就没了（nvn_be_alias_drop_pool 持 g_smu 清 g_alias，之后游戏才放掉池）。对 p 的解引用一律放在 g_smu 内、且仅当该别名仍登记在 g_alias（= 池没被 drop、页还在）时做。gpw_stale 会 memcpy 读 pmem 指向的 storage（span_hash 算 hash），所以在 g_smu 内确认别名的同一临界区里把 g_land_rd_inflight 自增（与 drop 清 g_alias 互斥），drop_pool 清 g_alias 后等它归零才放 storage；解锁后只用 pmem 快照和池指针数值（作 key）
        hl_mutex_lock(&g_smu); void *o = nvn_hm_get(&g_alias, &zs[i]); int el = o && alias_wb_eligible(&zs[i], (__bridge id)o, 1) && p->mem && (uint64_t)zs[i].off + TL.size <= p->size && !(p->flags & (NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) && !nvn_sparse_pool(p); uint8_t *pmem = el ? p->mem : NULL; const uint64_t psz = el ? p->size : 0; if (el) atomic_fetch_add_explicit(&g_land_rd_inflight, 1, memory_order_acq_rel); else if (!o) atomic_fetch_add_explicit(&g_eager_skip_zn, 1, memory_order_relaxed); pthread_mutex_unlock(&g_smu); if (!el) continue;   // 主动落回本来也不管的；o 为空=池已 drop 清了 g_alias，诊断计数
        hl_mutex_lock(&g_lzw_mu); int in = 0; for (uint32_t q = 0; q < g_lzw_n && !in; q++) in = g_lzw[q].pool == p && !g_lzw[q].served && g_lzw[q].lo <= (uint64_t)zs[i].off && g_lzw[q].hi >= (uint64_t)zs[i].off + TL.size && nvn_dirty_lw_armed(g_lzw[q].id); pthread_mutex_unlock(&g_lzw_mu);
        if (in) { atomic_fetch_sub_explicit(&g_land_rd_inflight, 1, memory_order_acq_rel); continue; }   // 已经盖住：GPU 再写多少遍都不用管
#if NVN_MTL_IN_TEST
        if (g_eager_test_before_gpw) g_eager_test_before_gpw();   // 单测：inflight 已自增、读 storage 前并发 drop（修前读悬垂、修后屏障挡住）
#endif
        int ns = gpw_any_stale(pmem + zs[i].off, TL.size); atomic_fetch_sub_explicit(&g_land_rd_inflight, 1, memory_order_acq_rel); if (!ns) continue;
        if (!lazy_try(zs[i].pool, pmem, psz, (uint64_t)zs[i].off, (uint64_t)zs[i].off + TL.size, 0, 0)) {   // 盖不住：这张照旧主动落，本帧就落
            if (n == cap) { uint32_t nc = cap ? 2 * cap : 64; alias_key *q = realloc(ks, nc * sizeof *q); if (!q) break; ks = q; cap = nc; }
            ks[n++] = zs[i]; hl_mutex_lock(&g_smu); nvn_hm_put(&g_lazy_rd, &zs[i], (void *)1); nvn_hm_put(&g_eager_at, &zs[i], (void *)(uintptr_t)(f + 1)); pthread_mutex_unlock(&g_smu); }
    }
    uint64_t lv[NVN_LW_ST_N]; if (wn) nvn_dirty_lw_stats(lv); uint64_t live = wn ? lv[NVN_LW_WO_ARMED] : 0;
    for (uint32_t i = 0; i < wn; i++) {   // 读过的贴图：只拦写的陷阱。挂不上就照旧（按轮主动落）。写陷阱另有自己那一半槽（NVN_LW_WO_CAP，只数写陷阱）：没人读的贴图（上面）占的是读陷阱那一半，互不挤占
        if (live >= NVN_LW_WO_CAP) { g_wo_fail++; continue; }
        pool_t *p = (pool_t *)(uintptr_t)ws[i].pool; nvn_texlayout TL; nvn_tex_layout(&ws[i].d, &TL);
        if (!p || !TL.size || ws[i].off < 0) continue;
        hl_mutex_lock(&g_smu); void *o = nvn_hm_get(&g_alias, &ws[i]); int ok = o && p->mem && (uint64_t)ws[i].off + TL.size <= p->size && !(p->flags & (NVN_MEMORY_POOL_FLAGS_VIRTUAL | NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) && !nvn_sparse_pool(p); uint8_t *pmem = ok ? p->mem : NULL; const uint64_t psz = ok ? p->size : 0; if (ok) atomic_fetch_add_explicit(&g_land_rd_inflight, 1, memory_order_acq_rel); else if (!o) atomic_fetch_add_explicit(&g_eager_skip_wn, 1, memory_order_relaxed); pthread_mutex_unlock(&g_smu); if (!ok) continue;   // 同 zn：池解引用在 g_smu 内、别名仍登记时做；inflight 在同一临界区自增，屏障保护随后 gpw_stale 的 storage 读；o 为空=池已 drop 诊断计数
        int ns = gpw_any_stale(pmem + ws[i].off, TL.size); atomic_fetch_sub_explicit(&g_land_rd_inflight, 1, memory_order_acq_rel); if (!ns) continue;
        if (lazy_try(ws[i].pool, pmem, psz, (uint64_t)ws[i].off, (uint64_t)ws[i].off + TL.size, 0, 1)) { g_wo_n++; live++; } else g_wo_fail++;
    }
    free(ws); free(zs); lt += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - lt0; if (lazy) { g_lzt_ns += lt; g_lzt_max = MAX(g_lzt_max, lt); g_lzt_n++; }
    uint64_t b0 = g_land_b; g_land_why = "after its writes completed";
    for (uint32_t i = 0; i < n; i++) {
        pool_t *p = (pool_t *)(uintptr_t)ks[i].pool; if (!p) continue;
        tex_t t; memset(&t, 0, sizeof t); t.d = ks[i].d; t.pool = p; t.off = ks[i].off; nvn_tex_layout(&t.d, &t.L);
        hl_mutex_lock(&g_smu); void *o = nvn_hm_get(&g_alias, &ks[i]); int ok = o && p->mem && t.L.size && t.off >= 0 && (uint64_t)t.off + t.L.size <= p->size; if (ok) t.mem = p->mem + ks[i].off; pthread_mutex_unlock(&g_smu);
        if (!ok) continue;   // 同 zn：池解引用在 g_smu 内、别名仍登记时做
        gpu_land_x(&t, 1); g_eager_tex++;   // 主动回写异步：读回排进 GPU 队列、重排与写回在后台串行队列（#2583）
    }
    g_land_why = "before an upload"; free(ks);
    g_eager_b0 += g_land_b - b0;
    if (g_eager_frames <= 4 || !(g_eager_frames & (g_eager_frames - 1))) MLOG("GPU content landed after its writes completed: frame %llu, %u texture(s) checked, %llu bytes landed (%llu frames, %llu checks, %llu MB so far)",
        (unsigned long long)f, n, (unsigned long long)(g_land_b - b0), (unsigned long long)g_eager_frames, (unsigned long long)g_eager_tex, (unsigned long long)(g_eager_b0 >> 20));
    { static int bs = -1; if (bs < 0) { const char *e = getenv("DM_NVN_LAND_BARRIER_STATS"); bs = e && atoi(e) != 0; }   // 诊断：屏障是否走到；计数一直累加零语义，仅此处打印受开关，入车树含此代码、开关默认关
      if (bs && (g_eager_frames <= 4 || !(g_eager_frames & (g_eager_frames - 1)) || !(g_eager_frames % 900))) MLOG("drop-pool barrier: waited %llu time(s), longest %.1f us; eager skipped (pool dropped): zn %llu, wn %llu",
          (unsigned long long)atomic_load_explicit(&g_barrier_waits, memory_order_relaxed), atomic_load_explicit(&g_barrier_wait_ns_max, memory_order_relaxed) / 1e3,
          (unsigned long long)atomic_load_explicit(&g_eager_skip_zn, memory_order_relaxed), (unsigned long long)atomic_load_explicit(&g_eager_skip_wn, memory_order_relaxed)); }
    if (lazy && (g_eager_frames <= 4 || !(g_eager_frames & (g_eager_frames - 1)) || !(g_eager_frames % 1800))) { uint64_t v[NVN_LW_ST_N]; nvn_dirty_lw_stats(v); hl_mutex_lock(&g_smu); uint32_t rd = g_lazy_rd.n; pthread_mutex_unlock(&g_smu);
        MLOG("landing on read: frame %llu, %llu window(s) held back now (%llu set, %llu could not be, %llu left to land ahead as their pages reach past the pool storage), %u texture(s) read so far; read by the game %llu, written over %llu, taken by a service %llu, host code %llu (last at %#llx), lifted by the graphics layer itself %llu; landed on read %llu times %llu MB, waited %.1f ms in all, longest %.2f ms, %llu over 100 ms; %llu dropped as the game changed the mapping; landed ahead of reads since start %llu MB; keeping the windows cost %.3f ms a frame, longest %.2f ms, %.3f set a frame",
            (unsigned long long)f, (unsigned long long)v[NVN_LW_ARMED], (unsigned long long)v[NVN_LW_ARM], (unsigned long long)v[NVN_LW_SKIP], (unsigned long long)g_lazy_edge, rd, (unsigned long long)v[NVN_LW_READ], (unsigned long long)v[NVN_LW_WRITE], (unsigned long long)v[NVN_LW_SYS], (unsigned long long)v[NVN_LW_HOST], (unsigned long long)v[NVN_LW_HOST_PC], (unsigned long long)v[NVN_LW_SELF],
            (unsigned long long)g_lazy_n, (unsigned long long)(g_lazy_b >> 20), v[NVN_LW_WAIT_US] / 1e3, v[NVN_LW_WAIT_MAX] / 1e3, (unsigned long long)v[NVN_LW_TIMEOUT], (unsigned long long)v[NVN_LW_FORGET], (unsigned long long)((g_land_b - g_lazy_b) >> 20), g_lzt_n ? g_lzt_ns / 1e6 / (double)g_lzt_n : 0.0, g_lzt_max / 1e6, g_lzt_n ? (double)v[NVN_LW_ARM] / (double)g_lzt_n : 0.0);
        uint64_t h[NVN_LW_WO_HN], hn = 0, acc = 0; int p95 = -1; nvn_dirty_lw_wo_hist(h); for (int i = 0; i < NVN_LW_WO_HN; i++) hn += h[i];
        for (int i = 0; i < NVN_LW_WO_HN && hn; i++) { acc += h[i]; if (acc * 100 >= hn * 95) { p95 = i; break; } }
        MLOG("write trap before the eager landing: frame %llu, %llu set (%llu by the submit thread, %llu could not be), %llu write(s) waited for the landing, p95 under %llu us",
            (unsigned long long)f, (unsigned long long)v[NVN_LW_WO_ARM], (unsigned long long)g_wo_n, (unsigned long long)g_wo_fail, (unsigned long long)v[NVN_LW_WO_WAIT], p95 < 0 ? 0ull : 2ull << p95); }
}
static int tex_init_fill(const tex_t *t, id<MTLTexture> mt) {
    if (!t->mem || !t->pool || (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || t->has_layout) return 0;
    if (t->d.samples > 1 || ((int)mt.pixelFormat >= 250 && (int)mt.pixelFormat <= 262)) return 0;   // 250..262: Depth16Unorm … X24_Stencil8 (some names are macOS-only)
    int no_cpu = (t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) != 0;
    // COMPRESSIBLE is a memory-compression hint, not a data format. In a CPU_NO_ACCESS pool the game never writes the storage, so the memory may mean nothing to the CPU; in a pool the CPU writes
    // the texels are plain (upstream reference implementation, MIT: SD GUNDAM G GENERATION CROSS RAYS sets it on all 74 of its textures in CPU-writable pools, which skipping the fill left black)
    if (no_cpu && (t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE)) return 0;
    static int flush_fill = -1; if (flush_fill < 0) { const char *e = getenv("DM_NVN_FLUSH_FILL"); flush_fill = !e || atoi(e) != 0; }
    if (!no_cpu && !flush_fill) return 0;
    if (!atomic_load(&g_sub_thread_set) || !on_sub_thread()) return 0;   // the upload batch belongs to the submit thread
    if (atomic_load_explicit(&g_alias_wb_cnt, memory_order_acquire)) alias_wb_drain(1);   // a rebuild may be over evicted storage: write back now, waiting for pending writes
    gpu_land(t);   // GPU rendering over its window lands in guest memory first (see gpu_land)
    if (g_cb && (pend_hits((uint64_t)t->mem, t->L.size) || sbw_hits((uint64_t)t->mem, (uint64_t)t->mem + t->L.size) || gw_live((uint64_t)t->mem, (uint64_t)t->mem + t->L.size))) {
        if (texture_storage_load(t, mt)) return 1;
        RED_ONCE(205, "GPU-written texture pool storage cannot be decoded (ser=%llu format %#x)", (unsigned long long)t->serial, t->d.format);
    }
    // Stale runs (gpw_stale): zeroed in the masked copy and uploaded directly through pkg_upload_from (1 upload instead of per-run GPU zero blits, and exact per-GOB zeroing on 3D textures)
    const uint8_t *src = t->mem; uint8_t *masked = NULL; uint64_t *runs = NULL, sb = 0; int nr = 0;
    // The stale runs hold for a CPU-writable pool too: on the Switch the GPU's writes land in the pool's memory whatever its CPU access, here they stay in Metal storage
    //   and the guest bytes keep what was there before. It Takes Two (11-01): a 64x64 RGBA16F array of 102 faces (17 reflection cubes) built in a CPU-writable pool took
    //   7.5% Inf / NaN from its storage (faces 78-101, every level); the base pass samples it, and every surface inside those captures' radius went black (Cody's black disc).
    //   Judged by the write ledger only (gpw_stale: bytes a GPU write covered and nothing rewrote since): what the game itself wrote there is its data, NaN or not
    { static int old = -1; if (old < 0) { const char *e = getenv("DM_NVN_STALE_FILL"); old = e && atoi(e) == 1; }
        if (!old) nr = gpw_stale(t->mem, t->L.size, &runs, &sb); }
    if (nr) {
        int can = sb < t->L.size;
        uint64_t k = ++g_gpw_skips;
        if (k <= 4 || !(k & (k - 1)) || t->L.size >= (1u << 20)) MLOG("initial content: ser=%llu %ux%ux%u format %#x: %llu of its %llu bytes (%d runs) not taken from its storage: an earlier GPU write covered them (stale in guest memory), %s (%llu so far)",
            (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, (unsigned long long)sb, (unsigned long long)t->L.size, nr, can ? "zero there" : "zero instead (all of it)", (unsigned long long)k);
        if (!can) { free(runs); return 0; }
        if (!(masked = malloc(t->L.size))) MDIE("initial content check copy of %llu bytes failed", (unsigned long long)t->L.size);
        { uint8_t *pp; const uint8_t *ss = tex_src(t, t->L.size, &pp); memcpy(masked, ss, t->L.size); free(pp); }   // 诊断#f83b30：按可读截短
        for (int i = 0; i < nr; i++) memset(masked + runs[2 * i], 0, runs[2 * i + 1] - runs[2 * i]);
        src = masked;
    }
    uint64_t srclen = masked ? t->L.size : tex_rd_size(t);   // 直接读游戏内存时截到池尾（存储越过池尾，诊断#dc0920 同类）
    if (!(masked ? mem_any(src, srclen) : mem_any_touched(src, srclen))) { free(masked); free(runs); return 0; }   // 游戏内存直接判：不读未触碰页（mem_any_touched）
    // CPU_NO_ACCESS only: the game cannot have written such a pool's bytes as data, so an Inf / NaN there is leftover (Splatoon 3). A CPU-writable pool's bytes may be the
    //   game's own initial data, NaN included (a sentinel in a data texture): taken as they are, only the ledger's stale runs above are dropped
    if (no_cpu) { static int old = -1; if (old < 0) { const char *e = getenv("DM_NVN_NONFINITE_FILL"); old = e && atoi(e) == 1; }
        if (!old && fill_nonfinite(t, src, srclen, mt)) { free(masked); free(runs); static uint64_t nf; uint64_t k = ++nf; if (k <= 4 || !(k & (k - 1)) || t->L.size >= (1u << 20)) MLOG("initial content: ser=%llu %ux%ux%u format %#x not taken from its storage: it holds Inf / NaN (left in a CPU_NO_ACCESS pool), zero instead (%llu so far)",
                                                                                            (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, (unsigned long long)k); return 0; } }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    id<MTLTexture> up = masked ? pkg_upload_from(t, mt, masked) : pkg_upload(t, NULL, mt, NULL, NULL, 0, 0);
    free(masked);
    free(runs);
    if (up != mt) return 0;
    // cumulative count / bytes / submit-thread time of these fills (first 4, then at powers of two): what initial content costs before the frames it shows up in.
    // Every fill / skip of 1 MB or more gets its line too (here and above): 10-28 the Splatoon 3 plaza cube map array fill fell between the 32nd and the 64th, where no line was
    //   written, and the missing line was read as "never filled"
    static uint64_t n[2], bytes, ns; bytes += t->L.size; ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0; uint64_t k = ++n[no_cpu];
    if (k <= 4 || !(k & (k - 1)) || t->L.size >= (1u << 20)) MLOG("initial content: ser=%llu %ux%ux%u format %#x filled from its storage, %s (%llu so far; all fills %.1f MB, %.1f ms on the submit thread)", (unsigned long long)t->serial,
                                       t->d.width, t->d.height, t->d.depth, t->d.format, no_cpu ? "a CPU_NO_ACCESS pool's" : "a CPU-writable pool's, before the GPU wrote it", (unsigned long long)k, bytes / 1048576.0, ns / 1e6);
    return 1;
}

static int clear_rect_zero(int i);
static void wd_clear_x(const tex_t *t, unsigned lv, long *x0, long *x1), wd_clear_y(const tex_t *t, long *y0, long *y1);   // S2Arm widen (defined with the clear triangles)
static void wd_page_clear(id<MTL4RenderCommandEncoder> en);
static void wd_p2_self_clear(id en, const uint32_t r5[5]);   // en 不标 MTL4 协议：Metal 3 设备上 draw() 传进来的也是这个编码器，本函数只经 clr_tri 画（graphics/nvn/tools/avail_count.sh）
// Linear textures (LINEAR) in a CPU-visible pool: the game writes the pool memory directly from the CPU (SMBW's glyph cache: 2048×8192 R8, IMAGE|LINEAR, pool CPU_UNCACHED|GPU_CACHED,
// the font engine rasterizes glyphs into it on the CPU). A GPU-private texture never sees those writes → all menu / dialog text is blank. On unified memory, create a linear texture directly on the pool buffer (zero copy): the GPU reads the current content at execution time, same as NVN.
// A linear 2D texture past Metal's 2D limit that tex_linear folds (nvn_red.h nvn_fold_k): its k (> 1), else 0. The same tests as tex_linear: only such a texture's host object
//   is shorter than its descriptor
static int g_fold_any;   // a folded texture was made this run (se_need looks at texture bindings only then)
static int tex_fold_k(const tex_t *t) {
    if (!t || !(t->d.flags & NVN_TEXTURE_FLAGS_LINEAR) || (t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) return 0;   // IMAGE allowed (SMBW's glyph cache has it): image slots get zero (encode_args)
    if (t->d.target != NVN_TEXTURE_TARGET_2D || t->d.levels > 1 || t->d.samples > 1 || t->d.width > 16384 || t->d.height <= 16384) return 0;
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh); if (!bpb || bw != 1 || bh != 1) return 0;
    size_t row = t->d.stride ? t->d.stride : (size_t)t->d.width * bpb; if (row % (size_t)bpb) return 0;
    int k = nvn_fold_k(t->d.width, t->d.height, (uint32_t)(row / (size_t)bpb), 16384); return k > 1 ? k : 0;
}
static uint32_t tex_fold_pitch(const tex_t *t) { int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh); return bpb ? (uint32_t)((t->d.stride ? t->d.stride : (size_t)t->d.width * bpb) / (size_t)bpb) : 0; }
// 线性贴图建不了零拷贝视图（11-09 质量线，#255 / #262）：池里偏移或行距不合本机 Metal 的线性贴图对齐（iPhone 64 字节，Mac 宽：哈迪斯 II 一张 8x8 BGRA 行距 32），
//   或行距放不下一行 Metal 像素（上古卷轴5 A19：bytesPerRow 3840 < 5120，Metal 断言 abort）。原先前者退成私有贴图、只在建时从存储填一次，之后 CPU 写的全看不到；
//   后者直接建视图触发断言。现在这类只读线性贴图（不是线性渲染目标）在 tex_mtl_ 并进 CPU 写过的贴图那条路（打包上传：从客体内存上传、脏页重传，去混排按行距逐行拷）
// 线性贴图对齐：本机 Metal 的要求，诊断 DM_NVN_LINEAR_ALIGN=<字节> 抬高（Mac 上模拟 iPhone 的 64 字节做对照，只用于 A/B）
static NSUInteger linear_align(uint32_t pf) {   // asked per texture buffer binding and draw (#798): one Metal query per pixel format
    static long ov = -1; if (ov < 0) { const char *e = getenv("DM_NVN_LINEAR_ALIGN"); ov = e ? atol(e) : 0; }
    static _Atomic uint32_t cache[1024];
    if (pf < 1024) { uint32_t c = atomic_load_explicit(&cache[pf], memory_order_relaxed); if (c) return c; }
    NSUInteger al = [g_dev minimumLinearTextureAlignmentForPixelFormat:(MTLPixelFormat)pf]; al = ov > (long)al ? (NSUInteger)ov : al;
    if (pf < 1024 && al && al < UINT32_MAX) atomic_store_explicit(&cache[pf], (uint32_t)al, memory_order_relaxed);
    return al;
}
// A texture buffer may also be sampled as a 2D row view. Honor both alignments.
static NSUInteger tbuf_alignment(uint32_t pf) {
    static _Atomic uint32_t cache[1024];
    if (pf < 1024) { uint32_t c = atomic_load_explicit(&cache[pf], memory_order_relaxed); if (c) return c; }
    NSUInteger a = [g_dev minimumTextureBufferAlignmentForPixelFormat:(MTLPixelFormat)pf];
    NSUInteger al = linear_align(pf);
    if (a > al) al = a;
    if (pf < 1024 && al && al < UINT32_MAX) atomic_store_explicit(&cache[pf], (uint32_t)al, memory_order_relaxed);
    return al;
}
static int tex_linear_needs_upload(const tex_t *t) {
    static int off = -1; if (off < 0) { const char *e = getenv("DM_NVN_LINEAR_UPLOAD"); off = e && !strcmp(e, "0"); }   // 诊断：=0 退回旧行为（私有贴图、只填一次），只用于 A/B
    if (off) return 0;
    // IMAGE 照走：线性贴图的图像槽本来就绑零（tex_linear / encode_args），实际只被采样（哈迪斯 II 那张 8x8 是 LINEAR | IMAGE）；线性渲染目标有 GPU 写，不走
    if ((t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) != NVN_TEXTURE_FLAGS_LINEAR || !t->mem || !t->pool) return 0;
    if (t->d.target != NVN_TEXTURE_TARGET_2D || t->d.levels > 1 || t->d.samples > 1 || t->d.width > 16384 || t->d.height > 16384) return 0;   // 折叠 / 超限仍归 tex_linear
    uint32_t pf = 0; uint8_t swz[4]; int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!nvn_fmt_to_mtl(t->d.format, &pf, swz) || !pf || !bpb || bw != 1 || bh != 1 || nvn_fmt_expanded((uint32_t)t->d.format, NULL, NULL)) return 0;
    size_t row = t->d.stride ? t->d.stride : (size_t)t->d.width * bpb; void *mb; uint64_t mo;
    if (!nvn_be_addr((uint64_t)t->mem, (uint64_t)row * (t->d.height ? t->d.height : 1), &mb, &mo)) return 0;
    NSUInteger al = linear_align(pf); int pfb = mtl_pf_bytes((MTLPixelFormat)pf);
    int why = mo % al || row % al ? 1 : pfb && row < (size_t)(t->d.width ? t->d.width : 1) * pfb ? 2 : 0;
    if (why) { static int n; if (n++ < 8) MLOG("linear texture ser=%llu %ux%u format %#x offset %#llx row pitch %zu: %s, uploaded from guest memory and re-uploaded on CPU writes instead of a zero-copy view",
                                               (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (unsigned long long)mo, row, why == 1 ? [NSString stringWithFormat:@"not aligned to %lu bytes", (unsigned long)al].UTF8String : "row pitch shorter than a row of Metal pixels"); }
    return why != 0;
}
static id<MTLTexture> tex_linear(const tex_t *t) {
    // LINEAR_RENDER_TARGET is a linear layout too (SMBW's sky colour ramps: four 64×1 RGBA16F, written by the CPU every frame). Also in a pool the CPU cannot access, whose buffer holds what
    //   its storage held at creation (see tex_init_fill): Rhythm Heaven Groove's 228 linear R8 textures (sprite masks), read from files into CPU_NO_ACCESS pools, were private textures of zeros
    if (!(t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) || !t->mem || !t->pool) return nil;
    if (t->d.target != NVN_TEXTURE_TARGET_2D || t->d.levels > 1 || t->d.samples > 1) {   // a private texture: ft_add leaves linear textures out, so CPU writes after its creation never reach it
        static int red; if (!(t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS) && !red++) MLOG("【红】 linear texture ser=%llu %ux%ux%u target %d levels %u samples %d format %#x in a CPU-writable pool: only 2D / one level / one sample is made on the pool buffer, this one is a private texture and CPU writes after its creation do not show (first case)",
                                                                              (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.target, t->d.levels, t->d.samples, t->d.format);
        return nil;
    }
    // Past Metal's 2D limit (16384) a descriptor fails Metal's validation and the process aborts on the assertion (Nintendo Switch Sports 11-02: its glyph cache, a 1024×32768 R8
    //   linear 2D texture the CPU writes glyphs into, first built by wd_draw_ binding it). Too high, it is folded instead (nvn_red.h nvn_fold_k): k rows to one, W·k × ⌈H/k⌉ on the same
    //   pool bytes with a k times longer row pitch ((k − 1)·P + W wide, P the row pitch in texels), still zero copy; only the sampler-emulation variant reads it, at the logical texel (S2A.Dsh s2a_fx, nvn_mtl.m fold_of / se_bind).
    //   Too wide, or too high to fold within the limit: left to tex_desc, which reports it with its size and format and makes nothing, as every other over-limit texture
    int k = t->d.height <= 16384 ? (t->d.width > 16384 ? 0 : 1) : tex_fold_k(t);
    if (!k) return nil;   // a folded one is only sampled (not a linear render target; its image slots read / write zero, encode_args)
    uint32_t pf = 0; uint8_t swz[4]; int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
    if (!nvn_fmt_to_mtl(t->d.format, &pf, swz) || !pf || !bpb || bw != 1 || bh != 1) return nil;
    if (nvn_fmt_expanded((uint32_t)t->d.format, NULL, NULL)) return nil;   // stored expanded (fmt_unpack): not a view of the pool's bytes, uploaded (and re-uploaded on CPU writes) instead
    size_t row = t->d.stride ? t->d.stride : (size_t)t->d.width * bpb;
    uint32_t fh = ((t->d.height ? t->d.height : 1) + k - 1) / k;   // folded height; the last folded row's tail past row H is never read (s2a_ff wraps y within H)
    void *mb; uint64_t mo;
    if (!nvn_be_addr((uint64_t)t->mem, (uint64_t)row * (t->d.height ? t->d.height : 1), &mb, &mo)) { RED_ONCE(64, "linear texture storage is not in a memory pool (%ux%u format %#x)", t->d.width, t->d.height, t->d.format); return nil; }
    id<MTLBuffer> b = (__bridge id<MTLBuffer>)mb;
    if (k > 1 && mo + (uint64_t)row * k * (fh - 1) + (uint64_t)row * (k - 1) + (uint64_t)t->d.width * bpb > b.length) { RED_ONCE(139, "folded linear texture ser=%llu %ux%u: its last folded row would run past the pool buffer; not made", (unsigned long long)t->serial, t->d.width, t->d.height); return nil; }
    NSUInteger al = linear_align(pf);
    if (mo % al || row % al) { RED_ONCE(65, "linear texture offset %#llx / row pitch %zu not aligned to %lu bytes; created as a private texture (CPU writes invisible)", (unsigned long long)mo, row, (unsigned long)al); return nil; }
    NSUInteger dw = (t->d.width ? t->d.width : 1) + (NSUInteger)(k - 1) * (row / (size_t)bpb); int pfb = mtl_pf_bytes((MTLPixelFormat)pf);
    // 行距放不下一行 Metal 像素：建视图会触发 Metal 断言、整进程 abort（#262 上古卷轴5 A19：bytesPerRow 3840 < 5120）。只读的这类已在 tex_mtl_ 改走上传（tex_linear_needs_upload），到这里的是别的（渲染目标 / 图像 / 折叠）
    if (pfb && row * (NSUInteger)k < dw * (NSUInteger)pfb) { RED_ONCE(65, "linear texture ser=%llu %ux%u format %#x row pitch %zu shorter than %lu Metal pixels of %d bytes: no zero-copy view (would abort on Metal's validation); private texture", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, row, (unsigned long)dw, pfb); return nil; }
    MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:(MTLPixelFormat)pf width:dw height:fh mipmapped:NO];
    d.resourceOptions = b.resourceOptions;
    d.usage = MTLTextureUsageShaderRead | (t->d.flags & NVN_TEXTURE_FLAGS_IMAGE ? MTLTextureUsageShaderWrite : 0) | (t->d.flags & NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET ? MTLTextureUsageRenderTarget : 0);
    id<MTLTexture> lt = [b newTextureWithDescriptor:d offset:mo bytesPerRow:row * (NSUInteger)k];
    if (lt) pool_tview_note(b);   // pool_age leaves this pool resident
    if (lt && k > 1) g_fold_any = 1;
    if (lt && k > 1) { static int n; if (n++ < 8) MLOG("folded linear texture ser=%llu %ux%u format %#x: %d rows to one, %lux%lu on the pool buffer (read through the sampler-emulation variant)",
                                                       (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, k, (unsigned long)lt.width, (unsigned long)lt.height); }
    if (!lt) RED_ONCE(105, "linear texture create failed ser=%llu %ux%u format %#x pitch %zu: falls back to a private texture (CPU writes invisible)", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, row);
    return lt;
}
// CPU-written block-linear textures (WriteTexels): the game gave no packaged layout and changes the content from the CPU each frame (Engage's movie frames: a Y plane R8 + a UV plane RG8, WriteTexels every frame).
// Only packaged textures used to be uploaded from guest memory, so such a texture became a GPU-only texture whose content stayed 0. Their serials are recorded and they resolve through the packaged path (upload + re-upload on dirty pages)
// 序号集合用自己的 nvn_hmap（键混过哈希）：原先是不带回调的 CFSet，把序号原样当哈希，顺序递增的序号挤成一串相邻桶，查不在集合里的序号（几乎每次）要探到串尾
//   （照 the reference port「The set of CPU-written textures hashed by serial」，MIT：100 万次未命中、6442 个连续序号 1700 → 10 ms）。每次绑贴图都查一次（tex_mtl_ / view_pkg）
static pthread_mutex_t g_cpu_tex_mu = PTHREAD_MUTEX_INITIALIZER; static nvn_hmap g_cpu_tex;
// The GPU owns the texture's content: the write ledger holds a GPU write over its bytes that nothing rewrote since (gpw_mark / gpw_stale), or the GPU wrote it where the ledger keeps
//   no GOBs (gpw_own size 0). nvn_ft_poll in hle_nvn.c does not re-upload such a texture from guest memory: those bytes are older than what the GPU made, and its pages showed up written
//   only because the CPU wrote data beside it. Any other texture the CPU wrote after its first use is re-uploaded: on the Switch the GPU reads that very memory.
//   This used to be the host texture's usage (render target or shader writes), which every uncompressed texture that is not packaged has (tex_desc): a texture the CPU fills after it was
//   first sampled stayed what it was then. 11-05 Ocarina of Time (Switch 2): the title screen's button text was missing, its frame drawn (t_nvn_ftpoll)
int nvn_be_tex_gpu_owned(uint64_t serial) {
    hl_mutex_lock(&g_gpw_mu);
    gpw_own *o = nvn_hm_get(&g_gpw_own, &serial); int have = o != NULL; const uint8_t *mem = have ? o->mem : NULL; uint64_t size = have ? o->size : 0;
    pthread_mutex_unlock(&g_gpw_mu);
    if (!have) return 0;
    if (!size) return 1;
    uint64_t *runs = NULL, b = 0; int n = gpw_stale(mem, size, &runs, &b); free(runs);
    return n > 0;
}
// 脏页轮询用（hle_nvn.c nvn_ft_poll）：上次登记（stamp）以来写过的页，只要有一页不全落在「GPU 写过、字节还没被改」的段里，就是 CPU 另写了别处 → 不算 GPU 所有，
//   按 CPU 写过上传（转随包时 carry_gpu 留住 GPU 写过的级）。原先只要贴图里有一块 GPU 写过的还在就整张算 GPU 所有，巫师3 远景植被那种「GPU 拷进 L1、CPU 写 L0」
//   的 ASTC 贴图里 CPU 写的 L0 永远不上传（11-05 摘入 graphics/witcher3-astc 时 t_nvn_promote_keep B ③④ 红）
int nvn_be_tex_gpu_owned_since(uint64_t serial, uint64_t stamp) {
    hl_mutex_lock(&g_gpw_mu);
    gpw_own *o = nvn_hm_get(&g_gpw_own, &serial); int have = o != NULL; const uint8_t *mem = have ? o->mem : NULL; uint64_t size = have ? o->size : 0;
    pthread_mutex_unlock(&g_gpw_mu);
    if (!have) return 0;
    if (!size) return 1;
    uint64_t *runs = NULL, b = 0; int n = gpw_stale(mem, size, &runs, &b);
    if (n <= 0) { free(runs); return 0; }
    uintptr_t a = (uintptr_t)mem, pg = (uintptr_t)nvn_dirty_page_size();
    for (uintptr_t p = a & ~(pg - 1); p < a + size; p += pg) {
        if (!nvn_dirty_since((const void *)p, pg, stamp)) continue;
        uint64_t lo = MAX(p, a) - a, hi = MIN(p + pg, a + size) - a; int cov = 0;
        for (int i = 0; i < n && !cov; i++) cov = runs[2 * i] <= lo && runs[2 * i + 1] >= hi;
        if (!cov) { free(runs); return 0; }
    }
    free(runs); return 1;
}
static void tex_cpu_mark(const tex_t *t, uintptr_t kind) {
    uint64_t serial = t->serial;
    if (!serial) return;
    hl_mutex_lock(&g_cpu_tex_mu);
    if (!g_cpu_tex.klen) nvn_hm_init(&g_cpu_tex, 8);
    int added = 0;
    uintptr_t cur = (uintptr_t)nvn_hm_get(&g_cpu_tex, &serial);
    if (!cur) {
        nvn_hm_put(&g_cpu_tex, &serial, (void *)kind); added = 1;
        static int n; if (n++ < 16) MLOG("CPU-written texture ser=%llu %ux%ux%u format %#x target %d levels %u: uploaded / re-uploaded like a swizzled texture", (unsigned long long)serial, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.target, t->d.levels);
    } else if (kind == 1 && cur != 1) {
        nvn_hm_put(&g_cpu_tex, &serial, (void *)1);
    }
    pthread_mutex_unlock(&g_cpu_tex_mu);
    if (added) { hl_mutex_lock(&g_smu); g_ser_gen++; pthread_mutex_unlock(&g_smu); }   // the texture IDs that resolve to it take the slow path, which now treats it as packaged (tex_by_id view_pkg)
}
void nvn_be_tex_cpu_written(const tex_t *t) { tex_cpu_mark(t, 1); }
// 写改了的 GOB 由内容哈希判最新；写入与原字节相同的 GOB 这条路查不出（WriteTexels 写回同样的字节，少见）
void nvn_be_tex_host_write(const tex_t *t, int done) { if (t && t->mem && t->L.size) { if (done) gpw_host_write_end(t->mem, t->L.size); else gpw_host_write_begin(t->mem, t->L.size); } }
void nvn_be_tex_cpu_inferred(const tex_t *t) { tex_cpu_mark(t, 2); }
static int tex_cpu_written(uint64_t serial) {
    hl_mutex_lock(&g_cpu_tex_mu); int r = g_cpu_tex.n ? (int)(uintptr_t)nvn_hm_get(&g_cpu_tex, &serial) : 0; pthread_mutex_unlock(&g_cpu_tex_mu);
    return r;
}
// Pools a GPU write into a texture has been recorded in (upstream reference implementation, MIT, 75e5ddd8: a render target, a texture clear, a copy or downsample into a texture,
//   a shader image). Upstream keeps the flag in pool_t; here it is a set keyed by the pool object, since nvn_obj.h is an input of the direct stage key (a host change there would make
//   every game's direct library build again). Recorded at record time (hle_nvn.c) or when an image slot resolves (encode_args), cleared when the pool is finalized (nvn_be_alias_drop_pool)
static pthread_mutex_t g_pool_gpuw_mu = PTHREAD_MUTEX_INITIALIZER;
static nvn_hmap g_pool_gpuw = {.klen = 8};   // pool object → (void *)1
static _Atomic int g_pool_gpuw_new;            // a pool has had its first GPU write since cpu_unc_drop last looked
static _Atomic uint64_t g_pool_gpuw_gen = 1;   // +1 when a pool leaves the set (the per-thread cache below would otherwise hold a finalized pool's address)
void nvn_be_pool_gpu_written(const void *pool) {
    if (!pool) return;
    static __thread const void *last; static __thread uint64_t last_gen;   // the same pool again: SetRenderTargets names the same targets pass after pass
    uint64_t gen = atomic_load_explicit(&g_pool_gpuw_gen, memory_order_acquire);
    if (pool == last && gen == last_gen) return;
    uint64_t k = (uint64_t)(uintptr_t)pool; int fresh = 0;
    hl_mutex_lock(&g_pool_gpuw_mu); if (!nvn_hm_get(&g_pool_gpuw, &k)) { nvn_hm_put(&g_pool_gpuw, &k, (void *)1); fresh = 1; } pthread_mutex_unlock(&g_pool_gpuw_mu);
    if (fresh) atomic_store(&g_pool_gpuw_new, 1);
    last = pool; last_gen = gen;
}
static int pool_gpu_written(const void *pool) {
    uint64_t k = (uint64_t)(uintptr_t)pool;
    hl_mutex_lock(&g_pool_gpuw_mu); int r = g_pool_gpuw.n && nvn_hm_get(&g_pool_gpuw, &k) != NULL; pthread_mutex_unlock(&g_pool_gpuw_mu);
    return r;
}
static nvn_hmap g_cpu_unc = {.klen = 8};   // serial → pool: the uncompressed 2D textures tex_cpu_content took from their storage, which leave the CPU-written set at their pool's first GPU write (under g_cpu_tex_mu)
// CPU-written textures (NvPkg) by the sharing table's key of their storage (#768): an NvPkg is uploaded from guest memory and never sees a GPU write made through another object.
//   One storage named by an image object (IMAGE: a GPU texture in the sharing table) and by a sampled object the CPU-written rule took (tex_cpu_content: a 3D or block-compressed
//   texture whose storage held data at its first use) was two textures: the compute kernel wrote one, the shaders sampled the other, which held guest memory's bytes for good
//   (#768 Trails in the Sky the 2nd: a 3D RGBA16F volume a compute kernel writes, its deferred lighting black). The first GPU write through the shared texture makes such an
//   NvPkg that texture (cpu_key_gpu_write); tex_cpu_content takes no storage the GPU already wrote that way. NvPkgs another rule made (WriteTexels, a CPU write since init, a
//   linear texture) stay as they are: the split is logged instead (split_log). Packaged-layout textures are not kept here (game assets: no GPU texture shares their storage).
//   At most CPU_KEY_MAX objects per storage (the oldest leaves); under g_cpu_tex_mu
enum { CPU_KEY_MAX = 8 };
typedef struct { uint32_t n; uint64_t ser[CPU_KEY_MAX]; uint32_t flags[CPU_KEY_MAX]; uint8_t content[CPU_KEY_MAX], logged[CPU_KEY_MAX]; } cpu_key_set;
static nvn_hmap g_cpu_key = {.klen = sizeof(alias_key)};   // alias key → cpu_key_set *
static _Atomic uint32_t g_cpu_key_n;   // entries in g_cpu_key (the GPU-write path looks only when there are some)
static void cpu_key_add(const tex_t *t, int content) {   // content: taken from storage by tex_cpu_content
    alias_key k; alias_key_of(&k, t);
    hl_mutex_lock(&g_cpu_tex_mu);
    cpu_key_set *s = nvn_hm_get(&g_cpu_key, &k);
    if (!s && (s = calloc(1, sizeof *s))) { nvn_hm_put(&g_cpu_key, &k, s); atomic_fetch_add(&g_cpu_key_n, 1); }
    if (s) { uint32_t i = 0; while (i < s->n && s->ser[i] != t->serial) i++;
        if (i == CPU_KEY_MAX) { memmove(s->ser, s->ser + 1, (CPU_KEY_MAX - 1) * sizeof *s->ser); memmove(s->flags, s->flags + 1, (CPU_KEY_MAX - 1) * sizeof *s->flags);
            memmove(s->content, s->content + 1, CPU_KEY_MAX - 1); memmove(s->logged, s->logged + 1, CPU_KEY_MAX - 1); i = CPU_KEY_MAX - 1; }
        else if (i == s->n) s->n++;
        s->ser[i] = t->serial; s->flags[i] = t->d.flags; s->content[i] = (uint8_t)content; s->logged[i] = 0; }
    pthread_mutex_unlock(&g_cpu_tex_mu);
}
// One storage, two textures: the GPU wrote it through one (gpu: the shared texture, or a CPU-written texture of its own) and a CPU-written object over it does not see that. Once per
//   object; each kind of the other side (still an NvPkg / made a GPU texture of its own by cpu_unc_drop) × format class (block-compressed / 3D / other) logs its first 4 cases, in the
//   near-miss line's form
static uint64_t g_split_logged;   // lines logged so far (t_nvn_img_split)
static void split_log(const alias_key *k, uint64_t cser, uint32_t cflags, int pkg, const tex_t *g, int gpkg) {
    static int n[2][3]; int cls = fmt_compressed(k->d.format) ? 0 : k->d.target == NVN_TEXTURE_TARGET_3D ? 1 : 2;
    if (n[pkg][cls]++ >= 4) return;
    g_split_logged++; const nvn_texdesc *d = &k->d;
    MLOG("[alias] split pool=%#llx off=%#llx cpu=[ser%llu t%d f%d %ux%ux%u lv%u flags%#x %s] gpu=[ser%llu t%d f%d %ux%ux%u lv%u flags%#x %s]: one storage, two textures; the GPU write through one does not reach the other",
         (unsigned long long)k->pool, (unsigned long long)k->off, (unsigned long long)cser, d->target, d->format, d->width, d->height, d->depth, d->levels, cflags,
         pkg ? "CPU-written" : "own GPU texture", (unsigned long long)g->serial, g->d.target, g->d.format, g->d.width, g->d.height, g->d.depth, g->d.levels, g->d.flags, gpkg ? "CPU-written" : "shared");
}
// The GPU wrote storage k through t (alias_note_write). Through the shared texture: the CPU-written objects over it taken from storage (tex_cpu_content) resolve to that texture from
//   now on. Every other CPU-written object over it that resolves elsewhere (another rule's NvPkg, one cpu_unc_drop made its own GPU texture; or t is itself CPU-written, a write into
//   its own copy) is logged once. Submit thread (encoding)
static void cpu_key_gpu_write(const alias_key *k, const tex_t *t) {
    if (!atomic_load_explicit(&g_cpu_key_n, memory_order_relaxed)) return;
    uint64_t ser[CPU_KEY_MAX], join[CPU_KEY_MAX]; uint32_t flags[CPU_KEY_MAX]; uint8_t content[CPU_KEY_MAX], unc[CPU_KEY_MAX]; uint32_t n = 0, nj = 0; int wunc;
    hl_mutex_lock(&g_cpu_tex_mu);   // nearly every write: no CPU-written object over its storage
    cpu_key_set *s = nvn_hm_get(&g_cpu_key, k);
    if (s) for (uint32_t i = 0; i < s->n; i++) if (!s->logged[i] && s->ser[i] != t->serial) { ser[n] = s->ser[i]; flags[n] = s->flags[i]; unc[n] = nvn_hm_get(&g_cpu_unc, &s->ser[i]) != NULL; content[n++] = s->content[i]; }
    wunc = nvn_hm_get(&g_cpu_unc, &t->serial) != NULL;
    pthread_mutex_unlock(&g_cpu_tex_mu);
    if (!n) return;
    __unsafe_unretained id w = tex_get(t->serial); int wpkg = [w isKindOfClass:[NvPkg class]];
    hl_mutex_lock(&g_smu); id shared = hm_get_id(&g_alias, k); pthread_mutex_unlock(&g_smu);
    id target = wpkg ? (((NvPkg *)w)->view ? nil : w) : shared;
    if (!wpkg && !shared) return;
    for (uint32_t i = 0; i < n; i++) {
        __unsafe_unretained id o = tex_get(ser[i]);
        if (!o || o == shared || o == w) continue;
        int pkg = [o isKindOfClass:[NvPkg class]];
        // Joining an NvPkg into the writer's NvPkg shares one NvPkg between serials. cpu_unc_drop takes an NvPkg's texture for the one serial it converts (pk->tex = nil), which would
        //   leave the other serial on an NvPkg with no texture: a writer or a joiner it tracks (g_cpu_unc, 2D uncompressed) stays apart, as before; each becomes a GPU texture at that pool's first GPU write
        if (target && pkg && content[i] && !((NvPkg *)o)->view && !(wpkg && (wunc || unc[i]))) { join[nj++] = ser[i]; continue; }
        split_log(k, ser[i], flags[i], pkg, t, wpkg);
        hl_mutex_lock(&g_cpu_tex_mu); if ((s = nvn_hm_get(&g_cpu_key, k))) for (uint32_t j = 0; j < s->n; j++) if (s->ser[j] == ser[i]) s->logged[j] = 1; pthread_mutex_unlock(&g_cpu_tex_mu);
    }
    if (!nj) return;
    hl_mutex_lock(&g_cpu_tex_mu);   // out of the CPU-written set (and this table) first, as cpu_unc_drop: a resolution in between must not make the NvPkg again
    for (uint32_t i = 0; i < nj; i++) {
        if (!wpkg) { nvn_hm_del(&g_cpu_unc, &join[i]); if (g_cpu_tex.klen) nvn_hm_del(&g_cpu_tex, &join[i]); }
        if ((s = nvn_hm_get(&g_cpu_key, k))) for (uint32_t j = 0; j < s->n; j++) if (s->ser[j] == join[i]) {
            s->n--; memmove(s->ser + j, s->ser + j + 1, (s->n - j) * sizeof *s->ser); memmove(s->flags + j, s->flags + j + 1, (s->n - j) * sizeof *s->flags);
            memmove(s->content + j, s->content + j + 1, s->n - j); memmove(s->logged + j, s->logged + j + 1, s->n - j); break; } }
    if ((s = nvn_hm_get(&g_cpu_key, k)) && !s->n) { free(nvn_hm_del(&g_cpu_key, k)); atomic_fetch_sub(&g_cpu_key_n, 1); }
    pthread_mutex_unlock(&g_cpu_tex_mu);
    for (uint32_t i = 0; i < nj; i++) tex_put(join[i], target);   // the NvPkg is dropped behind the submissions that use it (obj_drop)
    static int nl; if (nl++ < 8) MLOG("storage the GPU wrote through its shared texture ser=%llu: %u CPU-written texture(s) over it resolve to that texture from now on (#768)", (unsigned long long)t->serial, nj);
}
static void pool_gpuw_drop(const void *pool) {   // the pool is finalized (nvn_be_alias_drop_pool): its address may come back as another pool
    uint64_t k = (uint64_t)(uintptr_t)pool;
    hl_mutex_lock(&g_pool_gpuw_mu); if (nvn_hm_del(&g_pool_gpuw, &k)) atomic_fetch_add(&g_pool_gpuw_gen, 1); pthread_mutex_unlock(&g_pool_gpuw_mu);
    hl_mutex_lock(&g_cpu_tex_mu);
    for (uint32_t i = 0; i < g_cpu_unc.cap;) if (nvn_hm_val_at(&g_cpu_unc, i) == pool) { uint64_t ser; memcpy(&ser, nvn_hm_key_at_c(&g_cpu_unc, i), 8); nvn_hm_del(&g_cpu_unc, &ser); } else i++;
    for (uint32_t i = 0; i < g_cpu_key.cap;) {
        alias_key ck; memcpy(&ck, nvn_hm_key_at_c(&g_cpu_key, i), sizeof ck);
        if (nvn_hm_val_at(&g_cpu_key, i) && ck.pool == k) { free(nvn_hm_del(&g_cpu_key, &ck)); atomic_fetch_sub(&g_cpu_key_n, 1); } else i++;
    }
    pthread_mutex_unlock(&g_cpu_tex_mu);
}
// Storage the CPU wrote before the texture's first use (upstream reference implementation, MIT, 37c7eaa8 + 75e5ddd8; every game). Until the GPU first uses a texture it has not written it,
//   and it writes a block-compressed one only through an uncompressed texture over the same storage (g_bcal: those are synchronized, not taken from guest memory). So a sampled block-compressed or 3D texture in a pool the CPU can write, with no packaged layout, whose storage holds data at its
//   first use (tex_mtl_, submit thread) holds what the CPU wrote, flushed or not, before or after nvnTextureInitialize: it is made CPU-written, uploaded now and re-uploaded when its pages
//   change. The one-time fill (tex_init_fill) is not enough: that GPU texture goes into the sharing table (g_alias), and a new texture object over the same storage with the same
//   description gets it back after the CPU has rewritten the storage (The Great Ace Attorney Chronicles' court-record pictures, BC1 decoded into storage it reuses: each item showed the
//   previous item's picture). An uncompressed 2D texture cannot be told from a render target by its flags, but a pool the GPU has not written (pool_gpu_written) holds only what the CPU
//   wrote: there it takes its storage the same way (Mario Kart World's terrain patches, R16 / RG8 / RGBA8 / R11G11B10F / RGBA16 in a CPU_CACHED pool, no flush: zeros, every patch flat).
//   At the pool's first GPU write such a texture becomes a GPU texture with the content it has (cpu_unc_drop); in a pool the GPU already writes it keeps the one-time fill.
//   Untouched pages are not read for the zero check (mem_any_touched, as tex_init_fill). DM_NVN_STORAGE_FIRST_USE=0 turns this off (to measure it)
static int tex_cpu_content(const tex_t *t) {
    static int on = -1; if (on < 0) { const char *e = getenv("DM_NVN_STORAGE_FIRST_USE"); on = !e || atoi(e) != 0; }
    if (!on || !t->mem || !t->pool || t->has_layout || t->d.samples > 1 || t->d.target == NVN_TEXTURE_TARGET_BUFFER) return 0;
    // Every check below only reads (none changes state), so their order does not change the answer: the per-page range scans of pending writes come last, after the format / flag /
    //   pool / sharing-table checks that turn most textures away for a few loads (#2303: scanning first, they were 3% of the submit thread on every first use)
    int unc = !fmt_compressed(t->d.format) && t->d.target != NVN_TEXTURE_TARGET_3D;
    if (unc && (fmt_depth(t->d.format) || (t->d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) || pool_gpu_written(t->pool))) return 0;   // not what only the GPU or the decoder fills
    if (t->pool->flags & (NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_VIRTUAL)) return 0;   // the CPU cannot write it (tex_init_fill fills it once) / sparse (packaged through the page table)
    // IMAGE only matters for an uncompressed texture: a shader writes a block-compressed one only through an uncompressed image over its storage (g_bcal; Pokopia gives nearly every texture IMAGE, its icons BC1 / BC7)
    if (!unc && bcal_has(t)) return 0;   // the GPU wrote this storage through such an image (No Man's Sky): its bytes come from there (bcal_sync), guest memory holds stale ones
    if ((t->d.flags & (NVN_TEXTURE_FLAGS_COMPRESSIBLE | NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_SPARSE))
        || ((t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && !fmt_compressed(t->d.format))) return 0;
    alias_key ak; alias_key_of(&ak, t);   // the GPU wrote this storage through a shared texture (an image object over it, #768): that texture holds its content, not guest memory
    hl_mutex_lock(&g_smu); int gpu = nvn_hm_get(&g_alias_wrote, &ak) != NULL; pthread_mutex_unlock(&g_smu);
    if (gpu) return 0;
    // Queued pool-buffer writes are newer than the CPU snapshot (texture relocation).
    if (g_cb && (pend_hits((uint64_t)t->mem, t->L.size) || sbw_hits((uint64_t)t->mem, (uint64_t)t->mem + t->L.size) || gw_live((uint64_t)t->mem, (uint64_t)t->mem + t->L.size))) return 0;
    if (!mem_any_touched(t->mem, tex_rd_size(t))) return 0;
    if (unc) { uint64_t ser = t->serial; hl_mutex_lock(&g_cpu_tex_mu); nvn_hm_put(&g_cpu_unc, &ser, (void *)t->pool); pthread_mutex_unlock(&g_cpu_tex_mu); }
    static uint64_t n[2]; if (n[unc]++ < 4) MLOG("texture written by the CPU before its first use ser=%llu %ux%ux%u format %#x%s pool flags %#x: uploaded from its storage, re-uploaded when it changes (%llu so far)",
                                         (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, unc ? " (uncompressed, in a pool the GPU has not written)" : "", t->pool->flags, (unsigned long long)n[unc]);
    return 1;
}
// A pool's first GPU write: what its storage holds is no longer the whole truth, so the uncompressed textures taken from it become GPU textures with the content they have (the rule in
//   a pool the GPU writes). Submit thread, as tex_cpu_content is. The NvPkg's texture is moved out of it first: its dealloc takes its texture out of the residency set
static void cpu_unc_drop(void) {
    if (!atomic_load_explicit(&g_pool_gpuw_new, memory_order_relaxed) || !atomic_exchange(&g_pool_gpuw_new, 0)) return;
    uint64_t *ser = NULL; uint32_t n = 0, cap = 0;
    hl_mutex_lock(&g_cpu_tex_mu);
    for (uint32_t i = 0; i < g_cpu_unc.cap;) {
        const void *p = nvn_hm_val_at(&g_cpu_unc, i);
        if (!p || !pool_gpu_written(p)) { i++; continue; }
        if (n == cap) { uint64_t *grown = realloc(ser, (cap = cap ? cap * 2 : 64) * sizeof *ser); if (!grown) MDIE("cpu_unc_drop: out of memory"); ser = grown; }
        uint64_t s; memcpy(&s, nvn_hm_key_at_c(&g_cpu_unc, i), 8);
        ser[n++] = s; nvn_hm_del(&g_cpu_unc, &s); if (g_cpu_tex.klen) nvn_hm_del(&g_cpu_tex, &s);
    }
    pthread_mutex_unlock(&g_cpu_tex_mu);
    if (n) {
        hl_mutex_lock(&g_smu);
        for (uint32_t i = 0; i < n; i++) {
            __unsafe_unretained id o = hm_get_id(&g_by_serial, &ser[i]);
            if (!o && g_ghost_active.n) o = hm_get_id(&g_ghost_active, &ser[i]);
            if (!o && g_ghost.n && (o = hm_get_id(&g_ghost, &ser[i])) && g_cb && on_sub_thread()) ser_map_put_locked(SR_ACTIVE, &g_ghost_active, ser[i], o);
            if ([o isKindOfClass:[NvPkg class]]) { NvPkg *pk = o; id<MTLTexture> mt = pk->view ? nil : pk->tex;
                if (mt) { rev_pkg_rebind_locked(pk, mt, nil); pk->tex = nil; tex_put_locked(ser[i], mt); } }
        }
        pthread_mutex_unlock(&g_smu);
    }
    if (n) { hl_mutex_lock(&g_smu); g_ser_gen++; pthread_mutex_unlock(&g_smu);
        static int nl; if (nl++ < 8) MLOG("a pool's first GPU write: %u uncompressed textures taken from its storage are GPU textures from now on", n); }
    free(ser);
}
static void pkg_gpu_wrote(const tex_t *t, unsigned level, unsigned layer0, unsigned nlayers, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    if (g_snap_newtex_log > 0 && t && t->serial < 100) { g_snap_newtex_log--; MLOG("即时存档诊断：GPU 写预排布贴图 ser=%llu 级 %u 区 %u,%u %ux%u", (unsigned long long)t->serial, level, x, y, w, h); }
    if (!t || !t->serial || !t->mem) return;
    gpw_mark(t, level, layer0, nlayers, x, y, w, h);   // copy / clear destination: the bytes of this rectangle (see gpw_mark)
    __unsafe_unretained id o = tex_get(t->serial); if (![o isKindOfClass:[NvPkg class]]) return;
    NvPkg *pk = o; if (pk->sparse || !pk->nph) return;
    if (!pk->pgpu && !(pk->pgpu = calloc(pk->nph, sizeof *pk->pgpu))) return;
    gw_ctx c = {t, pk->pgpu, nvn_dirty_now(), pk->nph};
    if (!w || !h) { w = MAX(t->d.width >> level, 1u); h = MAX(t->d.height >> level, 1u); x = y = 0; }
    for (unsigned k = 0; k < (nlayers ? nlayers : 1); k++) tex_rect_bytes(t, level, layer0 + k, x, y, w, h, gw_mark, &c);
    g_pkg_gpu_writes++;
}
// Partial re-upload into the texture itself (pages the CPU wrote after the GPU, see NvPkg pgpu): each rectangle's level / layer is deswizzled from guest memory once, only the rectangles go to the texture
typedef struct { unsigned level, layer; uint32_t x, y, w, h; } up_rect;
typedef struct { up_rect *r; int n, cap; } rect_list;
enum { RECT_LOOKBACK = 64 };
static void rect_add(void *u, unsigned level, unsigned layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    rect_list *L = u;
    // A 3D or deep-tiled level comes back whole for every page of it (tex_bytes_rects): copy it once, not once per page. 0100606026F12000's 1024x1024x64 volume had 1877 changed pages,
    //   1877 copies of 64 MB in one batch = 120 GB, and the GPU took about 5 s over them. Pages come in order, so a repeat is among the last few (levels and layers sharing a page)
    //   Safe to drop: the list lives within one check of one texture, and the level is read out of guest memory once, right after the list is made (pkg_upload_rects), so equal
    //   rectangles are the same bytes copied twice. No draw lies between them; a write seen by a later check makes a new list and a new copy
    for (int i = L->n - 1, k = 0; i >= 0 && k < RECT_LOOKBACK; i--, k++) { const up_rect *q = &L->r[i]; if (q->level == level && q->layer == layer && q->x == x && q->y == y && q->w == w && q->h == h) return; }
    // Pages are visited in storage order. Neighbouring pages can describe the same
    // block column. All these blits read one staging image, so take their exact union,
    // first along a row and then across complete matching rows. Never fill a hole:
    // texels between CPU writes may be owned by the GPU.
    while (L->n) {
        const up_rect *p = &L->r[L->n - 1];
        if (p->level != level || p->layer != layer) break;
        if (x >= p->x && y >= p->y && w <= p->w && h <= p->h &&
            x - p->x <= p->w - w && y - p->y <= p->h - h) return;
        if (p->y == y && p->h == h && x >= p->x && x - p->x <= p->w) {
            w = MAX(p->w, x - p->x + w); x = p->x;
        } else if (p->x == x && p->w == w && y >= p->y && y - p->y <= p->h) {
            h = MAX(p->h, y - p->y + h); y = p->y;
        } else break;
        L->n--;
    }
    if (L->n == L->cap) { int nc = L->cap ? 2 * L->cap : 16; up_rect *nr = realloc(L->r, (size_t)nc * sizeof *nr); if (!nr) return; L->r = nr; L->cap = nc; }
    L->r[L->n++] = (up_rect){level, layer, x, y, w, h};
}
static int pkg_upload_rects(const tex_t *t, id<MTLTexture> mt, const rect_list *L) {   // 0 = done
    int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh); if (!bpb) return 1;
    { uint32_t upf; int ubpp; if (fmt_unpack(t->d.format, &upf, &ubpp)) return 1; }   // stored in another format (fmt_unpack): the caller re-uploads it whole
    up_begin();
    for (int i = 0; i < L->n; i++) {
        const up_rect *q = &L->r[i]; int dup = 0; for (int j = 0; j < i; j++) dup |= L->r[j].level == q->level && L->r[j].layer == q->layer; if (dup) continue;   // one deswizzle per level and layer
        uint32_t w = MAX(t->d.width >> q->level, 1u), h = MAX(t->d.height >> q->level, 1u), z = t->d.target == 2 ? MAX(t->d.depth >> q->level, 1u) : 1;
        size_t pitch = (size_t)((w + bw - 1) / bw) * bpb, rows = (h + bh - 1) / bh;
        id<MTLBuffer> stg = [g_dev newBufferWithLength:pitch * rows * z options:MTLResourceStorageModeShared];
        if (!stg) return 1;
        res_add(stg); up_keep_add(stg);
        { uint8_t *pp; const uint8_t *ss = tex_src(t, t->L.size, &pp); int bad = nvn_deswizzle(&t->d, q->level, q->layer, ss, stg.contents, pitch); free(pp);   // 诊断#f83b30：按可读截短
          if (bad) { RED_ONCE(98, "partial re-upload: deswizzle failed format %#x target %d", t->d.format, t->d.target); return 1; } }
        for (int j = i; j < L->n; j++) { const up_rect *r = &L->r[j]; if (r->level != q->level || r->layer != q->layer) continue;
            size_t off = (size_t)(r->y / bh) * pitch + (size_t)(r->x / bw) * bpb; g_bp_up_bytes += (size_t)((r->w + bw - 1) / bw) * bpb * ((r->h + bh - 1) / bh) * z;
            up_blit_add_at(stg, off, pitch, pitch * rows, MTLSizeMake(r->w, r->h, z), mt, t->d.target == 2 ? 0 : r->layer, r->level, r->x, r->y); }
    }
    [g_up_texs addObject:mt];
    if (!g_cb) up_flush();
    return 0;
}
// A GPU-only texture turning packaged (the CPU wrote its storage after it was first resolved: nvn_be_tex_cpu_written) is uploaded whole from guest memory, but what a GPU write
//   (copy / clear destination, attachment, image store) put into it is only in the old host texture: its guest bytes are stale (gpw_stale). Those texels are copied from the old
//   texture into the new one, in command order after the upload batch, and noted as GPU-written (pkg_gpu_wrote → NvPkg pgpu), so a later re-upload keeps them too. As Ryujinx's
//   TextureGroup: a CPU write synchronizes the subresources it touched again, those the GPU modified keep the GPU's content.
//   The Witcher 3 (11-04, Kaer Morhen): a new full-chain ASTC texture takes levels 1 on by CopyTextureToTexture from the old one, then the CPU writes level 0 from the file; uploaded
//   whole, levels 1 on were the zeros of guest memory, decoded as the ASTC error colour (magenta foliage in the distance)
typedef struct { const tex_t *t; __unsafe_unretained id<MTLTexture> from, to; uint64_t rects; } carry_ctx;
static void carry_rect(void *u, unsigned level, unsigned layer, uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
    carry_ctx *c = u; int d3 = c->t->d.target == 2; uint32_t z = d3 ? MAX(c->t->d.depth >> level, 1u) : 1;
    enc_b_copy_texture(blit(), c->from, d3 ? 0 : layer, level, MTLOriginMake(x, y, 0), MTLSizeMake(w, h, z), c->to, d3 ? 0 : layer, level, MTLOriginMake(x, y, 0));
    pkg_gpu_wrote(c->t, level, d3 ? 0 : layer, 1, x, y, w, h); c->rects++;
}
static uint64_t g_carry_tex, g_carry_rects, g_carry_scaled;
static int copy_t2t_draw(id<MTLTexture> s, id<MTLTexture> d, unsigned sl, unsigned ss, unsigned dl, unsigned ds, const NVNcopyRegion *sr, const NVNcopyRegion *dr, int linear, int mirror);
// The old host texture is the same texture at another storage size (internal resolution S2A_RES_SCALE / widen: storage ≠ the game's size, D-W6RA: 1.5× a 800x450 target is
//   1200x675): every level / layer is drawn back to the game's size into a scratch of the new texture's shape (linear, as the readback copy_t2b), the rectangles are carried
//   from that. nil = another shape in any other way, or the draw could not be made (copy_t2t_draw's reason)
static id<MTLTexture> carry_rescaled(id<MTLTexture> to, id<MTLTexture> from) {
    if (from.pixelFormat != to.pixelFormat || from.depth != to.depth || from.arrayLength != to.arrayLength || from.mipmapLevelCount != to.mipmapLevelCount
        || from.textureType != to.textureType || from.sampleCount != to.sampleCount || to.textureType == MTLTextureType3D) return nil;
    MTLTextureDescriptor *d = [MTLTextureDescriptor new];
    d.textureType = to.textureType; d.pixelFormat = to.pixelFormat; d.width = to.width; d.height = to.height; d.arrayLength = to.arrayLength;
    d.mipmapLevelCount = to.mipmapLevelCount; d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; d.storageMode = MTLStorageModePrivate;
    id<MTLTexture> mid = [g_dev newTextureWithDescriptor:d]; if (!mid) return nil;
    res_add(mid); defer_obj_release(mid);
    NSUInteger nz = to.textureType == MTLTextureTypeCube ? 6 : to.textureType == MTLTextureTypeCubeArray ? to.arrayLength * 6 : to.arrayLength;
    for (unsigned l = 0; l < to.mipmapLevelCount; l++) {
        NVNcopyRegion sr = {0, 0, 0, (int)MAX(from.width >> l, 1u), (int)MAX(from.height >> l, 1u), 1}, dr = {0, 0, 0, (int)MAX(to.width >> l, 1u), (int)MAX(to.height >> l, 1u), 1};
        for (unsigned z = 0; z < nz; z++) if (!copy_t2t_draw(from, mid, l, z, l, z, &sr, &dr, 1, 0)) return nil;
    }
    return mid;
}
static void carry_gpu(const tex_t *t, id<MTLTexture> to, id<MTLTexture> old, const uint64_t *runs, int n, uint64_t bytes) {
    id<MTLTexture> mid = old.width != to.width || old.height != to.height ? carry_rescaled(to, old) : nil, from = mid ? mid : old;   // (参数不能改：本文件参数由调用方持有)
    if (mid) g_carry_scaled++;
    if (from.pixelFormat != to.pixelFormat || from.width != to.width || from.height != to.height || from.depth != to.depth || from.arrayLength != to.arrayLength
        || from.mipmapLevelCount != to.mipmapLevelCount || from.textureType != to.textureType || from.sampleCount != to.sampleCount) {
        RED_ONCE(166, "texture ser=%llu turned packaged: its old host texture has another shape (format %lu → %lu, %lux%lu → %lux%lu, levels %lu → %lu), the %llu bytes the GPU wrote are not carried over",
                 (unsigned long long)t->serial, (unsigned long)from.pixelFormat, (unsigned long)to.pixelFormat, (unsigned long)from.width, (unsigned long)from.height, (unsigned long)to.width,
                 (unsigned long)to.height, (unsigned long)from.mipmapLevelCount, (unsigned long)to.mipmapLevelCount, (unsigned long long)bytes);
        return;
    }
    carry_ctx c = {t, from, to, 0};
    for (int i = 0; i < n; i++) tex_bytes_gobs(t, runs[2 * i], runs[2 * i + 1], carry_rect, &c);
    uint64_t k = ++g_carry_tex; g_carry_rects += c.rects;
    if (k <= 4 || !(k & (k - 1))) MLOG("texture ser=%llu %ux%ux%u format %#x levels %u turned packaged after GPU writes: %llu bytes (%llu rectangles) taken from its old host texture, the rest uploaded from guest memory (%llu textures, %llu rectangles so far; %llu textures drawn back from a resized storage first)",
                                       (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.levels, (unsigned long long)bytes, (unsigned long long)c.rects, (unsigned long long)k, (unsigned long long)g_carry_rects, (unsigned long long)g_carry_scaled);
}
static id<MTLTexture> tex_mtl_(const tex_t *ct, int initial_clear);
static id<MTLTexture> tex_mtl_access(const tex_t *ct, int initial_clear);
// NVN formats whose Metal format is the other one of an sRGB / linear pair (g_pfv_srgb) of a format's Metal format: up to 4, zero-terminated (an RGBA8 texture has RGBA8_SRGB and RGBX8_SRGB)
//   (upstream reference implementation, MIT, 92f223a7)
static const uint8_t *srgb_twins(uint32_t f) {
    static uint8_t tw[256][5]; static dispatch_once_t once;
    dispatch_once(&once, ^{
        for (int a = 1; a < 256; a++) { uint32_t pa = 0, pb = 0; uint8_t sw[4]; int n = 0;
            if (!nvn_fmt_to_mtl((uint32_t)a, &pa, sw) || !pa) continue;
            for (int b = 1; b < 256 && n < 4; b++) {
                if (b == a || !nvn_fmt_to_mtl((uint32_t)b, &pb, sw) || !pb || pa == pb) continue;
                for (size_t i = 0; i < sizeof g_pfv_srgb / sizeof *g_pfv_srgb; i++)
                    if ((pa == g_pfv_srgb[i].a && pb == g_pfv_srgb[i].b) || (pa == g_pfv_srgb[i].b && pb == g_pfv_srgb[i].a)) { tw[a][n++] = (uint8_t)b; break; }
            }
        }
    });
    return f < 256 ? tw[f] : tw[0];
}
static id<MTLTexture> tex_peek(const tex_t *t);   // below: what a render target's format and sample count will be, nothing made
static uint64_t g_tex_mtl_n;   // calls (tests)
// ② 解析出的 BC 贴图 r：同存储上 GPU 写过、比它已同步的新的层，按层拷过来（见 g_bcal）。只在提交线程的提交里（拷贝排进命令顺序），前瞻不做
static id<MTLTexture> bcal_src(const tex_t *w) {   // 写它的那张未压缩贴图现在的 Metal 贴图：按序号，对象没了按共享表（同存储同描述）
    id o = tex_get(w->serial);
    if (!o) { alias_key k; alias_key_of(&k, w); hl_mutex_lock(&g_smu); o = hm_get_id(&g_alias, &k); pthread_mutex_unlock(&g_smu); }
    if ([o isKindOfClass:[NvPkg class]]) o = ((NvPkg *)o)->tex;
    id<MTLTexture> m = [o conformsToProtocol:@protocol(MTLTexture)] ? o : nil; while (m.parentTexture) m = m.parentTexture; return m;
}
static void bcal_seen_mark(uint64_t k, const pool_t *pool) {   // ③ 这段存储解析过 BC 贴图：之后的写让它重新解析。登记过的无锁跳过
    unsigned h = bcal_h(k); if (atomic_load_explicit(&g_bcal_seen_c[h], memory_order_relaxed) == k) return;
    hl_mutex_lock(&g_bcal_mu);
    if (!nvn_hm_get(&g_bcal_seen, &k)) nvn_hm_put(&g_bcal_seen, &k, (void *)pool);
    bcal_e *e = nvn_hm_get(&g_bcal, &k); if (e) atomic_store(&e->seen, 1);
    atomic_store_explicit(&g_bcal_seen_c[h], k, memory_order_relaxed);
    pthread_mutex_unlock(&g_bcal_mu);
}
static bcal_e *bcal_find(uint64_t k) {   // 这段存储的记账：正向缓存 → 「这里没记账」缓存 → 慢路查表
    unsigned h = bcal_h(k); bcal_e *e = atomic_load_explicit(&g_bcal_wc[h], memory_order_acquire);
    if (e && e->key == k) return e;
    uint64_t tag = k | atomic_load_explicit(&g_bcal_cgen, memory_order_relaxed) << 48; if (atomic_load_explicit(&g_bcal_neg[h], memory_order_relaxed) == tag) return NULL;
    hl_mutex_lock(&g_bcal_mu);
    if ((e = nvn_hm_get(&g_bcal, &k))) atomic_store_explicit(&g_bcal_wc[h], e, memory_order_release); else atomic_store_explicit(&g_bcal_neg[h], tag, memory_order_relaxed);
    pthread_mutex_unlock(&g_bcal_mu); return e;
}
// 按层「未压缩贴图 → 缓冲 → BC 贴图」：todo 里的 n 层，拷过的记进 s（g_bcal_mu 下）
static void bcal_copy(const tex_t *t, id<MTLTexture> dst, NvPkg *pk, const tex_t *ew, const uint64_t elg[16], const unsigned *todo, unsigned n, bcal_s *s, id<MTLTexture> kept) {
    id<MTLTexture> src = bcal_src(ew);
    // 写入者的贴图对象已经 Finalize（按序号 / 共享表取不到）：用记账时留住的那张。它已移出驻留集：本次提交里重新常驻，提交做完再移出（引用仍由记账留着）
    if (!src && kept) { src = kept; res_add(src); defer_obj_release(src);
        static uint64_t nk; if (!nk++) MLOG("block-compressed texture ser=%llu: the uncompressed texture ser=%llu the GPU wrote its storage through is already finalized; its bytes are taken from the Metal texture kept since that write (first case)",
                                           (unsigned long long)t->serial, (unsigned long long)ew->serial); }
    // 两种取不到分开报，带写入者的格式与尺寸（#472 DQ7 重制光源贴图错：日志只有一句，分不清是哪种，本机按「写入贴图先释放」复现不出）
    if (!src) { RED_ONCE(175, "block-compressed texture ser=%llu: the uncompressed texture ser=%llu (format %#x %ux%u) the GPU wrote its storage through has no host texture, its bytes are not taken", (unsigned long long)t->serial, (unsigned long long)ew->serial, ew->d.format, ew->d.width, ew->d.height); return; }
    if (src.pixelFormat == dst.pixelFormat) { RED_ONCE(182, "block-compressed texture ser=%llu (format %#x %ux%u): the texture ser=%llu (format %#x %ux%u) the GPU wrote its storage through resolved to the same Metal format %lu, not a byte copy; its bytes are not taken", (unsigned long long)t->serial, t->d.format, t->d.width, t->d.height, (unsigned long long)ew->serial, ew->d.format, ew->d.width, ew->d.height, (unsigned long)src.pixelFormat); return; }
    int bw = 1, bh = 1, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh), virt = (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) || nvn_sparse_pool(t->pool);
    uint64_t tot = 0; for (unsigned i = 0; i < n; i++) tot += (uint64_t)MAX(ew->d.width >> todo[i], 1u) * MAX(ew->d.height >> todo[i], 1u) * (uint64_t)bpb;
    id<MTLBuffer> buf = [g_dev newBufferWithLength:tot options:MTLResourceStorageModePrivate];
    if (!buf) { RED_ONCE(176, "block-compressed texture ser=%llu: no %llu-byte staging buffer for the levels the GPU wrote", (unsigned long long)t->serial, (unsigned long long)tot); return; }
    res_add(buf); uint64_t off = 0; unsigned done = 0;
    for (unsigned i = 0; i < n; i++) { unsigned l = todo[i];
        if (!virt) {   // 这一层的存储在那次写之后被 CPU 改写过（GOB 不再陈旧）：以游戏内存为准，不拷
            uint64_t lo = nvn_tex_level_offset(&t->d, l), hi = l + 1 < t->d.levels ? nvn_tex_level_offset(&t->d, l + 1) : t->L.size, *runs = NULL, bytes = 0;
            gpw_stale(t->mem + lo, hi > lo ? hi - lo : 0, &runs, &bytes); free(runs); if (!bytes) continue; }
        NSUInteger ww = MAX(ew->d.width >> l, 1u), wh = MAX(ew->d.height >> l, 1u), row = ww * (NSUInteger)bpb, img = row * wh;
        if (l >= src.mipmapLevelCount || l >= dst.mipmapLevelCount || MAX(src.width >> l, (NSUInteger)1) != ww || MAX(src.height >> l, (NSUInteger)1) != wh) continue;
        enc_b_copy_texture_buffer(blit(), src, 0, l, MTLOriginMake(0, 0, 0), MTLSizeMake(ww, wh, 1), buf, off, row, img);
        enc_b_copy_buffer_texture(blit(), buf, off, row, img, MTLSizeMake(MAX(dst.width >> l, (NSUInteger)1), MAX(dst.height >> l, (NSUInteger)1), 1), dst, 0, l, MTLOriginMake(0, 0, 0));
        if (pk) pkg_gpu_wrote(t, l, 0, 1, 0, 0, 0, 0);   // a packaged texture's re-upload keeps these texels (NvPkg pgpu)
        off += img; done++; }
    defer_obj_release(buf);
    hl_mutex_lock(&g_bcal_mu); for (unsigned i = 0; i < n; i++) s->lgen[todo[i]] = elg[todo[i]]; pthread_mutex_unlock(&g_bcal_mu);
    uint64_t c = g_bcal_copies += done;
    if (done && (c <= 4 || !(c & (c - 1)))) MLOG("block-compressed texture ser=%llu format %#x %ux%u: %u level(s) taken byte for byte from the uncompressed texture ser=%llu (format %#x) the GPU wrote over its storage (%llu levels so far)",
                                                   (unsigned long long)t->serial, t->d.format, t->d.width, t->d.height, done, (unsigned long long)ew->serial, ew->d.format, (unsigned long long)c);
}
static void bcal_sync(const tex_t *t, id<MTLTexture> r) {
    if (!r || g_bcal_off || !t->mem || !t->pool || !g_cb || !on_sub_thread()) return;
    uint64_t k = (uint64_t)(uintptr_t)t->mem;
    bcal_seen_mark(k, t->pool);
    if (!atomic_load_explicit(&g_bcal_n, memory_order_relaxed)) return;
    bcal_e *pe = bcal_find(k); if (!pe) return;
    uint64_t mg = atomic_load(&pe->maxgen);
    if (atomic_load_explicit(&pe->s_ser, memory_order_relaxed) == t->serial && atomic_load_explicit(&pe->s_r, memory_order_relaxed) == (__bridge const void *)r
        && atomic_load_explicit(&pe->s_gen, memory_order_relaxed) == mg) return;   // 这张已同步到最新、解析结果没换
    tex_t ew; uint64_t elg[16]; bcal_snap(pe, &ew, elg);
    id<MTLTexture> dst = r; while (dst.parentTexture) dst = dst.parentTexture;
    __unsafe_unretained id o = tex_get(t->serial); NvPkg *pk = [o isKindOfClass:[NvPkg class]] ? o : nil;
    unsigned todo[16], n = 0; bcal_s *s;
    hl_mutex_lock(&g_bcal_mu);
    if (!(s = nvn_hm_get(&g_bcal_sync, &t->serial))) { if (!(s = calloc(1, sizeof *s))) MDIE("block-compressed alias table allocation failed"); nvn_hm_put(&g_bcal_sync, &t->serial, s); }
    if (s->dst != (__bridge const void *)dst) { memset(s->lgen, 0, sizeof s->lgen); s->dst = (__bridge const void *)dst; }
    for (unsigned l = 0; l < 16; l++) if (elg[l] > s->lgen[l] && bcal_level_ok(&ew, t, l)) todo[n++] = l;
    id<MTLTexture> kept = n && pe->wtex && atomic_load(&pe->wser) == ew.serial ? (__bridge id<MTLTexture>)pe->wtex : nil;   // 锁下取强引用（换写入者也在锁下释放旧的）
    pthread_mutex_unlock(&g_bcal_mu);
    if (n) bcal_copy(t, dst, pk, &ew, elg, todo, n, s, kept);   // 拷不成（没有来源贴图 / 暂存缓冲）也记成已看过：不在每次解析时重试
    atomic_store(&pe->s_ser, t->serial); atomic_store(&pe->s_r, (__bridge const void *)r); atomic_store(&pe->s_gen, mg);   // mg 取在拷之前：其间的新写下次再看
}
static id<MTLTexture> tex_mtl(const tex_t *ct) { return tex_mtl_access(ct, 0); }
static id<MTLTexture> tex_mtl_access(const tex_t *ct, int initial_clear) { AP_B; g_tex_mtl_n++; uint64_t stl0 = stl_now(); id<MTLTexture> r = tex_mtl_(ct, initial_clear); stl_add(STL_TEXMTL, stl0); if (r && ct && fmt_compressed(ct->d.format)) bcal_sync(ct, r); AP_E(4); return r; }
// A sparse texture is bound from its first level whose pages, and those of every smaller level, are all mapped: a view of levels [r, n) samples as with a minimum LOD of r.
// The translator drops TEX's LOD clamp and residency predicate, so Monster Hunter Rise's streamed textures were sampled at levels it had not mapped yet; those read 0, which ASTC
// decodes as its error colour (magenta clothes on the title screen). Single-layer 2D textures only; the view follows each upload, as the mappings change only with one
static void sparse_view(NvPkg *pk, const tex_t *t) {
    unsigned n = (unsigned)pk->tex.mipmapLevelCount, r = n;
    if (t->d.target == NVN_TEXTURE_TARGET_2D && n > 1)
        while (r > 0) { uint64_t lo = nvn_tex_level_offset(&t->d, r - 1), hi = r < n ? nvn_tex_level_offset(&t->d, r) : t->L.size;
            if (!nvn_sparse_mapped(t->pool, (uint64_t)(uintptr_t)t->mem + lo, hi - lo)) break;
            r--; }
    else r = 0;
    if (r == n) r = n - 1;   // nothing mapped: the smallest level (reads 0)
    if (pk->view) defer_obj_unref(pk->view);   // a view shares its texture's allocation: drop only the reference, the residency set keeps the texture
    pk->view = r ? mtl_view(pk->tex, pk->tex.pixelFormat, pk->tex.textureType, NSMakeRange(r, n - r), NSMakeRange(0, 1)) : nil;
    if (r != (unsigned)pk->vbase) { static int nl; if (nl++ < 6) MLOG("sparse texture ser=%llu %ux%u: sampled from level %u of %u (finer levels not mapped)", (unsigned long long)t->serial, t->d.width, t->d.height, r, n); }
    pk->vbase = (int)r;
}
// 稀疏贴图上传以来干不干净（马车世界缺口 ①）：原先每次提交逐页走整段页表（nvn_sparse_since：映射变过 + 背后物理页写过），上游读数这一项占提交线程一半，
//   一张 8192x8192x68 的地形数组一次约 140 万页。上次整段走得出「干净」时记下当时的映射日志序号与背后的物理段；之后日志里没有和本贴图重叠的映射请求，
//   就只查这些物理段写没写过（nvn_dirty_since 先看整段范围的最大写代数）。有重叠请求 / 日志转过一圈 / 段太多 → 照旧整段走。
//   不干净时清掉缓存：同步（stex_sync / 整张重传）之后第一次检查整段走，按新的 vgen / stamp 重建
int nvn_sparse_since(const void *pool, uint64_t a, uint64_t n, uint64_t gen, uint64_t stamp);
uint64_t nvn_sparse_log_seq(const void *pool); int nvn_sparse_log_hit(const void *pool, uint64_t *seq, uint64_t a, uint64_t n); int nvn_sparse_runs(const void *pool, uint64_t a, uint64_t n, uint64_t (*out)[2], int max);
enum { PKG_RUNS_MAX = 16384 };
static uint64_t g_spc_fast, g_spc_walk;   // 读数：走缓存的物理段 / 整段走页表的次数（提交线程）
static int pkg_sparse_clean(NvPkg *pk, const tex_t *t) {
    uint64_t a = (uint64_t)(uintptr_t)t->mem, n = t->L.size;
    if (pk->nruns > 0 && !nvn_sparse_log_hit(t->pool, &pk->lseq, a, n)) {
        g_spc_fast++;
        for (int i = 0; i < pk->nruns; i++) if (nvn_dirty_since((const void *)(uintptr_t)pk->runs[i][0], (size_t)pk->runs[i][1], pk->stamp)) { pk->nruns = 0; return 0; }
        return 1;
    }
    g_spc_walk++;
    uint64_t sq = nvn_sparse_log_seq(t->pool);   // 先取序号再走：走的期间来的映射请求序号 ≥ sq，下次按重叠算
    int clean = !nvn_sparse_since(t->pool, a, n, pk->vgen, pk->stamp);
    if (!clean) { pk->nruns = 0; return 0; }
    if (pk->nruns == 0) {
        static uint64_t (*buf)[2]; if (!buf && !(buf = malloc(PKG_RUNS_MAX * sizeof *buf))) return 1;   // 提交线程专用的暂存
        int k = nvn_sparse_runs(t->pool, a, n, buf, PKG_RUNS_MAX);
        if (k > 0) { uint64_t (*r)[2] = realloc(pk->runs, (size_t)k * sizeof *r); if (r) { memcpy(r, buf, (size_t)k * sizeof *r); pk->runs = r; pk->nruns = k; pk->lseq = sq; } }
        else if (k < 0) pk->nruns = -1;   // 段太多：本次同步之内不缓存（同步后重来）
    }
    return 1;
}
// A texture read through a virtual pool's page table (vpkg in tex_mtl_) over storage the GPU wrote through a shared texture (#2382, see g_vpw): on the console the GPU write went
//   into the same pages, so the texture reads what was drawn. Here the drawing is only in the shared texture, so the texture resolves to it, as one over a physical pool does
//   (the sharing table lookup below), while no mapping in its range changed and the CPU wrote none of its physical pages since that write; otherwise the pages decide (nil)
static id vpkg_gpu_shared(const tex_t *t) {
    if (!atomic_load_explicit(&g_vpw_n, memory_order_relaxed)) return nil;
    alias_key ak; alias_key_of(&ak, t);
    hl_mutex_lock(&g_smu);
    __unsafe_unretained id cur = hm_get_id(&g_alias, &ak); const vpw_rec *w = cur ? nvn_hm_get(&g_vpw, &ak) : NULL;
    id sh = w && w->o == (__bridge const void *)cur ? cur : nil; vpw_rec wr = sh ? *w : (vpw_rec){0};
    NSData *edges = (__bridge NSData *)wr.edges;   // 在锁内持有，页表查询在锁外
    pthread_mutex_unlock(&g_smu);
    if (!sh || ![sh conformsToProtocol:@protocol(MTLTexture)]) return nil;
    uint64_t a = (uint64_t)(uintptr_t)t->mem, n = t->L.size;
    if (wr.declined || vp_contents_changed(t->pool, a, n, wr.gen, wr.stamp, edges)) {   // remapped, or the CPU wrote a page behind it, after the GPU write: the pages hold the newer content
        hl_mutex_lock(&g_smu); vpw_rec *d = nvn_hm_get(&g_vpw, &ak); if (d && d->o == wr.o && d->gen == wr.gen && d->stamp == wr.stamp) d->declined = 1; pthread_mutex_unlock(&g_smu);
        return nil;
    }
    hl_mutex_lock(&g_smu);
    if (hm_get_id(&g_alias, &ak) != sh) { pthread_mutex_unlock(&g_smu); return nil; }   // taken over meanwhile
    if (hm_get_id(&g_by_serial, &t->serial) != sh) tex_put_locked(t->serial, sh);   // an NvPkg made before the write is dropped (deferred, as any replaced entry)
    nvn_hm_put(&g_alias_seen, &ak, (void *)(uintptr_t)(g_fence + 1));
    vpsh_rec *r = nvn_hm_get(&g_vpsh, &t->serial);
    if (!r) { if (!(r = calloc(1, sizeof *r))) MDIE("virtual-pool shared texture table allocation failed"); nvn_hm_put(&g_vpsh, &t->serial, r); atomic_fetch_add(&g_vpsh_n, 1); }
    *r = (vpsh_rec){t->pool, a, n, wr.gen, wr.stamp, (__bridge const void *)sh, g_cb && on_sub_thread() ? g_pkg_epoch : 0, g_vpw_fresh};
    pthread_mutex_unlock(&g_smu);
    static _Atomic uint64_t nl; if (atomic_fetch_add(&nl, 1) < 4) MLOG("texture ser=%llu %ux%u format %#x read through a virtual pool's page table: the GPU drew over its storage through a shared texture, which it reads (#2382)",
                                                                     (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format);
    return sh;
}
// A mapping change in the range of a texture vpkg_gpu_shared resolved: the serial is dropped and resolves again, from its pages if they changed (submit thread, with cpu_unc_drop)
static void vpsh_sweep(void) {
    static uint64_t seen;
    if (!atomic_load_explicit(&g_vpsh_n, memory_order_relaxed)) return;
    uint64_t g = nvn_sparse_gen(); if (g == seen) return; seen = g;
    hl_mutex_lock(&g_smu);
    if (!g_vpsh.n) { pthread_mutex_unlock(&g_smu); return; }
    uint32_t n = 0; vpsh_rec *rs = malloc((size_t)g_vpsh.n * sizeof *rs); uint64_t *ks = malloc((size_t)g_vpsh.n * sizeof *ks);
    if (!rs || !ks) MDIE("vpsh_sweep: out of memory");
    for (uint32_t i = 0; i < g_vpsh.cap; i++) {
        vpsh_rec *r = nvn_hm_val_at(&g_vpsh, i); if (!r) continue;
        uint64_t k; memcpy(&k, nvn_hm_key_at_c(&g_vpsh, i), 8);
        if ((__bridge const void *)hm_get_id(&g_by_serial, &k) != r->o) continue;   // resolved otherwise since: dropped below
        ks[n] = k; rs[n++] = *r;
    }
    for (uint32_t i = 0; i < g_vpsh.cap;) {   // entries whose serial no longer resolves to the shared texture
        vpsh_rec *r = nvn_hm_val_at(&g_vpsh, i); uint64_t k; if (!r) { i++; continue; } memcpy(&k, nvn_hm_key_at_c(&g_vpsh, i), 8);
        if ((__bridge const void *)hm_get_id(&g_by_serial, &k) != r->o) { free(nvn_hm_del(&g_vpsh, &k)); atomic_fetch_sub(&g_vpsh_n, 1); } else i++;
    }
    pthread_mutex_unlock(&g_smu);
    for (uint32_t i = 0; i < n; i++) {
        // in the check period it was resolved in, only a mapping change drops it: a CPU write waits for the next period, as an uploaded texture's does (a target drawn earlier in the submission stays)
        if (!nvn_sparse_since(rs[i].pool, rs[i].a, rs[i].n, rs[i].gen, rs[i].ep && rs[i].ep == g_pkg_epoch ? UINT64_MAX : rs[i].stamp)) continue;
        hl_mutex_lock(&g_smu);
        vpsh_rec *r = nvn_hm_get(&g_vpsh, &ks[i]); int same = r && r->o == rs[i].o && (__bridge const void *)hm_get_id(&g_by_serial, &ks[i]) == rs[i].o;
        if (r) { free(nvn_hm_del(&g_vpsh, &ks[i])); atomic_fetch_sub(&g_vpsh_n, 1); }
        pthread_mutex_unlock(&g_smu);
        if (same) serial_del(ks[i]);   // g_ser_gen moves: it resolves again (vpkg_gpu_shared declines, the pages are read)
    }
    free(rs); free(ks);
}
static uint64_t g_texinfo_ser[8]; static int g_texinfo_n;
static id<MTLTexture> tex_mtl_(const tex_t *ct, int initial_clear) {
    tex_t *t = (tex_t *)ct;
    if (!t || !t->serial) return nil;
    if (on_sub_thread()) { cpu_unc_drop(); vpsh_sweep(); }
    if (t->magic != MAGIC('T', 'E', 'X', 0)) { RED_ONCE(70, "texture object no longer valid (magic %#x, first case ser=%llu): no MTLTexture created", t->magic, (unsigned long long)t->serial); return nil; }
    // A sampled texture in a sparse virtual pool holds what the CPU wrote into the physical pages mapped there (Monster Hunter Rise: the hunter's innerwear, ASTC 6x6 with no packaged
    // layout, came out magenta, and the face black): it is read through the page table like a packaged one. Render targets, linear and buffer textures stay GPU textures (as ft_add).
    // An image (NVN_TEXTURE_FLAGS_IMAGE) the GPU may write with a shader, so the upstream rule kept every one a GPU texture -- but the flag says only that a shader may: an uncompressed
    //   image in a pool no GPU write has reached yet (pool_gpu_written) holds what the CPU wrote, like any other (11-28 a large 3D game's font atlases, R8 4096x4096 IMAGE in a sparse pool,
    //   CPU-filled: a GPU texture of zeros, every menu label blank). It is read through the page table and joins g_cpu_unc, so the pool's first GPU write turns it into a GPU texture
    //   with the content it has (cpu_unc_drop) and a later page change does not overwrite what the GPU wrote. Compressed images stay GPU textures (a shader writes one only through an
    //   uncompressed image over its storage, g_bcal)
    int cpuw = tex_cpu_written(t->serial);
    int vimg = (t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && !fmt_compressed(t->d.format) && t->pool && !pool_gpu_written(t->pool);
    int vpkg = t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) && t->d.target != NVN_TEXTURE_TARGET_BUFFER
               && !(t->d.flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET | NVN_TEXTURE_FLAGS_COMPRESSIBLE))
               && (!(t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) || vimg) && nvn_sparse_pool(t->pool);
    int packaged = (t->has_layout || cpuw || vpkg) && t->mem;
    if (packaged && vimg && !t->has_layout && !cpuw) { uint64_t ser = t->serial; hl_mutex_lock(&g_cpu_tex_mu); nvn_hm_put(&g_cpu_unc, &ser, (void *)t->pool); pthread_mutex_unlock(&g_cpu_tex_mu);
        static _Atomic uint64_t nv; if (atomic_fetch_add(&nv, 1) < 4) MLOG("image in a sparse pool no GPU write has reached, taken from its pages ser=%llu %ux%u format %#x: a GPU texture from the pool's first GPU write on",
                                                                        (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format); }
    {   // Diagnostic DM_NVN_TEXINFO=WxH: log storage and description of textures of that size on first resolution (to tell whether two textures share storage and why they were not merged).
        //   DM_NVN_TEXINFO=any (or 0x0) drops the size filter: every texture is logged, all=1 on the line
        static int ti = -1, any; static uint32_t tw, th; static uint64_t last[64]; static int nl;
        if (ti > 0 && (any || (t->d.width == tw && t->d.height == th)) && g_texinfo_n < 8) { int dup = 0; for (int i = 0; i < g_texinfo_n; i++) dup |= g_texinfo_ser[i] == t->serial; if (!dup && !(t->d.flags & 8)) g_texinfo_ser[g_texinfo_n++] = t->serial; }   // remember the non-render-target ones (no COMPRESSIBLE) for DM_NVN_TEXRAW=info
        if (ti < 0) { const char *e = getenv("DM_NVN_TEXINFO"); ti = e && sscanf(e, "%ux%u", &tw, &th) == 2; if (e && (!strcmp(e, "any") || (ti && !tw && !th))) { ti = 1; any = 1; } }
        if (ti && (any || (t->d.width == tw && t->d.height == th))) {
            int seen = 0; for (int i = 0; i < nl; i++) if (last[i] == t->serial) seen = 1;
            static uint64_t n; if (!seen && (n++ < 40 || n % 600 == 0)) { if (nl < 64) last[nl++] = t->serial; else last[n % 64] = t->serial;
                uint64_t nz = 0; if (t->mem && t->L.size <= (64u << 20)) { uint8_t *m = t->mem, *part = NULL;   // non-zero bytes in guest memory: content the CPU wrote (a sparse pool's texture through its page table)
                    if (t->pool && nvn_sparse_pool(t->pool) && (part = malloc(t->L.size))) { nvn_sparse_copy(t->pool, part, (uint64_t)(uintptr_t)t->mem, t->L.size); m = part; }
                    for (uint64_t i = 0, e = part ? t->L.size : tex_rd_size(t); i < e; i++) nz += m[i] != 0;
                    free(part); }
                MLOG("TEXINFO all=%d ser=%llu swizzled=%d has_layout=%d mem=%p pool=%p(%#x) off=%#llx target=%d format=%#x flags=%#x samples=%d %ux%ux%u levels=%u stride=%u block_h=%d storage %llu bytes non-zero %llu",
                     any, (unsigned long long)t->serial, packaged, t->has_layout, t->mem, t->pool, t->pool ? t->pool->flags : 0, (unsigned long long)t->off, t->d.target, t->d.format, t->d.flags, t->d.samples,
                     t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.stride, t->d.pkg_layout, (unsigned long long)t->L.size, (unsigned long long)nz); }
        }
    }
    {   // 稀疏贴图普查（11-16，马车世界 Mac 9 张 NVN SPARSE 贴图数组按全尺寸建成 Metal 贴图、约 26 GB）：带 NVN_TEXTURE_FLAGS_SPARSE 的贴图
        //   每种形状（宽 / 高 / 深 / 格式 / mip / 目标）第一次解析记一行标称字节与所在池，供各款普查「谁用稀疏贴图、标称多大」；全程至多 32 种
        static uint64_t seen[32]; static int ns; static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
        if (t->d.flags & NVN_TEXTURE_FLAGS_SPARSE) {
            uint64_t k = ((uint64_t)t->d.width * 2654435761u) ^ ((uint64_t)t->d.height << 20) ^ ((uint64_t)t->d.depth << 40) ^ ((uint64_t)t->d.format << 52) ^ ((uint64_t)t->d.levels << 8) ^ (uint64_t)t->d.target;
            int fresh = 0; hl_mutex_lock(&mu);
            if (ns < 32) { fresh = 1; for (int i = 0; i < ns; i++) if (seen[i] == k) { fresh = 0; break; } if (fresh) seen[ns++] = k; }
            pthread_mutex_unlock(&mu);
            if (fresh) MLOG("sparse texture census: ser=%llu target %d format %#x %ux%ux%u levels %u, nominal %llu MB, pool flags %#x (%s), treated as %s",
                            (unsigned long long)t->serial, t->d.target, t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels, (unsigned long long)(t->L.size >> 20),
                            t->pool ? t->pool->flags : 0, t->pool && (t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL) ? "virtual" : "physical",
                            t->pool && nvn_sparse_pool(t->pool) ? "sparse pool (levels from the first mapped one)" : "full-size Metal texture");
        }
    }
    id have = tex_get(t->serial);
    int content = (cpuw == 2);   // taken from its storage (tex_cpu_content / nvn_ft_written / nvn_ft_poll / ft_flush): a GPU write through another texture over it joins it (cpu_key_gpu_write)
    if (!packaged && !have && DM_GAME_TEX_DIRTY_UPLOAD && t->mem && on_sub_thread()) { int nvn_ft_written(const tex_t *); if (nvn_ft_written(t)) packaged = content = 1; }   // first use of a texture the CPU wrote since init without a flush (hle_nvn.c)
    if (!packaged && !have && on_sub_thread() && tex_cpu_content(t)) { nvn_be_tex_cpu_inferred(t); packaged = content = 1; }
    if (!packaged && !have && on_sub_thread() && tex_linear_needs_upload(t)) { nvn_be_tex_cpu_written(t); packaged = 1; }   // 建不了零拷贝视图的只读线性贴图：上传 + CPU 写后重传（#255 / #262）   // storage the CPU wrote before its first use (tex_cpu_content)
    if (packaged && atomic_load(&g_sub_thread_set) && !on_sub_thread()) {
        // S2Arm 10-25：上传批只归提交线程（up_owner_check），上屏线程等别的线程用到 CPU 写过的贴图时不上传：已传过的用现有那份（脏了留给提交线程下次用到时重传），
        //   没传过的按 GPU 贴图走下面的路。马车8 初始化时 CPU 写过交换链贴图的池，tex_flush_upload 开时它算「随包」，上屏线程 present_now → pkg_upload → abort
        NvPkg *pk0 = [have isKindOfClass:[NvPkg class]] ? have : nil;
        static int once; if (!once++) MLOG("packaged texture ser=%llu first needed off the submit thread (%s): not uploaded there, %s", (unsigned long long)t->serial,
                                           pk0 ? "already uploaded" : "never uploaded", pk0 ? "the current copy is used, a dirty one is re-uploaded on the submit thread" : "used as a GPU texture");
        if (pk0) return pk0->view ? pk0->view : pk0->tex;
        packaged = 0;
    }
    if (packaged && vpkg && !vimg && !t->has_layout && !cpuw && !content) {   // read through the page table only for want of a CPU write: a GPU write over its storage reads as drawn (#2382)
        NvPkg *pk0 = [have isKindOfClass:[NvPkg class]] ? have : nil;
        if (!pk0 && have && g_cb && g_pkg_epoch) {   // resolved to the shared texture already in this check period, and no write changed whose texture that is: its pages are not walked again
            hl_mutex_lock(&g_smu); const vpsh_rec *r = nvn_hm_get(&g_vpsh, &t->serial); int ok = r && r->o == (__bridge const void *)have && r->ep == g_pkg_epoch && r->fresh == g_vpw_fresh; pthread_mutex_unlock(&g_smu);
            if (ok) return have;
        }
        if (!pk0 || !g_cb || !g_pkg_epoch || pk0->check_epoch != g_pkg_epoch || pk0->vpw_fresh != g_vpw_fresh) {   // an uploaded one: once per submission, with its page check, and after a write that starts a record
            if (pk0) pk0->vpw_fresh = g_vpw_fresh;
            id sh = vpkg_gpu_shared(t); if (sh) return sh;
        }
    }
    if (packaged) {
        NvPkg *pk = [have isKindOfClass:[NvPkg class]] ? have : nil;   // resolved as GPU-only before the CPU wrote it: dropped and rebuilt as packaged
        if (pk && pk->pre == 1 && !g_tp_active) tp_hit(t, pk);   // first real use of a texture uploaded ahead (tp_tick)
        if (pk) {   // Already uploaded: check the covered pages only if there has been a guest write since the last check
            // Resolve attachments and sampled views against the same guest-memory snapshot (tex_by_id).
            // A co-located CPU write during replay must not replace a target that earlier draws wrote.
            // Keep its dirty stamp for the next submission / WaitSync. Outside an open command buffer,
            // direct CPU resolution must still see updates, including after a completed submission.
            if (g_cb && g_pkg_epoch && pk->check_epoch == g_pkg_epoch) return pk->view ? pk->view : pk->tex;
            pk->check_epoch = g_pkg_epoch;
            uint64_t now = nvn_dirty_now();
            int tracked = pk->span != NULL;   // kept from the upload: a texture's pool stays registered while the texture lives
            int clean = tracked && (now == pk->seen || !nvn_dirty_since_span(pk->span, t->mem, tex_rd_size(t), pk->stamp));
            if (pk->sparse) { uint64_t g = nvn_sparse_gen(); clean = (now == pk->seen && g == pk->vseen) || pkg_sparse_clean(pk, t); pk->vseen = g; }
            pk->seen = now;
            if (!clean && tracked && !pk->sparse && ph_usable(pk->ph, pk->nph)) {   // pages written since the upload: the texture's own bytes in them decide (see NvPkg ph)
                static uint64_t *bits; static size_t cap;   // submit thread only (up_owner_check)
                size_t need = (pk->nph + 63) / 64; if (need > cap) { uint64_t *nb = realloc(bits, need * sizeof *bits); if (nb) { bits = nb; cap = need; } }
                long np = need <= cap ? nvn_dirty_written_pages(pk->span, t->mem, tex_rd_size(t), pk->stamp, bits, cap * 64) : -1;   // 页数同 page_count（tex_rd_size）
                if (np == (long)pk->nph) {
                    nvn_dirty_protect(t->mem, tex_rd_size(t)); uint64_t st = nvn_dirty_now();   // protect, stamp, then read (as pkg_upload_): a write after the stamp shows at the next check
                    static uint64_t *nh, *gens; static size_t ncap;   // the new hashes of the written pages, and every page's write generation (submit thread only)
                    if (pk->nph > ncap) { uint64_t *a = realloc(nh, pk->nph * sizeof *a), *b = a ? realloc(gens, pk->nph * sizeof *b) : NULL; if (a) nh = a; if (b) { gens = b; ncap = pk->nph; } }
                    int changed = 0, gpu = pk->pgpu != NULL;   // the texture holds GPU-written content (pgpu goes with a whole re-upload)
                    ph_window window = {0};
                    uint64_t rd_size = tex_rd_size(t);
                    land_pages *landed = land_take_pages(t, pk);
                    for (long k = 0; k < np && ncap >= pk->nph; k++) if (bits[k >> 6] >> (k & 63) & 1) {
                        const uint8_t *lo; size_t m; page_span(t, (size_t)k, &lo, &m);
                        // 先把基准换成 GPU 落回的值。CPU 可能把这一页改回最初上传的值，
                        // 与最初的哈希相同也必须重传。其它描述仍用各自的页哈希。
                        if (landed && (uint64_t)k - landed->first < landed->count)
                            pk->ph[k] = landed->hash[k - landed->first];
                        const uint8_t *host = host_rd(lo);
                        nh[k] = ph_readable(&window, host, m, host == lo ? rd_size - (lo - t->mem) : m) ? span_hash(host, m) : ~pk->ph[k];   // 写过又不可读（诊断#f83b30）：不读，按「变了」走整张重传（重传路径按可读截短）
                        if (nh[k] != pk->ph[k]) changed = 1; else bits[k >> 6] &= ~(1ull << (k & 63));   // bits now: pages whose bytes changed
                    }
                    free(landed);
                    if (!changed) { pk->stamp = st; pk->seen = nvn_dirty_now(); clean = 1; g_pkg_same++; }
                    // internal resolution above 1: an enlarged storage passes the size test below, but the rectangles are game coordinates: it takes the whole upload, as a reduced one does
                    else if (gpu && !(rs_up_on() && rs_state(pk->tex) == RS_SCALED) && pk->tex.width >= t->d.width && pk->tex.height >= t->d.height && ncap >= pk->nph && nvn_dirty_page_gens(pk->span, t->mem, t->L.size, gens, pk->nph) == np) {
                        // The GPU wrote the texture since this upload: a whole re-upload from guest memory would undo it. Pages the CPU wrote after the GPU go up as their rectangles; the rest stay as the GPU made them
                        // Rectangles use game coordinates. A reduced storage needs the whole upload below, which rebuilds it at game size before the next pass scales it again.
                        rect_list L = {0}; int up = 0;
                        for (long k = 0; k < np; k++) if (bits[k >> 6] >> (k & 63) & 1) {
                            if (gens[k] > pk->pgpu[k]) { const uint8_t *lo; size_t m; page_span(t, (size_t)k, &lo, &m); tex_bytes_rects(t, (uint64_t)(lo - t->mem), (uint64_t)(lo - t->mem) + m, rect_add, &L); up = 1; }
                            pk->ph[k] = nh[k];
                        }
                        if (up && g_snap_newtex_log > 0) { g_snap_newtex_log--; MLOG("即时存档诊断：预排布贴图按页补传 ser=%llu %ux%u 格式 %#x 矩形 %d 个", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (int)L.n); }
                        if (!up || !pkg_upload_rects(t, pk->tex, &L)) { pk->stamp = st; pk->seen = nvn_dirty_now(); clean = 1; if (up) g_pkg_partial++; else g_pkg_gpu_kept++; g_ser_gen++;
                            if (dirtycheck()) pk->hash = full_hash(t->mem, tex_rd_size(t)); }   // the check's reference: guest memory as now accepted (pages left to the GPU differ on purpose)
                        free(L.r);
                    }
                }
            }
            int lost = 0;
            if (clean && atomic_load_explicit(&g_up_lost_n, memory_order_relaxed) && up_lost_take(pk->tex)) { clean = 0; lost = 1; uint64_t k = atomic_load(&g_up_lost_redo); if (k <= 3 || !atomic_load(&g_up_lost_n)) MLOG("re-uploading a texture whose upload was dropped ser=%llu (%llu in total, %d left in the record)", (unsigned long long)t->serial, (unsigned long long)k, atomic_load(&g_up_lost_n)); }
            if (pk->stex && nvn_stex_pending((nvn_stex *)pk->stex)) clean = 0;   // 上次同步超预算留下的块
            if (clean) {
                if (dirtycheck() && !pk->sparse && full_hash(t->mem, tex_rd_size(t)) != pk->hash && !g_pkg_miss++)
                    MLOG("【红】 dirty-page miss: texture ser=%llu pool content changed but was not detected", t->serial);
                return pk->view ? pk->view : pk->tex;
            }
            if (pk->stex) {   // 原地增量同步：只动映射变了 / 页变过的块；上传批丢了就全部已映射块重传
                stex_sync(pk, t, lost);
                sparse_view(pk, t); g_ser_gen++; pk->seen = nvn_dirty_now(); g_pkg_reuploads++;
                return pk->view ? pk->view : pk->tex;
            }
            // Pool content changed (streamed assets written into the same storage, a movie frame): switch to another texture, as in-flight draws still read the old one. That is the spare
            // when the GPU is done with it (see NvPkg), else a new one; the old one becomes the spare (pkg_upload_ made nt resident)
            id<MTLTexture> reuse = nil;
            if (pk->spare) { hl_mutex_lock(&g_mu); uint64_t done = g_done; pthread_mutex_unlock(&g_mu); if (pk->spare_fence <= done && pkg_keep_usage(pk->spare) == pkg_keep_usage(pk->tex)) reuse = pk->spare; }
            if (dirtycheck() && !pk->sparse) {   // DM_NVN_DIRTYCHECK diagnostic: a re-upload whose bytes equal the last upload's = dirty pages without a content change (S2Arm 10-25 Mario Kart 8: 72,234 re-uploads)
                static uint64_t n, same, same_b; static uint32_t big_w, big_h; static uint64_t big_b, big_ser; n++;
                if (full_hash(t->mem, tex_rd_size(t)) == pk->hash) { same++; same_b += t->L.size; if (t->L.size > big_b) { big_b = t->L.size; big_ser = t->serial; big_w = t->d.width; big_h = t->d.height; } }
                if (n % 2000 == 0) MLOG("[diag] packaged texture re-uploads: %llu, of which bytes unchanged since the last upload %llu (%.1f MB); largest unchanged ser=%llu %ux%u %.1f MB",
                                        (unsigned long long)n, (unsigned long long)same, same_b / 1048576.0, (unsigned long long)big_ser, big_w, big_h, big_b / 1048576.0);
            }
            gpu_land(t);   // as at the first upload
            uint64_t st, vg = nvn_sparse_gen(), *nh = NULL; uint32_t nn = 0; id<MTLTexture> nt = pkg_upload(t, &st, reuse, &nh, &nn, 0, pkg_keep_usage(pk->tex));   // 新的一张带上旧那张升级过的用途（PKG_KEEP_USAGE）
            if (!nt) ph_free(nh, nn);   // the hashes stay those of the content still uploaded
            if (nt) { id<MTLTexture> old = pk->tex;
                hl_mutex_lock(&g_smu);
                pk->tex = nt;
                rev_pkg_rebind_locked(pk, old, nt);
                if (pk->tex_shared) {   // its GPU-written texture was the sharing table's (gpw_mark): the CPU rewrote the storage, so that entry is stale; the NvPkg keeps the texture (as spare)
                    alias_key ak; alias_key_of(&ak, t);
                    if (hm_get_id(&g_alias, &ak) == old) { void *ao = alias_del_locked(&ak); if (ao) CFRelease(ao); g_ser_gen++; }
                    pk->tex_shared = 0; }
                pthread_mutex_unlock(&g_smu);
                ph_free(pk->ph, pk->nph); pk->ph = nh; pk->nph = nn; free(pk->pgpu); pk->pgpu = NULL;   // the new texture holds guest memory only
                if (pk->spare && pk->spare != nt) defer_obj_release(pk->spare);   // still in use, or of another shape: retired as before
                if (pk->sparse) sparse_view(pk, t);
                zb_report(t, pk->sparse ? (unsigned)pk->vbase : 0, "re-upload");
                if (g_snap_newtex_log > 0) { g_snap_newtex_log--; MLOG("即时存档诊断：预排布贴图整张重传 ser=%llu %ux%u 格式 %#x 池 %p+%#llx", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (void *)t->pool, (unsigned long long)t->off); }
                pk->spare = old; pk->spare_fence = g_fence + 1; g_ser_gen++; pk->stamp = st; pk->vgen = pk->vseen = vg; pk->span = nvn_dirty_span(t->mem, t->L.size); pk->seen = nvn_dirty_now(); g_pkg_reuploads++; if (dirtycheck() && !pk->sparse) pk->hash = full_hash(t->mem, tex_rd_size(t)); }
            return pk->view ? pk->view : pk->tex;
        }
        pk = [NvPkg new];
        pk->check_epoch = g_pkg_epoch; pk->vpw_fresh = g_vpw_fresh;
        pk->sparse = t->pool && nvn_sparse_pool(t->pool); pk->vgen = pk->vseen = nvn_sparse_gen();
        gpu_land(t);   // GPU rendering over its window lands in guest memory before the upload reads it
        uint64_t *gr = NULL, gb = 0; int gn = 0; id<MTLTexture> gfrom = nil;   // turning packaged from a GPU-only texture: its texels a GPU write left stale in guest memory (carry_gpu)
        if (have && !pk->sparse && [have conformsToProtocol:@protocol(MTLTexture)]) { gfrom = have; gn = gpw_stale(t->mem, t->L.size, &gr, &gb); }
        tp_first_upload(t);   // upload ahead: this frame's first-use demand
        // 先当 GPU 贴图解析过（have）、被 tex_upgrade 加过用途的，新建的这张带上（D-6MW2：原先传 0，转成预排布后同一贴图又升级两次）
        MTLTextureUsage keep0 = [have conformsToProtocol:@protocol(MTLTexture)] ? pkg_keep_usage((id<MTLTexture>)have) : 0;
        if (!stex_pkg_new(pk, t)) pk->tex = pkg_upload_src(t, &pk->stamp, nil, &pk->ph, &pk->nph, 1, NULL,
            initial_clear && !have && vpkg && !t->has_layout && !cpuw && !g_snap_ghost_pend.n, keep0);   // 大稀疏贴图（Switch 2、Metal 4）：放置式块管理（nvn_stex.inc）
        if (!pk->tex) { free(gr); return nil; }
        pk->span = nvn_dirty_span(t->mem, t->L.size);
        pk->seen = nvn_dirty_now(); g_pkg_uploads++; if (dirtycheck() && !pk->sparse) pk->hash = full_hash(t->mem, tex_rd_size(t));
        if (pk->sparse) sparse_view(pk, t);
        zb_report(t, pk->sparse ? (unsigned)pk->vbase : 0, "upload");
        tex_put(t->serial, pk);
        if (!t->has_layout && !pk->sparse) cpu_key_add(t, content);   // by its storage (g_cpu_key)
        if (g_snap_newtex_log > 0) { g_snap_newtex_log--; MLOG("即时存档诊断：新建预排布贴图 ser=%llu %ux%u 级 %u 格式 %#x 池 %p+%#llx 稀疏 %d 从显卡贴图带过来的格 %d", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.levels, t->d.format, (void *)t->pool, (unsigned long long)t->off, pk->sparse, gn); }
        if (g_snap_ghost_pend.n) snap_ghost_apply(t->serial, pk);
        if (gn) carry_gpu(t, pk->tex, gfrom, gr, gn, gb);   // after tex_put: pkg_gpu_wrote notes the pages on this NvPkg
        if (gfrom && !pk->sparse) {   // promoted from a shared GPU texture to NvPkg: remove stale gfrom from g_alias so later GPU writes register pk->tex and gpu_land reads the new content
            alias_key ak; alias_key_of(&ak, t);
            hl_mutex_lock(&g_smu);
            if (hm_get_id(&g_alias, &ak) == gfrom) {
                void *ao = alias_del_locked(&ak);
                if (ao) {
                    id o = CFBridgingRelease(ao);
                    alias_release_locked(o);
                }
                g_ser_gen++;
            }
            pthread_mutex_unlock(&g_smu);
        }
        free(gr);
        return pk->view ? pk->view : pk->tex;
    }
    if (srgb_twin_view(have)) {   // an sRGB / linear view whose parent left the sharing table (taken over, evicted, or upgraded under another name) no longer shares the storage's
        //   bytes (upstream reference implementation, MIT, 92f223a7): dropped, and made again below on what holds them now
        hl_mutex_lock(&g_smu); int stale = !alias_has(have) && !alias_has(((id<MTLTexture>)have).parentTexture); pthread_mutex_unlock(&g_smu);
        if (stale) { static int nstale; if (nstale++ < 4) MLOG("stale sRGB / linear view dropped ser=%llu format %lu (%d so far)", (unsigned long long)t->serial, (unsigned long)((id<MTLTexture>)have).pixelFormat, nstale);
            serial_del_why(t->serial, DR_SRGB_STALE); have = nil; }
    }
    if (have) return have;
    if (t->d.target == 10) {   // Buffer texture (TARGET_BUFFER): create the texture-buffer view directly on the memory pool buffer (zero copy; the GPU reads the pool's current content at execution time, same as NVN semantics)
        uint32_t pf = 0; uint8_t swz[4]; int bw, bh, bpb = nvn_fmt_bpb(t->d.format, &bw, &bh);
        void *mb; uint64_t mo;
        if (nvn_fmt_expanded((uint32_t)t->d.format, NULL, NULL)) return nil;   // a format the host expands (RGB32F / UI / I and the rest): no such texture buffer format, the binding expands it (tbuf_expand)
        if (!nvn_fmt_to_mtl(t->d.format, &pf, swz) || !pf || !bpb) { RED_ONCE(36, "buffer texture format %#x not mapped", t->d.format); return nil; }
        if (!t->mem || !nvn_be_addr((uint64_t)t->mem, (uint64_t)t->d.width * bpb, &mb, &mo)) { RED_ONCE(37, "buffer texture storage is not in a memory pool"); return nil; }
        id<MTLBuffer> b = (__bridge id<MTLBuffer>)mb;
        NSUInteger al = tbuf_alignment(pf);
        // Below Metal's linear-texture alignment (16 bytes on a Mac, 64 on an iPhone) a view reads from its offset rounded down: an R32Float view at offset 4 / 8 / 12 reads every element
        //   1 / 2 / 3 places late (#798, measured on an M5 Max in the compute and vertex stages, 64 to 300 000 elements). Unreal puts buffer textures at 8-byte offsets in its pools
        //   (one game's at 0x168; another's per-frame particle data, so only the frames whose allocation was misaligned drew stretched sprites). Create only a legal aligned view here:
        //   tbuf_origin retains the source offset for the aligned GPU copy or lead view. Below the element size it stays a dummy
        NSUInteger lead = al ? mo % al : 0, start = mo - lead;
        if (!al || mo % (NSUInteger)bpb || lead % (NSUInteger)bpb) { RED_ONCE(38, "buffer texture offset %#llx not aligned to its %d-byte elements", (unsigned long long)mo, bpb); return nil; }
        // Texture buffers are linear buffer views with no lossless compression: grant ShaderWrite by default for writable formats (Switch hardware does not check NVN_TEXTURE_FLAGS_IMAGE)
        int can_write = !mtl_fmt_depth((MTLPixelFormat)pf) && !fmt_compressed(t->d.format);
        MTLTextureUsage want_usage = MTLTextureUsageShaderRead | (can_write ? MTLTextureUsageShaderWrite : 0);
        tbuf_view_key tk = {(uint64_t)(uintptr_t)t->mem, t->d.width, pf, 0, (uint64_t)want_usage};
        hl_mutex_lock(&g_smu);
        int dead = t->serial < (1ull << 62) && !nvn_hm_get(&g_tex_live, &t->serial);
        pthread_mutex_unlock(&g_smu);
        int promoted = 0;
        id<MTLTexture> cached = tbuf_view_lookup(&tk, b, mo, dead, &promoted);
        if (cached) {
            if (!dead) tex_put(t->serial, cached);
            return cached;
        }
        MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:(MTLPixelFormat)pf width:t->d.width resourceOptions:b.resourceOptions
                                                                                         usage:want_usage];
        size_t row = ((size_t)t->d.width * bpb + al - 1) / al * al;
        // R32 整数的可写缓冲贴图建时就带原子与格式视图用途（同上：缓冲贴图没有无损压缩可丢，加用途不花成本）。原先只给读写，原生 texture_buffer 原子
        //   （img_atomic_prepare）用到时 tex_upgrade 补；缓冲贴图会随序号淘汰 / 对象收尾后再解析重建，重建的又不带，于是每次重建都升级一次，每次升级
        //   g_ser_gen++ 让所有贴图编号缓存重解析（11-26 Mac 霍格沃茨之遗 ser 5947 R32Uint 245760 元素 300 秒升 61 次；D-67FG / D-XJNP iPhone / Mac 一局 3–5 万次，
        //   与卡顿、坏指针崩溃同现）。建不出就逐级退：去格式视图 → 去原子 → 只读
        int r32i = pf == MTLPixelFormatR32Uint || pf == MTLPixelFormatR32Sint;
        if (can_write && r32i) d.usage |= MTLTextureUsageShaderAtomic | MTLTextureUsagePixelFormatView;
        id<MTLTexture> mt = [b newTextureWithDescriptor:d offset:start bytesPerRow:row];
        if (!mt && (d.usage & MTLTextureUsagePixelFormatView)) { d.usage &= ~MTLTextureUsagePixelFormatView; mt = [b newTextureWithDescriptor:d offset:start bytesPerRow:row]; }
        if (!mt && (d.usage & MTLTextureUsageShaderAtomic)) { d.usage &= ~MTLTextureUsageShaderAtomic; mt = [b newTextureWithDescriptor:d offset:start bytesPerRow:row]; }
        if (!mt && can_write) {
            d.usage = MTLTextureUsageShaderRead;
            mt = [b newTextureWithDescriptor:d offset:start bytesPerRow:row];
        }
        if (mt && (d.usage & MTLTextureUsageShaderAtomic)) tex_note_atomic(mt);   // 用途读回可能不带原子位（tex_atomic_usage 认登记）
        if (!mt) { RED_ONCE(39, "cannot create buffer texture ser=%llu: %u elements format %#x", (unsigned long long)t->serial, t->d.width, t->d.format); return nil; }
        if (start != mo) tbuf_set_origin(mt, mo);
        pool_tview_note(b);   // pool_age leaves this pool resident
        res_add(mt);
        tbuf_view_store(&tk, b, mo, mt, !dead);
        tex_put(t->serial, mt);
        return mt;
    }
    alias_key ak; alias_key_of(&ak, t);
    // A finalized serial over storage the sharing table holds resolves to that texture with no ghost entry (S2Arm 11-05, after upstream PR #1299 commit 3, MIT, seedds/upstream ee9b7765):
    //   the game finalizes texture objects and keeps their descriptors registered over live storage, and each resolution went through the ring (an entry evicted, g_ser_gen moved, so
    //   every texture ID cache resolved again). The sharing table keeps the texture resident; once it leaves the table, the next resolution makes it anew, as for a live object
    hl_mutex_lock(&g_smu); __unsafe_unretained id shared = hm_get_id(&g_alias, &ak);
    if (!shared && g_alias_wb_n) {
        for (uint32_t i = 0; i < g_alias_wb_n; i++) {
            if (!memcmp(&g_alias_wb[i].k, &ak, sizeof ak)) {
                id wo = CFBridgingRelease(g_alias_wb[i].o);
                g_alias_wb[i] = g_alias_wb[--g_alias_wb_n];
                atomic_store_explicit(&g_alias_wb_cnt, g_alias_wb_n, memory_order_release);
                alias_put_locked(&ak, wo);
                nvn_hm_put(&g_alias_wrote, &ak, (void *)(uintptr_t)(g_fence + 1));
                shared = wo;
                break;
            }
        }
    }
    if (shared) nvn_hm_put(&g_alias_seen, &ak, (void *)(uintptr_t)(g_fence + 1));
    int dead = t->serial < (1ull << 62) && !nvn_hm_get(&g_tex_live, &t->serial); pthread_mutex_unlock(&g_smu);
    if (shared && dead && !((t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && !(((id<MTLTexture>)shared).usage & MTLTextureUsageShaderWrite))) { g_ghost_shared++; return shared; }
    if (shared) {
        tex_put(t->serial, shared);
        id<MTLTexture> st = shared;   // an image object over a shared texture made without shader writes: add the use in place (not on depth / stencil formats, which take no image stores)
        if ((t->d.flags & NVN_TEXTURE_FLAGS_IMAGE) && !(st.usage & MTLTextureUsageShaderWrite) && !mtl_fmt_depth(st.pixelFormat)) return tex_upgrade(t, st, MTLTextureUsageShaderWrite, st.pixelFormat);
        return shared;
    }
    {   // NVN textures over the same storage share its bytes. One that differs from a shared texture only by the other format of an sRGB / linear pair is a view of it (upstream reference
        //   implementation, MIT, 92f223a7): as its own Metal texture, Mario Kart World's Grand Prix movie (an RGBA8 render target the YUV pass writes, sampled by the composite through an
        //   RGBA8_SRGB texture) showed a frozen frame. The pair's other formats are looked up directly (srgb_twins) with the rest of the key unchanged; the descriptor is built only when one is shared
        const uint8_t *tw = srgb_twins(ak.d.format); id<MTLTexture> v = nil;
        for (int j = 0; j < 4 && tw[j] && !v; j++) {
            alias_key k; memcpy(&k, &ak, sizeof k); k.d.format = tw[j];   // memcpy keeps the zeroed padding the table hashes
            hl_mutex_lock(&g_smu); id<MTLTexture> b = hm_get_id(&g_alias, &k); pthread_mutex_unlock(&g_smu);
            if (!b) continue;
            MTLTextureDescriptor *d = tex_desc(t, 0);
            if (!d || d.sampleCount > 1 || (d.textureType != MTLTextureType2D && d.textureType != MTLTextureType2DArray)) break;
            if (b.pixelFormat == d.pixelFormat || tex_need_pfv(b.pixelFormat, d.pixelFormat) || b.textureType != d.textureType) continue;
            v = mtl_view_sw(b, d.pixelFormat, b.textureType, NSMakeRange(0, b.mipmapLevelCount), NSMakeRange(0, b.arrayLength), b.swizzle);
            if (v) { hl_mutex_lock(&g_smu); nvn_hm_put(&g_alias_seen, &k, (void *)(uintptr_t)(g_fence + 1)); pthread_mutex_unlock(&g_smu);
                static int nv; if (nv++ < 4) MLOG("texture ser=%llu format %#x over the storage of its sRGB / linear twin (format %#x): made a view of it (%d so far)", (unsigned long long)t->serial, t->d.format, tw[j], nv); }
        }
        if (v) { srgb_twin_mark(v); tex_put(t->serial, v); return v; }
    }
    id<MTLTexture> mt = tex_linear(t);
    if (!mt) mt = gstex_new(t);   // GPU 写的稀疏贴图：块只在游戏映射了内存处（nvn_stex.inc）
    if (!mt) {
        double fit = rs_fit_tex(t);   // 边长超设备上限的按比例缩建（nvn_rscale.inc 文件头）
        MTLTextureDescriptor *d = tex_desc_fit(t, 0, fit);
        if (!d) return nil;
        if (g_alias_usage.n && t->pool && !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_VIRTUAL)) {
            hl_mutex_lock(&g_smu);
            MTLTextureUsage extra = (MTLTextureUsage)(uintptr_t)nvn_hm_get(&g_alias_usage, &ak);
            pthread_mutex_unlock(&g_smu);
            if (extra) d.usage |= extra;
        }
        uint64_t stl0 = stl_now();
        mt = rh_texture(t, d); if (!mt) mt = [g_dev newTextureWithDescriptor:d];   // 能进回收内存的先进（rh_texture）
        stl_add(STL_GNEW, stl0);
        if (!mt) { RED_ONCE(2, "failed to create MTLTexture ser=%llu %ux%u format %#x target %d samples %d levels %u", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, t->d.target, t->d.samples, t->d.levels); return nil; }
        if (fit != 1.0) {   // 记成已缩（画布 = 游戏尺寸）；游戏内存里的内容按游戏尺寸排，缩建的存储不从它初始化，清零
            atomic_store(&g_rs_over, 1); rs_set_info(mt, RS_SCALED, t->d.width, t->d.height, fit);
            static int nf; if (nf++ < 8) MLOG("内部分辨率：渲染目标 ser=%llu %ux%u 格式 %#x 超过贴图上限 %lu，按 %.4f 缩建成 %lux%lu（画面完整，这张目标分辨率降一档）",
                                               (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, (unsigned long)rs_dev_max(), fit, (unsigned long)mt.width, (unsigned long)mt.height);
        }
        res_add(mt); stl0 = stl_now(); int filled_ = fit == 1.0 && tex_init_fill(t, mt); if (!filled_) { if (mtl_fmt_depth(mt.pixelFormat) && ds_storage_new(t)) ds_fresh_mark(t); tex_zero_fill(mt); } stl_add(STL_FILL, stl0);
        if (g_snap_newtex_log > 0) { g_snap_newtex_log--; MLOG("即时存档诊断：恢复后新建贴图 ser=%llu %ux%ux%u 级 %u 格式 %#x 目标 %d flags %#x 池 %p+%#llx 内容=%s", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.levels,
                                          t->d.format, t->d.target, t->d.flags, (void *)t->pool, (unsigned long long)t->off, filled_ ? "游戏内存" : "全零"); }   // register residency before filling (the copy destination must be resident too)
        if (big_tex_on() && mt.allocatedSize >= (4u << 20)) {   // 大贴图建立账（big_tex_res）：NVN 侧描述 + 存储有没有被游戏碰过（mincore，不读页）
            uint64_t touched = 0; size_t pg = (size_t)getpagesize(); unsigned char vec[512];
            for (uint64_t a = (uint64_t)(uintptr_t)t->mem & ~(uint64_t)(pg - 1), e = (uint64_t)(uintptr_t)t->mem + t->L.size; t->mem && a < e; a += sizeof vec * pg) {
                size_t n = (size_t)MIN((uint64_t)sizeof vec * pg, e - a); if (mincore((void *)(uintptr_t)a, n, (char *)vec)) break;
                for (size_t q = 0; q < (n + pg - 1) / pg; q++) if (vec[q] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) touched += pg; }
            MLOG("[大贴图] GPU 贴图 ser=%llu NVN %ux%ux%u 级 %u 格式 %#x 目标 %d 采样 %d flags %#x（渲染目标可用 %d、图像 %d、可压缩 %d）池 %p flags %#x 偏移 %#llx 存储 %llu KB 其中常驻 / 压缩 %llu KB",
                 (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.format, t->d.target, t->d.samples, t->d.flags, !!(mt.usage & MTLTextureUsageRenderTarget),
                 !!(t->d.flags & NVN_TEXTURE_FLAGS_IMAGE), !!(t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE), (void *)t->pool, t->pool ? t->pool->flags : 0, (unsigned long long)t->off, (unsigned long long)(t->L.size >> 10), (unsigned long long)(touched >> 10)); }
    }
    if (g_allocprof > 0) { static int n; if (n++ < 30 || n % 500 == 0) MLOG("new texture (%s) #%d ser=%llu %ux%ux%u format %#x target %d levels %u storage %p", __func__, n, (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.target, t->d.levels, (void *)t->mem); }
    if (getenv("DM_NVN_TEXCPU") && t->pool && !(t->pool->flags & NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS)) MLOG("non-swizzled texture on a CPU-visible pool ser=%llu %ux%ux%u format %#x target %d levels %u texture flags %#x pool flags %#x storage %p", (unsigned long long)t->serial, t->d.width, t->d.height, t->d.depth, t->d.format, t->d.target, t->d.levels, t->d.flags, t->pool->flags, (void *)t->mem);
    res_add(mt);
    hl_mutex_lock(&g_smu);
    alias_take_over(&ak);
    alias_put_locked(&ak, mt); nvn_hm_put(&g_alias_seen, &ak, (void *)(uintptr_t)(g_fence + 1));
    pthread_mutex_unlock(&g_smu);
    tex_put(t->serial, mt);
    return mt;
}
// Memory readout line (always on, low frequency, capped): resident memory, GPU allocated, deferred-release queue, residency set object count, registered memory pools / peak / tracking table capacity, cumulative texture re-uploads.
// Purpose: pin down "crashes with no log". The system gives no notice before killing a process for memory, so only readouts left beforehand can show which number kept climbing.
// Called by the frame hook every 300 frames; printed only when resident or GPU allocated changed by ≥ 64 MB since the last line, otherwise one line every 3000 frames; capped at 400 lines per game. All integers (the frame hook runs on the guest thread's small stack, so no floating-point formatting)
static void tess_stat_line(uint64_t frame);   // S2Arm tessellation: 曲面画出 / 跳过统计行（随本统计行一起打，定义在 tess_draw 旁）
static void nvn_mem_detail(unsigned long long frame);   // DM_NVN_MEM_DETAIL, defined with mtl_res_snapshot below (it needs the shader / pipeline / archive tables)
static void fb_report(uint64_t frame);   // same-pass feedback sampling counts (defined with fb_prepare)
static void icl_report(uint64_t frame);   // indirect draw arguments clamped on the GPU (defined with mdx_mask)
static void fu_cls_report(uint64_t frame);   // first-use waits by prewarm list (#1001, defined with fu_list_class)
static void fuw_report(uint64_t frame);   // first-use waits by cause, worst frames (defined before shader_load_submit)
static void samp_report(uint64_t frame);   // sampler IDs registered again with another state (defined with nvn_be_reg_samp)
// Metal allocation size of a texture / buffer object held in a table (0 for anything else); for the memory report (#357)
static uint64_t res_bytes(id o) { return [o conformsToProtocol:@protocol(MTLResource)] ? (uint64_t)((id<MTLResource>)o).allocatedSize : 0; }
static uint64_t g_wd_ts_tbuf, g_wd_ts_tbuf_scaled, g_tb2_inexact;   // 取图倍率落在缓冲贴图上的条目数 / 其中倍率不为 1 的（widen_glue.inc wd_tex_scales_locked 计，诊断）；精确 2D 行形式放不下、退回固定行的次数（tbuf_as_2d）
static void audit_probe_report(uint64_t frame);   // audit #1534 passive probes P1-65 / P1-23 / P1-20 (defined after encode_args)
// 我方按种类的字节（S2A_MEM_SPLIT 跳变行，ios/app.m 的 100 ms 采样线程调；任意线程可调）：驻留集里的对象逐个分类——
//   私有贴图（游戏贴图的 Metal 副本、渲染目标）、私有缓冲（上传暂存块为主）、游戏内存池的零拷贝缓冲（按池表认，记虚拟长度和其中常驻 / 压缩页，含被驻留集钉住的未写页）、其它共享缓冲（每帧块、常量块等）。
//   锁序同 pool_res（g_mu → g_res_mu）：先在 g_mu 里拷池缓冲与范围，放锁后再取 g_res_mu 拍驻留集快照（强引用），分类在锁外做
// 切后台瘦身（11-13 维护者定，降低在后台被系统杀的概率）：进后台、GPU 排空后（hle_nvn.c dm_gfx_suspend_drain），把驻留集里我们自己分配的私有根贴图
//   （打包贴图副本 + 渲染目标等，正式游戏约 1.7 GB）标成可清除（MTLPurgeableStateVolatile）：可清除内存不计进 phys_footprint
//   （11-13 Duo 实测 1024 MB 共享缓冲：实占 1089 → 65 MB，标回 1089 MB、内容还在），系统缺内存时直接清掉这些、不用杀我们。
//   回前台、放开闸门之前（dm_gfx_suspend(0)）标回不可清除：没被清的原样接着用；被清的登记进 g_up_lost——打包贴图下次取用整张从客体内存重新上传（同上传被丢的
//   处理）。只标打包贴图：纯 GPU 贴图（渲染目标、GPU 写进去的）内容只在 GPU 上，被清了找不回（11-16 起不标，见下面 bg 分支）。不碰：零拷贝池缓冲（就是客体内存）、视图、缓冲背着的贴图、MTLHeap 分出来的（可清除按整堆算）、
//   各种缓冲（参数表、转换缓存等跨帧保留，被清了会错）。S2A_BG_PURGE=0 关
static void snap_test_zero(id<MTLTexture> t);   // nvn_snap.inc，测试开关 DM_TEST_BG_LOSE 用
static int g_test_bg_lose;   // 测试开关 DM_TEST_BG_LOSE 到点置 1（present_enqueue），下面进后台那一次用掉
// 标可清除 / 标回这两段，与即时存档读打包贴图时「钉成不可清除 → 读 → 标回」（nvn_snap.inc snap_tex_gone，存档线程，不经图形闸门）互斥：
//   不互斥的话，存档钉住一张的当口回前台标回，这张看着已是不可清除、不登记，存档读完又把它标回可清除——之后没人再标回，被清了也不登记重传
static pthread_mutex_t g_bg_purge_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray<id<MTLTexture>> *g_bg_purged;   // 只在挂起 / 恢复的那一刻碰（闸门关着，提交线程停在闸门外）
static uint64_t bg_fp_mb(void) { task_vm_info_data_t v; mach_msg_type_number_t n = TASK_VM_INFO_COUNT; return task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&v, &n) == KERN_SUCCESS ? v.phys_footprint >> 20 : 0; }
void nvn_be_background_purge(int bg) {
    static int off = -1; if (off < 0) { const char *e = getenv("S2A_BG_PURGE"); off = e && *e == '0'; }
    if (!g_dev) return;
    // 后台期间的实占：标完那一刻读不出差别（系统挂起进程时才结算可清除页），进程挂起后定时器也不跑，所以在回前台、标回之前读一次——
    //   挂起期间实占不再变（除了被清），这个读数就是系统在后台看到的值；瘦身关（S2A_BG_PURGE=0）的局也记，好对照
    static uint64_t bg_in;
    if (bg) bg_in = bg_fp_mb();
    else if (bg_in) { LOG("[nvn] 回前台那刻实占 %llu MB（进后台时 %llu MB，切后台瘦身%s）", (unsigned long long)bg_fp_mb(), (unsigned long long)bg_in, off ? "关" : "开"); bg_in = 0; }   // 起局时的放闸不算
    if (off) return;
    hl_mutex_lock(&g_bg_purge_mu);
    @autoreleasepool {
        if (bg) {
            uint64_t f0 = bg_fp_mb(), bytes = 0;
            // 只标能从客体内存重建的：打包贴图（CPU 写的内容，被清了下次取用整张重传，g_up_lost）。纯 GPU 贴图（渲染目标、游戏用 GPU 拷贝 / 计算写进去的）和
            //   GPU 写过的打包贴图（pgpu）不标：它们的内容只在 GPU 上，被清了没处找回。11-16 D-CZCW（0100B8A026F14000 iPhone，「切出去回来很容易花屏」）：
            //   两次回前台各清掉 853 / 909 张，只有 3 张走了重传、其余 850 / 906 张是纯 GPU 贴图，原设计假设「渲染目标下一帧重画」，
            //   只画一次的（字图集、GPU 拷贝填的 ASTC 贴图被清成全零 = 品红）就一直花
            NSHashTable *rebuildable = [[NSHashTable alloc] initWithOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPointerPersonality capacity:0];
            hl_mutex_lock(&g_smu);
            nvn_hmap *tabs[] = {&g_by_serial, &g_ghost, &g_ghost_active};
            for (int ti = 0; ti < 3; ti++) for (uint32_t i = 0; i < tabs[ti]->cap; i++) {
                id o = (__bridge id)nvn_hm_val_at(tabs[ti], i); if (!o || ![o isKindOfClass:[NvPkg class]]) continue;
                NvPkg *pk = o; if (pk->pgpu || pk->sparse || pk->stex) continue;
                if (pk->tex) [rebuildable addObject:pk->tex];
                if (pk->spare) [rebuildable addObject:pk->spare]; }
            pthread_mutex_unlock(&g_smu);
            hl_mutex_lock(&g_res_mu); NSArray *all = g_res_objects ? g_res_objects.allObjects : @[]; pthread_mutex_unlock(&g_res_mu);
            NSMutableArray<id<MTLTexture>> *marked = [NSMutableArray array]; uint64_t kept_n = 0, kept_b = 0;
            for (id o in all) {
                if (![o conformsToProtocol:@protocol(MTLTexture)]) continue;
                id<MTLTexture> t = o;
                if (t.buffer || t.parentTexture || t.heap || t.storageMode != MTLStorageModePrivate) continue;
                if (![rebuildable containsObject:t]) { kept_n++; kept_b += t.allocatedSize; continue; }   // 纯 GPU 内容：不标
                if ([t setPurgeableState:MTLPurgeableStateVolatile] != MTLPurgeableStateNonVolatile) continue;   // 已经可清除 / 已被清：不是这次标的
                [marked addObject:t]; bytes += t.allocatedSize;
            }
            g_bg_purged = marked;
            // 测试开关（见 present_enqueue）：当作系统在后台把这次标的全清了。iOS 上被清掉的贴图读出来是全零；Mac 上标成已清后原内容还读得到
            //   （11-23 M 系列 Mac 实测 256² / 2048² 两张 RGBA8 私有贴图：标已清、标回后读回，全零 0 字节、原内容 100%），所以先把内容写成全零再标
            if (g_test_bg_lose) for (id<MTLTexture> t in marked) { [t setPurgeableState:MTLPurgeableStateNonVolatile]; snap_test_zero(t); [t setPurgeableState:MTLPurgeableStateVolatile]; [t setPurgeableState:MTLPurgeableStateEmpty]; }
            g_test_bg_lose = 0;
            LOG("[nvn] 切后台瘦身：%lu 张打包贴图 %llu MB 标成可清除（系统缺内存时直接清掉、不计实占，回前台按需重传）；纯 GPU 内容的 %llu 张 %llu MB 不标（清了找不回）；实占 %llu → %llu MB",
                (unsigned long)marked.count, (unsigned long long)(bytes >> 20), (unsigned long long)kept_n, (unsigned long long)(kept_b >> 20), (unsigned long long)f0, (unsigned long long)bg_fp_mb());
        } else if (g_bg_purged) {
            uint64_t f0 = bg_fp_mb(), lost = 0, lost_b = 0;
            NSMutableArray<id<MTLTexture>> *emptied = [NSMutableArray array];
            for (id<MTLTexture> t in g_bg_purged) if ([t setPurgeableState:MTLPurgeableStateNonVolatile] == MTLPurgeableStateEmpty) { [emptied addObject:t]; lost++; lost_b += t.allocatedSize; }
            if (lost) {
                hl_unfair_lock(&g_up_lost_lk); if (!g_up_lost) g_up_lost = [NSHashTable weakObjectsHashTable];
                for (id t in emptied) [g_up_lost addObject:t];
                atomic_store(&g_up_lost_n, (int)g_up_lost.allObjects.count); os_unfair_lock_unlock(&g_up_lost_lk);
                // 贴图编号的视图缓存（tex_by_id / tex_fast_rid）在序号表代数没变、客体内存也没再写时直接用缓存的视图，不走 tex_mtl——被清的打包贴图只在那里
                //   查 g_up_lost 重传，于是回前台后一直读被清空的全零，直到游戏写了某处内存才重传（#2292，01008CF01BAAC000 iPad：从主屏幕回来整个界面变红、
                //   操作一下就恢复；那次 494 张被清、回来后重传 0 张）。代数前进一次，所有编号走一遍慢路，被清的下次取用就整张重传
                hl_mutex_lock(&g_smu); g_ser_gen++; pthread_mutex_unlock(&g_smu);
            }
            LOG("[nvn] 回前台：%lu 张贴图标回不可清除，其中 %llu 张 %llu MB 在后台被系统清掉（打包贴图下次取用整张重新上传、渲染目标下一帧重画），实占 %llu → %llu MB",
                (unsigned long)g_bg_purged.count, (unsigned long long)lost, (unsigned long long)(lost_b >> 20), (unsigned long long)f0, (unsigned long long)bg_fp_mb());
            g_bg_purged = nil;
        }
    }
    pthread_mutex_unlock(&g_bg_purge_mu);
}
void nvn_be_mem_kinds(uint64_t *priv_tex, uint64_t *priv_buf, uint64_t *pool_len, uint64_t *pool_touched, uint64_t *shared_other, uint64_t *objects) {
    *priv_tex = *priv_buf = *pool_len = *pool_touched = *shared_other = *objects = 0;
    if (!g_dev) return;
    @autoreleasepool {
        NSHashTable *pools = [[NSHashTable alloc] initWithOptions:NSPointerFunctionsStrongMemory | NSPointerFunctionsObjectPointerPersonality capacity:0];
        NSMutableArray<NSArray<NSNumber *> *> *ranges = [NSMutableArray array];
        hl_mutex_lock(&g_mu);
        for (int i = 0; i < g_npool; i++) if (g_pools[i].buf) { [pools addObject:g_pools[i].buf]; if (g_pools[i].res) [ranges addObject:@[@(g_pools[i].base), @(g_pools[i].hi - g_pools[i].base)]]; }
        pthread_mutex_unlock(&g_mu);
        hl_mutex_lock(&g_res_mu); NSArray *all = g_res_objects ? g_res_objects.allObjects : @[]; pthread_mutex_unlock(&g_res_mu);
        for (id o in all) {
            (*objects)++;
            if ([o conformsToProtocol:@protocol(MTLTexture)]) { id<MTLTexture> t = o; if (t.buffer || t.parentTexture) continue; if (t.storageMode == MTLStorageModePrivate) *priv_tex += t.allocatedSize; else *shared_other += t.allocatedSize; }
            else if ([o conformsToProtocol:@protocol(MTLBuffer)]) { id<MTLBuffer> b = o;
                if ([pools containsObject:b]) *pool_len += b.length; else if (b.storageMode == MTLStorageModePrivate) *priv_buf += b.allocatedSize; else *shared_other += b.allocatedSize; }
        }
        size_t pg = (size_t)getpagesize(); unsigned char vec[4096];
        for (NSArray<NSNumber *> *r in ranges) {   // 驻留池里常驻 / 已压缩的页：驻留集会把没写过的页也钉进内存，这里一并算（mincore 分不出）
            uint64_t a = r[0].unsignedLongLongValue & ~(uint64_t)(pg - 1), e = r[0].unsignedLongLongValue + r[1].unsignedLongLongValue;
            for (; a < e; a += sizeof vec * pg) { size_t n = (size_t)MIN((uint64_t)sizeof vec * pg, e - a), np = (n + pg - 1) / pg;
                if (mincore((void *)(uintptr_t)a, n, (char *)vec)) continue;
                for (size_t k = 0; k < np; k++) if (vec[k] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) *pool_touched += pg; }
        }
    }
}
// #1117：驻留集按类拆（同一时刻的快照，字节）：k[0..1] 纹理 个数 / 字节，k[2..3] GPU 独占（私有）缓冲，k[4..5] 共享缓冲（多是零拷贝的内存池缓冲，
//   存储就是游戏内存本身、不另占），k[6..7] 其他。footprint 只给总量，长局只涨不落时先看是哪一类在涨。视图的 allocatedSize 是 0，不重复算
void nvn_res_by_kind(uint64_t k[8]) {
    memset(k, 0, 8 * sizeof k[0]);
    @autoreleasepool { hl_mutex_lock(&g_res_mu);
        for (id o in g_res_objects) { uint64_t b = res_bytes(o); int c;
            if ([o conformsToProtocol:@protocol(MTLTexture)]) c = 0;
            else if ([o conformsToProtocol:@protocol(MTLBuffer)]) c = ((id<MTLBuffer>)o).storageMode == MTLStorageModePrivate ? 1 : 2;
            else c = 3;
            k[c * 2]++; k[c * 2 + 1] += b; }
        pthread_mutex_unlock(&g_res_mu); }
}
// 贴图按大小前 10（11-16，马车世界 Mac 第 300 帧驻留集贴图 2287 张 31 GB、内存池才 7 GB）：只知总量定不了是哪类贴图在吃，
//   贴图合计超过 4 GB 时列最大的 10 张（Metal 尺寸 / 层 / mip / 格式 / 存储 / 用途 / 标签），全程最多记 5 次
static void tex_top_report(unsigned long long frame) {
    static int said; if (said >= 5) return;
    enum { N = 10 }; id top[N] = {nil}; uint64_t tb[N] = {0}, total = 0; unsigned long nt = 0;
    @autoreleasepool { hl_mutex_lock(&g_res_mu);
        for (id o in g_res_objects) { if (![o conformsToProtocol:@protocol(MTLTexture)]) continue;
            uint64_t b = res_bytes(o); total += b; nt++;
            for (int i = 0; i < N; i++) if (b > tb[i]) { for (int j = N - 1; j > i; j--) { tb[j] = tb[j - 1]; top[j] = top[j - 1]; } tb[i] = b; top[i] = o; break; } }
        pthread_mutex_unlock(&g_res_mu);
        if (total < (4ull << 30)) return;
        said++;
        MLOG("textures by size up to frame %llu: %lu textures %llu MB in the residency set; largest %d:", frame, nt, (unsigned long long)(total >> 20), N);
        for (int i = 0; i < N && top[i]; i++) { id<MTLTexture> t = top[i];
            MLOG("  #%d %llu MB: %lux%lux%lu array %lu mips %lu samples %lu type %lu format %lu storage %lu usage %#lx", i + 1, (unsigned long long)(tb[i] >> 20),
                 (unsigned long)t.width, (unsigned long)t.height, (unsigned long)t.depth, (unsigned long)t.arrayLength, (unsigned long)t.mipmapLevelCount, (unsigned long)t.sampleCount,
                 (unsigned long)t.textureType, (unsigned long)t.pixelFormat, (unsigned long)t.storageMode, (unsigned long)t.usage); } }   // 不读 t.label：本编译单元发出的选择子都要有延后编码替身（t_nvn_rec_cover），编码器 / 命令缓冲协议里都有 label
}
void nvn_be_mem_stat(unsigned long long frame, unsigned long long rss_mb) {
    tex_top_report(frame);
    alias_orphan_pass();   // #357: before the line cap below, which only limits the readout
    nvn_mem_detail(frame);   // before the line cap below: the detailed accounting has its own interval and must not be starved by the 400-line budget
    fb_report(frame); samp_report(frame); audit_probe_report(frame); fu_cls_report(frame); fuw_report(frame); icl_report(frame);
    rs_report(frame);   // internal resolution coverage line (nvn_rscale_ops.inc; nothing when the scale is 1)
    static unsigned long long last_rss, last_gpu, last_frame; static int lines; unsigned long long gpu = (unsigned long long)(g_dev.currentAllocatedSize >> 20);
    unsigned long long dr = rss_mb > last_rss ? rss_mb - last_rss : last_rss - rss_mb, dg = gpu > last_gpu ? gpu - last_gpu : last_gpu - gpu;
    if (lines >= 400 || (lines && dr < 64 && dg < 64 && frame - last_frame < 3000)) return; lines++; last_rss = rss_mb; last_gpu = gpu; last_frame = frame;
    hl_mutex_lock(&g_deferred_mu); unsigned long nd = (unsigned long)g_deferred.count; pthread_mutex_unlock(&g_deferred_mu);
    hl_mutex_lock(&g_res_mu); unsigned long nr = (unsigned long)g_res_objects.count; pthread_mutex_unlock(&g_res_mu);
    int live = 0, peak = 0, cap = 0; nvn_dirty_stat(&live, &peak, &cap);
    hl_mutex_lock(&g_smu); unsigned ns = g_by_serial.n, ashared = g_alias.n, nghost = g_ghost.n; uint64_t ghost_puts = g_ghost_puts, ghost_kept = g_ghost_kept, ghost_shared = g_ghost_shared;
    unsigned aorph = 0;   // shared textures no live texture object or finalized serial resolves to: kept only until their storage is taken over or their pool goes (alias_take_over)
    // #357: their Metal allocation sizes too (iPad 7.5 GB: the low address region Metal allocates in ran out with 339 of 399 shared textures unreferenced, sizes unknown)
    uint64_t ser_b = 0, ash_b = 0, aorph_b = 0, aorph_w = 0, aorph_recent = 0, aorph_dv = 0;   // 留着的原因（#1634：一局 2270 MB 无引用，判不了是缓存还是每帧在用）：最近 ALIAS_IDLE 次提交里查到过 / 显示或视频解码
    { CFMutableSetRef held = CFSetCreateMutable(NULL, 0, NULL);
      for (uint32_t i = 0; i < g_by_serial.cap; i++) if (nvn_hm_val_at(&g_by_serial, i) && !CFSetContainsValue(held, nvn_hm_val_at(&g_by_serial, i))) { CFSetAddValue(held, nvn_hm_val_at(&g_by_serial, i)); ser_b += res_bytes((__bridge id)nvn_hm_val_at(&g_by_serial, i)); }
      for (uint32_t i = 0; i < g_ghost.cap; i++) if (nvn_hm_val_at(&g_ghost, i)) CFSetAddValue(held, nvn_hm_val_at(&g_ghost, i));
      for (uint32_t i = 0; i < g_alias.cap; i++) if (nvn_hm_val_at(&g_alias, i)) { uint64_t b = res_bytes((__bridge id)nvn_hm_val_at(&g_alias, i)); ash_b += b;
          if (!CFSetContainsValue(held, nvn_hm_val_at(&g_alias, i))) { aorph++; aorph_b += b; if (nvn_hm_get(&g_alias_wrote, nvn_hm_key_at_c(&g_alias, i))) aorph_w += b;   // GPU-written: holds content the pool memory lacks
              alias_key ak; memcpy(&ak, nvn_hm_key_at_c(&g_alias, i), sizeof ak); uint64_t seen = (uint64_t)(uintptr_t)nvn_hm_get(&g_alias_seen, &ak);
              if (seen && g_fence + 1 - seen < ALIAS_IDLE) aorph_recent += b; if (ak.d.flags & (NVN_TEXTURE_FLAGS_DISPLAY | NVN_TEXTURE_FLAGS_VIDEO_DECODE)) aorph_dv += b; } }
      CFRelease(held); }
    pthread_mutex_unlock(&g_smu);
    unsigned long dead_n = 0; unsigned long long dead_mb = 0;
    // Objects read from a weak table come back retained + autoreleased: the frame hook runs on a guest thread with no autorelease pool that drains, so without this wrapper every buffer counted would be pinned for good (the readout creating the leak itself)
    int pres = 0; uint64_t pres_b = 0; @autoreleasepool { hl_mutex_lock(&g_mu); pres = g_pool_res_n; for (int i = 0; i < g_npool; i++) if (g_pools[i].res) pres_b += g_pools[i].hi - g_pools[i].lo; for (id<MTLBuffer> b in g_dead_pools) { dead_n++; dead_mb += b.length; } pthread_mutex_unlock(&g_mu); } dead_mb >>= 20;   // host objects held by serial (textures / packaged textures / programs): if it climbs along with GPU allocated, textures are not being released
    // os_proc_available_memory: how far this process is from being terminated by the system for memory, iOS only; the Mac writes "none". On a phone, a crash with no log is most likely this number reaching 0
    char avail[32] = "n/a on the Mac";   // #837：原先写 "none"，被读成「没有余量」
#if TARGET_OS_IPHONE
    snprintf(avail, sizeof avail, "%llu MB", (unsigned long long)(os_proc_available_memory() >> 20));
#endif
    MLOG("memory up to frame %llu: resident %llu MB, GPU allocated %llu MB (counts zero-copy pool buffers at full length), deferred-release queue %lu, residency set %lu, serial objects %u, memory pools %d (resident %d, %llu MB pinned whole by the residency set; peak %d / tracking table capacity %d; freed but alive %lu, %llu MB), shared textures %u, %llu MB (%u of them unreferenced, %llu MB, GPU-written %llu MB, looked up in the last %d submissions %llu MB, display / video %llu MB; textures by serial %llu MB; evicted with pools %llu, on storage takeover %llu, unreferenced released %llu, %llu MB (never GPU-written %llu, storage rewritten since %llu, for the low-region ledger %llu) in total), texture re-uploads %llu in total, per-frame arena blocks created %llu in total (%llu MB; segments cut for scratch %llu, waits for a block %llu), finalized textures still referenced %u (small table, %llu put in total, %llu held to the end of their submission past it, %llu resolved to shared textures without it); headroom to the system memory limit %s", frame, rss_mb, gpu, nd, nr, ns, live, pres, (unsigned long long)(pres_b >> 20), peak, cap, dead_n, dead_mb, ashared, (unsigned long long)(ash_b >> 20), aorph, (unsigned long long)(aorph_b >> 20), (unsigned long long)(aorph_w >> 20), (int)ALIAS_IDLE, (unsigned long long)(aorph_recent >> 20), (unsigned long long)(aorph_dv >> 20), (unsigned long long)(ser_b >> 20), (unsigned long long)g_alias_evicted, (unsigned long long)g_alias_taken, (unsigned long long)(g_alias_orph_cache + g_alias_orph_rw + g_alias_orph_valve), (unsigned long long)((g_alias_orph_cache_b + g_alias_orph_rw_b + g_alias_orph_valve_b) >> 20), (unsigned long long)g_alias_orph_cache, (unsigned long long)g_alias_orph_rw, (unsigned long long)g_alias_orph_valve, (unsigned long long)g_pkg_reuploads, (unsigned long long)g_arena_made, (unsigned long long)(arena_bytes() >> 20), (unsigned long long)g_arena_cuts, (unsigned long long)arena_waits(), nghost, (unsigned long long)ghost_puts, (unsigned long long)ghost_kept, (unsigned long long)ghost_shared, avail);
    // GPU 工作集：设备建议上限（recommendedMaxWorkingSetSize）与本进程此刻的 GPU 分配量。#1449（0100B8E016F76000，iPhone）报 kIOGPUCommandBufferCallbackErrorOutOfMemory，
    //   诊断里只有分配量、没有上限，判不了离上限多远
    {   uint64_t ws = (uint64_t)g_dev.recommendedMaxWorkingSetSize, cur = (uint64_t)g_dev.currentAllocatedSize;
        MLOG("GPU working set up to frame %llu: allocated %llu MB of the device's recommended maximum %llu MB (%.0f%%)", frame, (unsigned long long)(cur >> 20), (unsigned long long)(ws >> 20), ws ? 100.0 * (double)cur / (double)ws : 0.0); }
    MLOG("landing up to frame %llu: landed %llu times (%llu KB), skipped %llu times (%llu KB) as written by the game after the GPU write; orphan write-backs landed %llu (%llu KB), skipped %llu (%llu KB)", frame,
         (unsigned long long)atomic_load(&g_lr_n[LR_LANDED]), (unsigned long long)(atomic_load(&g_lr_b[LR_LANDED]) >> 10), (unsigned long long)atomic_load(&g_lr_n[LR_SKIPPED]), (unsigned long long)(atomic_load(&g_lr_b[LR_SKIPPED]) >> 10),
         (unsigned long long)atomic_load(&g_lr_n[LR_ORPH_LANDED]), (unsigned long long)(atomic_load(&g_lr_b[LR_ORPH_LANDED]) >> 10), (unsigned long long)atomic_load(&g_lr_n[LR_ORPH_SKIPPED]), (unsigned long long)(atomic_load(&g_lr_b[LR_ORPH_SKIPPED]) >> 10));
    { hl_unfair_lock(&g_rh_lk); unsigned rn = g_rh_n; uint64_t rb = g_rh_bytes; os_unfair_lock_unlock(&g_rh_lk);   // 回收贴图堆（rh_*）
      MLOG("recycled texture heaps up to frame %llu: made %llu, reused %llu, trimmed %llu in total; waiting %u, %llu MB%s", frame, (unsigned long long)g_rh_made, (unsigned long long)g_rh_reused, (unsigned long long)g_rh_trimmed, rn, (unsigned long long)(rb >> 20), rh_on() ? "" : " (off)"); }
    {   uint64_t k[8]; nvn_res_by_kind(k);
        MLOG("residency set by kind up to frame %llu: textures %llu, %llu MB; GPU-private buffers %llu, %llu MB; shared buffers (mostly zero-copy memory pools: the game's own memory) %llu, %llu MB; other %llu, %llu MB",
             frame, (unsigned long long)k[0], (unsigned long long)(k[1] >> 20), (unsigned long long)k[2], (unsigned long long)(k[3] >> 20),
             (unsigned long long)k[4], (unsigned long long)(k[5] >> 20), (unsigned long long)k[6], (unsigned long long)(k[7] >> 20)); }
    {   // 大池：每个池报块数（块互不重叠，同一片只建一个缓冲）、块长合计、其中驻留的、整池一块没有、并块下表还没退的旧缓冲
        hl_mutex_lock(&g_mu);
        for (int q = 0; q < g_nbig; q++) { big_pool *b = &g_big[q]; size_t nk = ((b->b - b->a) >> 24) + 1; uint64_t sum = 0, rs = 0, ob = 0; int nc = 0, prev = -1;
            for (size_t k = 0; k < nk; k++) { int i = b->chunk[k] - 1; if (i < 0 || i >= g_npool || i == prev) continue; prev = i; uint64_t sz = g_pools[i].buf.length; nc++; sum += sz; if (g_pools[i].res) rs += sz; }
            for (id<MTLBuffer> o in b->old) ob += o.length;
            MLOG("big pool %#lx+%llu MB up to frame %llu: %d chunks, %llu MB in all (%llu MB resident); whole-pool buffer %s; merged-away chunk buffers not yet retired %lu, %llu MB", (unsigned long)b->lo, (unsigned long long)((b->hi - b->lo) >> 20), frame, nc,
                 (unsigned long long)(sum >> 20), (unsigned long long)(rs >> 20), b->full ? "yes" : "no", (unsigned long)b->old.count, (unsigned long long)(ob >> 20)); }
        pthread_mutex_unlock(&g_mu); }
    {   // What the memory pools put in the residency set (on a phone: wired), and the uploads read from pools that hold only textures without putting them there (up_tex_src)
        uint64_t pall = 0, pres_b = 0; int pn = 0;
        hl_mutex_lock(&g_mu); for (int i = 0; i < g_npool; i++) { uint64_t sz = g_pools[i].hi - g_pools[i].lo; pall += sz; if (g_pools[i].res) pres_b += sz; } pn = g_npool; pthread_mutex_unlock(&g_mu);
        MLOG("memory pools up to frame %llu: %d pools %llu MB, resident %d pools %llu MB; texture uploads from pools that hold only textures, not made resident: %llu (%llu MB read in all)", frame, pn, (unsigned long long)(pall >> 20),
             pres, (unsigned long long)(pres_b >> 20), (unsigned long long)g_up_src_n, (unsigned long long)(g_up_src_bytes >> 20)); }
    tess_stat_line(frame);
    @autoreleasepool {   // 存储接管丢掉的贴图还活着多少、谁留着（块压缩别名表的写入者贴图 wtex）
        hl_unfair_lock(&g_evict_lk); NSArray *ev = g_evict_w ? g_evict_w.allObjects : @[]; uint64_t evn = g_evict_n; os_unfair_lock_unlock(&g_evict_lk);
        uint64_t evb = 0, inb = 0, inn = 0, wn = 0, wb = 0; CFMutableSetRef ws = CFSetCreateMutable(NULL, 0, NULL);
        hl_mutex_lock(&g_bcal_mu); uint64_t bn = atomic_load(&g_bcal_n);
        for (uint32_t i = 0; i < g_bcal.cap; i++) { bcal_e *e = nvn_hm_val_at(&g_bcal, i); if (e && e->wtex) { wn++; wb += ((__bridge id<MTLTexture>)e->wtex).allocatedSize; CFSetAddValue(ws, e->wtex); } }
        pthread_mutex_unlock(&g_bcal_mu);
        for (id<MTLTexture> m in ev) { evb += m.allocatedSize; if (CFSetContainsValue(ws, (__bridge const void *)m)) { inn++; inb += m.allocatedSize; } }
        CFRelease(ws);
        MLOG("textures dropped on storage takeover still alive up to frame %llu: %lu, %llu MB (of %llu dropped in total; held by the block-compressed alias table %llu, %llu MB); that table: %llu entries, %llu writer textures kept, %llu MB, let go as overwritten %llu, %llu MB in total (still named elsewhere, reference only %llu; stale shared-storage entry taken out with it %llu)",
             frame, (unsigned long)ev.count, (unsigned long long)(evb >> 20), (unsigned long long)evn, (unsigned long long)inn, (unsigned long long)(inb >> 20), (unsigned long long)bn, (unsigned long long)wn, (unsigned long long)(wb >> 20), (unsigned long long)g_bcal_dropped, (unsigned long long)(g_bcal_dropped_b >> 20), (unsigned long long)g_bcal_dropped_live, (unsigned long long)g_bcal_dropped_alias); }
    { void mtl_vc_stats(unsigned *, uint64_t *, uint64_t *), mtl_tb2_stats(uint64_t *, uint64_t *, uint64_t *, uint64_t *); uint64_t mtl_tex_mis_count(void); unsigned vn; uint64_t vh, vm, tb, tm, tf, tt;
      mtl_vc_stats(&vn, &vh, &vm); mtl_tb2_stats(&tb, &tm, &tf, &tt);
      MLOG("texture views by texture (vc_get): %u textures hold cached views; %llu views reused, %llu made in total; texture buffers bound as 2D rows for wrapped 1D fetches %llu times, %llu made, %llu failed, "
           "%llu made with a partial last row, exact forms that did not fit %llu (tbuf_as_2d); texture type mismatches no view bridges %llu in total (tex_mis_note); scaled-fetch entries on texture buffers %llu, of them with a scale other than 1 %llu (wd_tex_scales)",
           vn, (unsigned long long)vh, (unsigned long long)vm, (unsigned long long)tb, (unsigned long long)tm, (unsigned long long)tf, (unsigned long long)tt, (unsigned long long)g_tb2_inexact, (unsigned long long)mtl_tex_mis_count(),
           (unsigned long long)g_wd_ts_tbuf, (unsigned long long)g_wd_ts_tbuf_scaled); }
    if (g_allocprof > 0) { char ab[256]; int o = 0; for (int i = 0; i < g_alloc_n && o < 200; i++) o += snprintf(ab + o, sizeof ab - o, " #%d %llu MB", i, (unsigned long long)(g_alloc4[i].allocatedSize >> 20));
        for (int i = 0; i < 3 && o < 240; i++) o += snprintf(ab + o, sizeof ab - o, " up%d %llu pres%d %llu", i, (unsigned long long)(g_up_alloc4[i].allocatedSize >> 20), i, (unsigned long long)(g_present_alloc4[i].allocatedSize >> 20));
        MLOG("command allocator usage:%s", ab);
        MLOG("GPU allocation growth by function: pass end %llu MB, pass begin %llu MB, pipeline fetch %llu MB, argument buffers %llu MB, texture fetch %llu MB", g_ap_fn[0] >> 20, g_ap_fn[1] >> 20, g_ap_fn[2] >> 20, g_ap_fn[3] >> 20, g_ap_fn[4] >> 20); }
    if (g_allocprof > 0) { int top[4] = {-1, -1, -1, -1}; for (int o = 0; o < 64; o++) for (int k = 0; k < 4; k++) if (top[k] < 0 || g_ap_bytes[o] > g_ap_bytes[top[k]]) { for (int j = 3; j > k; j--) top[j] = top[j - 1]; top[k] = o; break; }
        MLOG("GPU allocation growth by op: op%d %llu MB, op%d %llu MB, op%d %llu MB, op%d %llu MB", top[0], g_ap_bytes[top[0]] >> 20, top[1], g_ap_bytes[top[1]] >> 20, top[2], g_ap_bytes[top[2]] >> 20, top[3], g_ap_bytes[top[3]] >> 20); }
}
void nvn_be_pkg_stats(uint64_t *uploads, uint64_t *reuploads) { *uploads = g_pkg_uploads; *reuploads = g_pkg_reuploads; }
uint64_t nvn_be_pkg_same(void) { return g_pkg_same; }
void nvn_be_pkg_gpu_stats(uint64_t *writes, uint64_t *kept, uint64_t *partial) { *writes = g_pkg_gpu_writes; *kept = g_pkg_gpu_kept; *partial = g_pkg_partial; }   // GPU writes into uploaded textures; checks that left the GPU's content; partial re-uploads   // written pages whose texture bytes were unchanged: re-uploads skipped
uint64_t nvn_be_pkg_miss(void) { return g_pkg_miss; }
// Texture lifecycle counters (DM_NVN_ALLOCPROF): init / host-creation failure / release. The failure lines above already carry ser= / samples / levels;
//   these counters answer the other question a diagnostic log has to answer: "did the game issue any texture creation in this window at all?"
//   A flat init counter means the guest never asked (game-side), not that the host refused (host-side) — the two need different follow-ups.
void nvn_be_tex_counters(uint64_t *init, uint64_t *rel) {
    if (init) *init = atomic_load(&g_tex_init_n);
    if (rel)  *rel  = atomic_load(&g_tex_rel_n);
}
void nvn_be_tex_tick(uint64_t frame) {
    if (g_allocprof < 0) g_allocprof = getenv("DM_NVN_ALLOCPROF") != NULL;
    if (g_allocprof <= 0 || (frame % 300) != 0) return;
    static uint64_t pi, pr;
    uint64_t i = atomic_load(&g_tex_init_n), r = atomic_load(&g_tex_rel_n);
    MLOG("[tex] frame %llu: init %llu (+%llu) / release %llu (+%llu) / live %lld",
         (unsigned long long)frame, (unsigned long long)i, (unsigned long long)(i - pi),
         (unsigned long long)r, (unsigned long long)(r - pr), (long long)(i - r));
    pi = i; pr = r;
}
void mtl_vc_drop(uint64_t ser);
static void tex_final_drop_ex(uint64_t ser, int bump_gen) { serial_del_why_ex(ser, DR_FINALIZED, bump_gen); mtl_vc_drop(ser); gpw_forget(ser); wd_release(ser); }   // a finalized texture nothing names any more
static void tex_final_drop(uint64_t ser) { tex_final_drop_ex(ser, 1); }
void nvn_be_tex_release(tex_t *t) {
    if (!t->serial) return;
    atomic_fetch_add(&g_tex_rel_n, 1);
    rmu_lock(); int held = serial_pool_named(t->serial); rmu_unlock();   // g_rmu before g_smu, as everywhere
    hl_mutex_lock(&g_smu);
    nvn_hm_del(&g_tex_live, &t->serial);
    nvn_hm_del(&g_snap_texaddr, &t->serial);
    if (held) {   // a pool registration still names it: it stays (g_pool_held), released when the last registration goes (pool_held_check)
        nvn_hm_put(&g_pool_held, &t->serial, (void *)1);
        // as a finalize always did: the IDs' cached views resolve again (tex_by_id view_ser), so a remapped sparse texture is checked against its page table. A buffer texture is never
        //   sparse and its view is shared by (pool, memory, descriptor) (g_tbuf_views): bumping here rebuilt the pool tables at every transient buffer-texture serial (#2293)
        if (t->d.target != NVN_TEXTURE_TARGET_BUFFER) g_ser_gen++;
        pthread_mutex_unlock(&g_smu);
        mtl_vc_drop(t->serial);   //   (pkg_sparse_clean) instead of reading what its old mapping held (t_nvn_tex_finalize remap: 73, read 255); the texture itself stays
        // S2Arm widen: its render-target registration goes as at any finalize (after the next submission replays), not with the pool hold. 12-05 D-G632: a game that
        //   re-initializes its transient targets every frame and registers each into a new texture pool ID kept every old serial pool-held, so the widen table grew with
        //   the pool (6116 held, IDs up to 11520) and was full by submit 1000; later targets stopped being widened and the picture alternated 720 / 840 high.
        //   If replay samples the old serial by its ID, the sampling path registers it again for that submission (widen_glue.inc wd_frag_tex: wider storage than declared)
        wd_release(t->serial);
        t->serial = 0;
        return;
    }   // 即时存档的「序号 → 对象地址」表跟着删：原先只增不删，随游玩时长涨，存档时逐项查可读（每项一次系统调用）越来越慢
    id holder = hm_get_id(&g_by_serial, &t->serial);
    if ([holder isKindOfClass:[NvPkg class]]) {
        // #778 (reporter shengyifan's minimal repro): a texture the GPU wrote (NvPkg) is finalized while recorded commands still sample it by this serial
        //   (late / in flight). Dropping it from g_by_serial made tex_get re-create it from the all-zero guest storage (an open-world game's 100x56 / 400x225 R8 masks:
        //   one-frame light / dark flashes on iPad). Keep the GPU result under the existing bounded ghost-ring lifetime instead, as tex_put does for evicted ones
        tex_put_locked(t->serial, holder);
        ser_map_del_locked(SR_LIVE, &g_by_serial, t->serial); drop_note(t->serial, DR_FINALIZED);   // borrow-safe: the ghost ring keeps holder (tex_put_locked above), so a replay borrowing it this submission still has it
    }
    pthread_mutex_unlock(&g_smu);
    uint64_t ser = t->serial;
    tex_final_drop_ex(ser, 0);
    // Re-check under g_rmu after unlock: if a pool registration raced to name ser while g_rmu was unlocked, bump g_ser_gen so its cached view re-resolves.
    rmu_lock(); int late_held = serial_pool_named(ser); rmu_unlock();
    if (late_held) { hl_mutex_lock(&g_smu); g_ser_gen++; pthread_mutex_unlock(&g_smu); }
    // Idempotent: nvnTextureFinalize clears magic but NOT serial, so a repeated Finalize used to walk this whole path a second time
    //   (release counter inflated until "live" went negative). Zeroing the serial makes the second call return at the line above.
    t->serial = 0;
}

