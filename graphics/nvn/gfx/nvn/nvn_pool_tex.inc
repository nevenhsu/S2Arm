// Texture / sampler pools the GPU indexes itself: what the tables hold, which textures the GPU read (the read marks, nvn_pool_mark.h), pins and eviction.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Texture / sampler pools for handles traced to no slot (nvn_refl.h TEXP / SAMPP, Dsh.cs PoolArrays) ----------
// Upstream reference implementation (MIT) the reference port nvn_mtl.m pool_gpu / pool_seen_scan (cf3ec563, b1d7c707, 6121fd75) for what a table holds; how it is kept is this host's own (11-06, below).
// A shader that reads a texture handle from game memory names a texture by its ID in the pool bound at the draw. The translator used to declare a 32-entry array, index min(ID, 31), and
// the host bound slot k at element k: a handle naming ID 32 or above (nearly all of them) read some other texture (11-06 Ocarina of Time: 4,454 shaders, one sampled was a shadow's depth
// compare). Now a table per element type and pool base: the bound n (DMSH_POOL_HEAD bytes of head), then the resource ID of each ID of the pool (base = S.tex_base / S.samp_base, as
// ubo_tex_id adds), the dummy where an ID holds nothing or a texture of another type, and the dummy at n for IDs past the table.
// A table is walked once, when its key is first asked for, and from then on kept entry by entry, in place: an ID registered, dropped or given another texture (pool_dirty, from the
//   registration paths), an object a table names leaving the residency set (pool_pin_retire, from res_remove: a replaced, upgraded, overwritten or finalized texture), an ID a shader
//   read for the first time or whose CPU-written texture may have been re-uploaded (pool_seen_scan), and the small textures the budget left out (pool_left_scan, once a frame). Upstream
//   walked every ID again on any registration or texture change, and one of them in 2 ms of walks a submission; on an iPhone a walk of Ocarina of Time's 33,024 IDs takes 2–4 ms, so
//   tables stood stale into later submissions naming freed textures (GPU address faults ~4,500 frames in), and walking every changed table every submission took the game to 20 fps
//   and ran the low address space out (11-06 builds 38 / 40 / 42).
// What a table names stays alive and resident until the submissions that may read it have completed, whoever else lets it go: the table retains each object (obj), and each of its
//   allocations (the texture, its root texture, a texture buffer's buffer, an atomic view's storage) is pinned: res_remove of a pinned allocation leaves it resident and only notes it,
//   the next pool_gpu looks its entries up again, and the allocation leaves (defer_obj_release, behind this submission) once no entry names it. An entry it replaces is unref'd behind
//   this submission (defer_obj_unref): a draw already encoded may still read it. The buffer stays; past its room a larger one takes over and the old one leaves behind this submission.
// Caller holds g_rmu
#define POOL_TABS 16
typedef struct {
    __strong id<MTLBuffer> buf; uint64_t *slots; uint64_t gpu, dummy; uint32_t cap, n;   // n IDs from base (entry n the dummy); cap: entries the buffer has room for
    int used, samp, dtt, dpf, rw, base;   // rw: an image table (the shader writes through it, access::write / read_write): entries need the shader-write usage, the dummy is writable
    void **obj;   // per entry: the object it names, retained by the table; NULL: the dummy
    uint64_t wsub;   // rw: the submission whose GPU writes its textures were last marked for (pool_mark_writes)
    uint64_t bound_fence;   // g_fence + 1 when pool_gpu last handed buf to a draw/dispatch; > pin_done() means GPU may still read buf
} pool_tab;
static pool_tab g_ptab[POOL_TABS]; static unsigned g_ptab_next; static int g_ptab_max; static _Atomic int g_ptab_any;
static void pool_seen_clear_slices(int id_) {   // id_'s bit in the slices of tables at a non-zero base too (pool_seen_gpu)
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (!t->used || t->samp || !t->base || id_ < t->base || (uint32_t)(id_ - t->base) >= POOL_SEEN_WORDS * 32) continue;
        uint32_t l = (uint32_t)(id_ - t->base); atomic_fetch_and((_Atomic uint32_t *)g_seen_ptr + (size_t)(1 + k) * POOL_SEEN_WORDS + (l >> 5), ~(1u << (l & 31))); }
}
static int pool_seen_any_slices(int id_) {
    if (!g_seen_ptr) return 0;
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (!t->used || t->samp || !t->base || id_ < t->base || (uint32_t)(id_ - t->base) >= POOL_SEEN_WORDS * 32) continue;
        uint32_t l = (uint32_t)(id_ - t->base);
        if (atomic_load_explicit((_Atomic uint32_t *)g_seen_ptr + (size_t)(1 + k) * POOL_SEEN_WORDS + (l >> 5), memory_order_relaxed) & (1u << (l & 31))) return 1; }
    return 0;
}
static uint64_t g_psnap_gen = 1;   // bumped when a table's address changes (made, grown, dropped): an argument block holding a pool address is not reused past it (encode_args_ ab_pgen)
// Counters (t_nvn_pool_tex reads them): whole walks, buffers made, entries looked up again by cause
static uint64_t g_pool_walks, g_pool_made, g_pool_upd_dirty, g_pool_upd_ret, g_pool_upd_seen, g_pool_upd_left, g_pool_calls; static double g_pool_ms, g_pool_walk_ms;
// Made only when a shader read it (pool_seen_word): that submission read the dummy (a one-frame black flash, #2269), counted whole run and since the last pool tables line.
//   Floor by design: the textures the budget left out of a table's first walk that a shader reads that same submission (Ocarina of Time cold start: the same 11 IDs at 30 and 60 Hz,
//   the frame's budget already spent 33–64 MB of 32) — only making every registered texture up front avoids them (about 2.5 GB more); not counted as a defect
static uint64_t g_pool_seen_late, g_pool_seen_late_last;
// How each texture ID's last lookup for a table ended (pool_tex_obj), for the case lines above: why one a shader read was not made before
enum { PM_NEVER, PM_STORAGE, PM_FAILED, PM_LEFT, PM_UNWRITTEN, PM_MADE, PM_DIRTY };
static uint8_t g_pool_miss[1u << 20];
static const char *const k_pool_miss[] = {"never looked up", "storage not live at its last lookup", "making it failed at its last lookup", "left out by the budget at its last lookup",
                                          "an unwritten target at its last lookup", "made before (since dropped)", "registered, not looked up since"};
static void pool_miss_set(int id_, int why) { if (id_ > 0 && id_ < (1 << 20)) g_pool_miss[id_] = (uint8_t)why; }
// Whether a registered texture's storage still exists before a walk makes a texture no draw has bound: a game leaves IDs registered after it is done with their textures, and upstream's
// first pool walk crashed on a finalized pool's garbage storage (its GitHub issue #934). So: not marked gone (its pool was finalized, treg_drop_pool_views), the pool object is live
// (nvnMemoryPoolFinalize clears the magic) and an ordinary pool's storage lies in a pool the host maps (otherwise the upload would read the guest address on the CPU)
static int tex_storage_live(const treg_t *r) {
    const tex_t *t = &r->t; const pool_t *p = t->pool;
    if (r->gone || (p && p->magic != MAGIC('P', 'O', 'O', 'L'))) return 0;
    if (p && nvn_sparse_pool(p)) return 1;
    if (!t->mem) return 0;
    hl_mutex_lock(&g_mu); int ok = pool_known((uint64_t)(uintptr_t)t->mem, t->L.size ? t->L.size : 1); pthread_mutex_unlock(&g_mu);
    return ok;
}
// A handle read from game memory may name any registered texture, and on the console that costs nothing: the data is in the pool and a handle is a number. Here each is a Metal texture beside
// the pool's copy, and making them all took Ocarina of Time past Metal's working set on a 16 GB Mac (upstream: 12.1 GB, once a kernel panic at 14.7 GB wired). Shaders read few of them:
// a shader's read sets the ID's bit (pool_seen) and those are made whatever the budget, up to POOL_REQ_BYTES a frame (a budget without this left out exactly the large textures those
// shaders read: scenery in shadow near black, upstream). The smallest textures are made up front, POOL_FRAME_BYTES a frame while what the GPU really holds stays under half the working
// set (and, where known, memory headroom above mem_margin), as a pass that runs once (a bake) has no second frame to find its texture in, and a texture registered while the game streams
// is read the frame it arrives. A read of the rest finds the dummy until the next submission folds its bit.
// The limit used to be device-allocated bytes under a twentieth of the working set, but currentAllocatedSize counts every zero-copy wrap of game memory (several times over, see
// nocopy_buf): in play it was over that twentieth always (player diagnostics: 0.7–6.8 GB against a few hundred MB), nothing was made up front, and each newly streamed texture
// showed the dummy for a frame before the seen scan made it
enum { POOL_FRAME_BYTES = 32u << 20, POOL_REQ_BYTES = 128u << 20 };
static uint64_t g_walk_frame = ~0ull, g_walk_spent, g_walk_req, g_live_spent;   // g_live_spent: what the registration batches made this frame (pool_room_live)
static uint64_t pool_tex_size(const tex_t *t) { return t->L.size ? t->L.size : 1; }
uint64_t s2a_gpu_alloc_bytes(void) {   // 浮层「GPU 已分配」（runtime/src/hud.c 弱定义）：设备总量减去零拷贝缓冲（游戏内存，已在进程实占里；nocopy_buf）
    if (!g_dev) return 0;
    uint64_t a = (uint64_t)g_dev.currentAllocatedSize, z = atomic_load(&g_nocopy_bytes);
    return a > z ? a - z : 0;
}
static void pool_walk_frame(void) { uint64_t f = atomic_load(&g_cur_frame); if (f != g_walk_frame) { g_walk_frame = f; g_walk_spent = 0; g_walk_req = 0; g_live_spent = 0; } }
// What may still be made up front this frame: gpu = GPU allocation without the zero-copy wraps (s2a_gpu_alloc_bytes), ws = recommendedMaxWorkingSetSize, spent = made this frame
// floor: the headroom made-up-front textures must leave. Not below what idle-texture reclaim brings headroom back to (2 × tex_reclaim_low, see tex_idle_reclaim):
//   those textures sit in pool tables, which reclaim skips (tex_pinned), so making them between reclaim's threshold and its target pinned memory it could then not take back
static inline uint64_t pool_dev_ws(void) { static uint64_t ws; if (!ws && g_dev) ws = (uint64_t)g_dev.recommendedMaxWorkingSetSize; return ws; }
static uint64_t pool_avail_floor(uint64_t margin, uint64_t reclaim_low) { return 2 * reclaim_low > margin ? 2 * reclaim_low : margin; }
static uint64_t pool_room_calc(uint64_t gpu, uint64_t ws, uint64_t spent, int has_avail, uint64_t avail, uint64_t floor) {
    if (has_avail && avail <= floor) return 0;
    uint64_t cap = ws / 2; if (gpu >= cap) return 0;
    uint64_t head = cap - gpu, left = spent < POOL_FRAME_BYTES ? POOL_FRAME_BYTES - spent : 0;
    return head < left ? head : left;
}
static uint64_t pool_room(void) {
    pool_walk_frame();
    uint64_t avail = 0; int has = mem_avail(&avail);
    return pool_room_calc(s2a_gpu_alloc_bytes(), pool_dev_ws(), g_walk_spent, has, avail, pool_avail_floor(mem_margin(), tex_reclaim_low()));
}
// The registration batch's room: charged only with what registration batches made this frame, not what the budget queue made (pool_left_scan runs once a frame, often in its
//   first pool_gpu; on the shared count it took the frame's 32 MB and the textures the game registered later that frame went to the queue and read the dummy, #2269 B)
static uint64_t pool_room_live(void) {
    pool_walk_frame();
    uint64_t avail = 0; int has = mem_avail(&avail);
    return pool_room_calc(s2a_gpu_alloc_bytes(), pool_dev_ws(), g_live_spent, has, avail, pool_avail_floor(mem_margin(), tex_reclaim_low()));
}
// A render target no pass has written holds nothing to read, and a pass makes its texture when it renders. Made for a read, one that only registers next frame's target took three times the
// textures and 17 GB allocated on Ocarina of Time (upstream): the game re-registers its IDs with transient targets, whose IDs a shader read as the previous texture
//   "No pass has written" is about the storage, not the object: an NVN texture object is a description, its content is the memory. A game that draws through one object and registers
//   another over the same storage for its shaders (the same description but for use flags such as COMPRESSIBLE: the sharing table's key, alias_key_of) reads what the first drew; judged by
//   the second object's own serial it read the dummy for good, however much the first drew. A shared texture already made over that storage and description means it is not unwritten
static int pool_unwritten_target(const tex_t *t) {   // caller holds g_rmu (g_smu is taken after it, as everywhere)
    if (!(t->d.flags & NVN_TEXTURE_FLAGS_COMPRESSIBLE) || !t->serial || tex_get(t->serial)) return 0;
    alias_key ak; alias_key_of(&ak, t);
    hl_mutex_lock(&g_smu); int shared = nvn_hm_get(&g_alias, &ak) != NULL; pthread_mutex_unlock(&g_smu);
    if (shared) { static int n; if (n++ < 8) MLOG("texture pool: render target ser=%llu %ux%u format %#x has no host texture of its own, but its storage was drawn through another object: read as that texture (previously the dummy, reading 0; case %d)",
                                               (unsigned long long)t->serial, t->d.width, t->d.height, t->d.format, n); }
    return !shared;
}
static int pool_unmade(int id_) { return id_ > 0 && id_ < g_ntreg && g_treg[id_].ok && !g_treg[id_].gone && !g_treg[id_].view && !tex_get(g_treg[id_].t.serial); }
// Hot pool-texture prewarm (#2269 follow-up: avoid the 1-frame dummy flash on first use at load while keeping cold textures limit=0):
//   Any registered pool texture a shader reads after pool_tab_new left it out (g_pool_seen_late, or refreshed from earlier runs) is fingerprinted
//   via tp_fp_u and persisted to pool_hot.tsv alongside tex_pre.tsv (capped at POOL_HOT_MAX_BYTES / POOL_HOT_MAX_ENTRIES).
//   On later runs, pool_tab_new prebuilds ONLY textures matching pool_hot.tsv (cold textures keep limit=0), and obeys the same memory headroom
//   (pool_avail_floor) and ws/2 limit so iPhone headroom is never squeezed.
enum { POOL_HOT_MAX_BYTES = 128u << 20, POOL_HOT_MAX_ENTRIES = 1024 };
static os_unfair_lock g_ph_lk = OS_UNFAIR_LOCK_INIT;
static const char *g_ph_path_test;   // unit-test override
static nvn_hmap g_ph_want = {.klen = sizeof(tp_kf)}, g_ph_keys = {.klen = sizeof(tp_kf)}, g_ph_rec_ser = {.klen = 8};
static tp_ent *g_ph_prev; static uint32_t g_ph_nprev;
static tp_kf *g_ph_run; static uint32_t g_ph_nrun, g_ph_runcap;
static int g_ph_loaded, g_ph_on, g_ph_dirty;
static uint64_t g_ph_spent, g_ph_hit_n, g_ph_last_save_frame;
static uint32_t *g_ph_pre_bits; static uint32_t g_ph_pre_words;

static NSString *ph_file_path(void) {
    if (g_ph_path_test) return [NSString stringWithUTF8String:g_ph_path_test];
    const char *env = getenv("DM_POOL_HOT_PATH");
    if (env && *env) return [NSString stringWithUTF8String:env];
    NSString *p = pso_user_path();
    return p ? [[p stringByDeletingLastPathComponent] stringByAppendingPathComponent:@"pool_hot.tsv"] : nil;
}
static uint64_t ph_fp(const tex_t *t) {
    if (!t->mem || !t->pool || nvn_sparse_pool(t->pool)) return 0;
    uint64_t len = tex_rd_size(t); if (!len) return 0;
    int ut = 0; uint64_t fp = tp_fp_u(t, &ut);
    if (!fp) return 0;
    if (ut) {   // skip all-zero untouched pages so uninitialized storage cannot match unrelated cold textures
        uint8_t zero[2 * TP_FP_SPAN]; memset(zero, 0, sizeof zero);
        size_t o = len > TP_FP_SPAN ? 2 * TP_FP_SPAN : (size_t)len;
        if (fp == (span_hash(zero, o) ^ len)) return 0;
    }
    return fp;
}
static void ph_pre_set(int id_) {
    if (id_ <= 0 || id_ >= (1 << 20)) return;
    uint32_t w = (uint32_t)id_ >> 5;
    if (w >= g_ph_pre_words) {
        uint32_t nw = w + 64;
        uint32_t *nb = realloc(g_ph_pre_bits, nw * 4); if (!nb) return;
        memset(nb + g_ph_pre_words, 0, (nw - g_ph_pre_words) * 4);
        g_ph_pre_bits = nb; g_ph_pre_words = nw;
    }
    g_ph_pre_bits[w] |= 1u << (id_ & 31);
}
static int ph_pre_take(int id_) {
    if (id_ <= 0) return 0;
    uint32_t w = (uint32_t)id_ >> 5;
    if (w >= g_ph_pre_words) return 0;
    uint32_t b = 1u << (id_ & 31);
    int was = (g_ph_pre_bits[w] & b) != 0;
    g_ph_pre_bits[w] &= ~b;
    return was;
}
static void ph_load_locked(void) {
    g_ph_loaded = 1;
    const char *e = getenv("DM_POOL_HOT");
    if (e && !strcmp(e, "0")) return;
    NSString *p = ph_file_path(); if (!p) return;
    FILE *f = fopen(p.fileSystemRepresentation, "r"); if (!f) return;
    char ln[256];
    if (!fgets(ln, sizeof ln, f) || strncmp(ln, "# pool_hot v1", 13)) { fclose(f); return; }
    while (fgets(ln, sizeof ln, f)) {
        tp_ent ent; memset(&ent, 0, sizeof ent); unsigned long long by, fp;
        if (ln[0] == '#' || sscanf(ln, "%x %u %u %u %u %u %x %llu %llx %d",
            &ent.k.fmt, &ent.k.w, &ent.k.h, &ent.k.dep, &ent.k.lv, &ent.k.tgt, &ent.k.fl, &by, &fp, &ent.age) != 10) continue;
        ent.k.bytes = by; ent.k.fp = fp;
        if (g_ph_nprev % 256 == 0) {
            tp_ent *q = realloc(g_ph_prev, (g_ph_nprev + 256) * sizeof *q); if (!q) break; g_ph_prev = q;
        }
        g_ph_prev[g_ph_nprev++] = ent;
        nvn_hm_put(&g_ph_want, &ent.k, (void *)((uintptr_t)nvn_hm_get(&g_ph_want, &ent.k) + 1));
        tp_kf mk = ent.k; mk.fp = 0; nvn_hm_put(&g_ph_keys, &mk, (void *)1);
    }
    fclose(f);
    g_ph_on = g_ph_nprev > 0;
    if (g_ph_on) MLOG("[poolhot] hot list %s: %u entries loaded", p.UTF8String, g_ph_nprev);
}
static void ph_save_maybe(int sync_write, int force) {
    hl_unfair_lock(&g_ph_lk);
    uint64_t f = atomic_load(&g_cur_frame);
    if (!g_ph_dirty || (!force && f < g_ph_last_save_frame + 180)) { os_unfair_lock_unlock(&g_ph_lk); return; }
    const char *e = getenv("DM_POOL_HOT");
    NSString *p = (e && !strcmp(e, "0")) ? nil : ph_file_path();
    if (!p) { g_ph_dirty = 0; os_unfair_lock_unlock(&g_ph_lk); return; }
    g_ph_dirty = 0; g_ph_last_save_frame = f;
    nvn_hmap seen = {.klen = sizeof(tp_kf)};
    size_t cap = (size_t)(g_ph_nrun + g_ph_nprev) * 96 + 96;
    char *buf = malloc(cap);
    if (!buf) { os_unfair_lock_unlock(&g_ph_lk); return; }
    size_t o = 0;
    o += snprintf(buf + o, cap - o, "# pool_hot v1: format w h depth levels target flags bytes fingerprint age\n");
    for (uint32_t i = 0; i < g_ph_nrun; i++) {
        const tp_kf *k = &g_ph_run[i];
        nvn_hm_put(&seen, k, (void *)((uintptr_t)nvn_hm_get(&seen, k) + 1));
        o += snprintf(buf + o, cap - o, "%x %u %u %u %u %u %x %llu %016llx 0\n",
                      k->fmt, k->w, k->h, k->dep, k->lv, k->tgt, k->fl, (unsigned long long)k->bytes, (unsigned long long)k->fp);
    }
    uint32_t kept = 0;
    for (uint32_t i = 0; i < g_ph_nprev; i++) {
        const tp_ent *ent = &g_ph_prev[i];
        uintptr_t c = (uintptr_t)nvn_hm_get(&seen, &ent->k);
        if (c) { nvn_hm_put(&seen, &ent->k, (void *)(c - 1)); if (c == 1) nvn_hm_del(&seen, &ent->k); continue; }
        if (ent->age + 1 >= 3) continue;
        kept++;
        o += snprintf(buf + o, cap - o, "%x %u %u %u %u %u %x %llu %016llx %d\n",
                      ent->k.fmt, ent->k.w, ent->k.h, ent->k.dep, ent->k.lv, ent->k.tgt, ent->k.fl,
                      (unsigned long long)ent->k.bytes, (unsigned long long)ent->k.fp, ent->age + 1);
    }
    nvn_hm_clear(&seen, NULL); free(seen.slots);
    uint32_t nrun = g_ph_nrun;
    os_unfair_lock_unlock(&g_ph_lk);
    NSData *d = [NSData dataWithBytesNoCopy:buf length:o freeWhenDone:YES];
    if (sync_write) {
        NSString *tmp = [p stringByAppendingString:@".tmp"];
        if ([d writeToFile:tmp atomically:NO]) rename(tmp.fileSystemRepresentation, p.fileSystemRepresentation);
    } else {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
            NSString *tmp = [p stringByAppendingString:@".tmp"];
            if ([d writeToFile:tmp atomically:NO] && !rename(tmp.fileSystemRepresentation, p.fileSystemRepresentation))
                MLOG("[poolhot] hot list written: %u from this run, %u kept from earlier runs", nrun, kept);
        });
    }
}
static void ph_session_reset(void) {
    ph_save_maybe(1, 1);
    hl_unfair_lock(&g_ph_lk);
    nvn_hm_clear(&g_ph_want, NULL); nvn_hm_clear(&g_ph_keys, NULL); nvn_hm_clear(&g_ph_rec_ser, NULL);
    free(g_ph_prev); g_ph_prev = NULL; g_ph_nprev = 0;
    free(g_ph_run); g_ph_run = NULL; g_ph_nrun = g_ph_runcap = 0;
    free(g_ph_pre_bits); g_ph_pre_bits = NULL; g_ph_pre_words = 0;
    g_ph_loaded = g_ph_on = g_ph_dirty = 0;
    g_ph_spent = g_ph_hit_n = g_ph_last_save_frame = 0;
    os_unfair_lock_unlock(&g_ph_lk);
}
static void ph_record_tex(const tex_t *t) {
    const char *e = getenv("DM_POOL_HOT");
    if ((e && !strcmp(e, "0")) || !t->serial || !ph_file_path()) return;
    uint64_t fp = ph_fp(t); if (!fp) return;
    tp_kf k; tp_key(t, &k, fp);
    uint64_t ser = t->serial;
    hl_unfair_lock(&g_ph_lk);
    if (!g_ph_loaded) ph_load_locked();
    if (!nvn_hm_get(&g_ph_rec_ser, &ser) && g_ph_nrun < POOL_HOT_MAX_ENTRIES) {
        if (g_ph_nrun == g_ph_runcap) {
            uint32_t nc = g_ph_runcap ? g_ph_runcap * 2 : 128;
            tp_kf *q = realloc(g_ph_run, nc * sizeof *q); if (q) { g_ph_run = q; g_ph_runcap = nc; }
        }
        if (g_ph_nrun < g_ph_runcap) {
            g_ph_run[g_ph_nrun++] = k;
            nvn_hm_put(&g_ph_rec_ser, &ser, (void *)1);
            g_ph_dirty = 1;
        }
    }
    os_unfair_lock_unlock(&g_ph_lk);
}
#define PB_LOW_KEEP (1024ull << 20)   // = nvn_pso_budget.inc PB_VA_RESERVE（那里引用这个）
static uint64_t pb_low_holes(void);
static int pb_low_room(uint64_t sz);   // nvn_pso_budget.inc：宿主低区空洞扣掉保留后放不放得下 sz（iOS 才扫得到，扫不到 = 不拦）
static _Atomic uint64_t g_ph_low_skip;   // 热贴图因低区空洞不够没预建的张数（#2306 接手）
static uint64_t ph_prewarm_limit(int id_, int rw) {
    if (id_ <= 0 || id_ >= g_ntreg || !g_treg[id_].ok || g_treg[id_].view) return 0;
    const treg_t *r = &g_treg[id_];
    hl_unfair_lock(&g_ph_lk);
    if (!g_ph_loaded) ph_load_locked();
    int on = g_ph_on && g_ph_keys.n && g_ph_spent < POOL_HOT_MAX_BYTES;
    os_unfair_lock_unlock(&g_ph_lk);
    if (!on) return 0;
    if (r->gone || !tex_storage_live(r) || tex_get(r->t.serial)) return 0;
    tp_kf mk; tp_key(&r->t, &mk, 0);
    hl_unfair_lock(&g_ph_lk);
    int meta_ok = g_ph_keys.n && nvn_hm_get(&g_ph_keys, &mk) != NULL;
    os_unfair_lock_unlock(&g_ph_lk);
    if (!meta_ok) return 0;
    uint64_t sz = pool_tex_size(&r->t);
    if (!rw && pool_unwritten_target(&r->t)) return 0;
    uint64_t avail = 0; int has = mem_avail(&avail);
    uint64_t flr = pool_avail_floor(mem_margin(), tex_reclaim_low());
    if (has && (avail <= flr || avail - flr < sz)) return 0;
    // 低区门槛（#2020 一族：iPhone / iPad 上宿主低区地址耗尽而崩，Metal 贴图存储同样从低区拿地址）：同管线地址额度 ⑤ 的口径，空洞扣掉 PB_VA_RESERVE 放不下这张就不预建，
    //   首用时照旧按需建（预建只是免掉首帧的哑贴图闪一下，不值得拿低区去换）
    if (!pb_low_room(sz)) { if (atomic_fetch_add(&g_ph_low_skip, 1) == 0) MLOG("[poolhot] host low region too small to prewarm a hot pool texture (%llu KB; holes %llu MB, %llu MB kept for others): left to its first use", (unsigned long long)(sz >> 10), (unsigned long long)(pb_low_holes() >> 20), (unsigned long long)(PB_LOW_KEEP >> 20)); return 0; }
    uint64_t cap = pool_dev_ws() / 2, gpu = s2a_gpu_alloc_bytes();
    if (gpu >= cap || gpu + sz > cap || g_ph_spent + sz > POOL_HOT_MAX_BYTES) return 0;
    uint64_t fp = ph_fp(&r->t); if (!fp) return 0;
    tp_kf k = mk; k.fp = fp;
    hl_unfair_lock(&g_ph_lk);
    uintptr_t left = (uintptr_t)nvn_hm_get(&g_ph_want, &k);
    if (left) {
        nvn_hm_put(&g_ph_want, &k, (void *)(left - 1));
        if (left == 1) nvn_hm_del(&g_ph_want, &k);
    }
    os_unfair_lock_unlock(&g_ph_lk);
    return left ? sz : 0;
}

// The read bitmap a table's shaders set (dm_pool_mark: bit = the table's own index, not the ID): a table based at 0 sets the global bitmap (first POOL_SEEN_WORDS words,
//   indexed by ID) directly; a table at another base (nvn_dpool_base: a game with several texture pools) has a slice of its own after it, folded into the global one by
//   base + index at each submission (pool_seen_fold). With one shared bitmap such a table's bits named the wrong IDs and the IDs it read were never made for the read —
//   a table walk that made small textures up front hid it, and it walks none now (#2269)
static uint64_t pool_seen_gpu(int base, int ti) {
    if (!g_seen_buf) { g_seen_buf = [g_dev newBufferWithLength:2 * DMSH_POOL_EXACT_OFF options:MTLResourceStorageModeShared]; g_seen_ptr = (uint32_t *)g_seen_buf.contents; res_add(g_seen_buf); }   // the read bitmaps, then as many "read at its own size" bitmaps (dm_pool_mark_x)
    if (!base) return g_seen_buf.gpuAddress;
    memset(g_seen_ptr + (size_t)(1 + ti) * POOL_SEEN_WORDS, 0, POOL_SEEN_WORDS * 4);   // a new table in this slot: nothing it read yet
    memset(g_seen_ptr + DMSH_POOL_EXACT_OFF / 4 + (size_t)(1 + ti) * POOL_SEEN_WORDS, 0, POOL_SEEN_WORDS * 4);
    return g_seen_buf.gpuAddress + (uint64_t)(1 + ti) * POOL_SEEN_WORDS * 4;
}
_Static_assert(DMSH_POOL_EXACT_OFF == (1 + POOL_TABS) * POOL_SEEN_WORDS * 4, "nvn_refl.h DMSH_POOL_EXACT_OFF (= Dsh.cs POOL_EXACT_OFF) is where the read bitmaps end");
// Read at its own size (a .read, a size query, a write: Dsh.cs dm_pool_mark_x) through any table: no tail-mip stand-in for it (tex_idle_reclaim). These bits are never cleared
static int pool_exact(int id_) {
    if (!g_seen_ptr || id_ < 0 || id_ >= (int)(POOL_SEEN_WORDS * 32)) return 0;
    const uint32_t *x = g_seen_ptr + DMSH_POOL_EXACT_OFF / 4;
    if (atomic_load_explicit((_Atomic uint32_t *)&x[(unsigned)id_ >> 5], memory_order_relaxed) >> (id_ & 31) & 1) return 1;
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (!t->used || t->samp || !t->base || id_ < t->base || (uint32_t)(id_ - t->base) >= POOL_SEEN_WORDS * 32) continue;
        uint32_t l = (uint32_t)(id_ - t->base); if (atomic_load_explicit((_Atomic uint32_t *)&x[(size_t)(1 + k) * POOL_SEEN_WORDS + (l >> 5)], memory_order_relaxed) >> (l & 31) & 1) return 1; }
    return 0;
}
// The IDs a word of the read bitmap names were read now (rd_ns); an ID whose entries hold a stand-in was read through it: a miss (made again as a new read, pool_seen_word)
static void pool_read_stamp(unsigned i, uint32_t v, uint64_t now) {
    for (; v; v &= v - 1) {
        int id_ = (int)i * 32 + __builtin_ctz(v); if (id_ >= g_ntreg) break;
        treg_t *r = &g_treg[id_]; r->rd_ns = now;
        if (r->px == 1) { r->px = 2; g_px_live--; nvn_reclaim_miss(&g_rcs, id_); }
    }
}
static void pool_seen_fold(void) {   // the slices of tables at a non-zero base into the global bitmap, by ID (base + index)
    uint32_t *g = g_seen_ptr;
    for (int k = 0; k < g_ptab_max; k++) {
        const pool_tab *t = &g_ptab[k]; if (!t->used || t->samp || !t->base) continue;
        const uint32_t *sl = g + (size_t)(1 + k) * POOL_SEEN_WORDS; unsigned words = MIN(t->n / 32 + 1, (unsigned)POOL_SEEN_WORDS);
        for (unsigned j = 0; j < words; j++) for (uint32_t v = atomic_load((_Atomic uint32_t *)&sl[j]) ? atomic_exchange((_Atomic uint32_t *)&sl[j], 0) : 0; v; v &= v - 1) {   // taken: a shader's next read sets it again
            uint32_t id_ = (uint32_t)t->base + j * 32 + (uint32_t)__builtin_ctz(v); if (id_ >= POOL_SEEN_WORDS * 32) break;
            atomic_fetch_or((_Atomic uint32_t *)&g[id_ >> 5], 1u << (id_ & 31)); }
    }
}
// ----- Pins: allocation → the entries naming it (entry code: table << 20 | index), and the pinned allocations res_remove was asked to retire. Under g_pin_mu, which res_remove takes
//   inside g_res_mu: nothing here calls res_add / res_remove / defer_* with it held
typedef struct { uint32_t n, cap; uint32_t e[]; } pin_list;
static pthread_mutex_t g_pin_mu = PTHREAD_MUTEX_INITIALIZER;
static nvn_hmap g_pin = {.klen = 8}, g_pin_ret = {.klen = 8};
// Unpinned but maybe still read: allocation → g_fence + 1 when the last entry naming it went (pin_del), whether or not a retire request came already. A draw encoded before the entry
//   changed may still read it, so it must stay resident until that submission completes. The retire request can come late: the completion handler drains the deferred queue on
//   its own thread (defer_drain), takes the object out of the queue, and only then calls res_remove; if the submit thread replaced the entry in between, res_remove saw no pin
//   and took the texture out of the residency set while the open submission still named it (11-14: t_nvn_pool_tex ⑩ red about 1 in 30 runs under load). pool_pin_retire
//   defers such a request behind that fence. Pruned of completed fences as it grows (unpin_prune)
static nvn_hmap g_unpin = {.klen = 8}; static uint32_t g_unpin_next = 1024;
static _Atomic uint64_t g_unpin_late;   // retire requests deferred this way (pool tables stat line: without the fix each was a texture leaving the residency set too early)
static uint64_t pin_done(void) { return __atomic_load_n(&g_done, __ATOMIC_ACQUIRE); }   // g_done without g_mu (g_res_mu / g_pin_mu are held here): a stale value only keeps an entry longer
static void unpin_prune(void) {   // g_pin_mu held
    uint64_t done = pin_done();
    for (uint32_t i = 0; i < g_unpin.cap;) {
        if (nvn_hm_val_at(&g_unpin, i) && (uint64_t)(uintptr_t)nvn_hm_val_at(&g_unpin, i) <= done) { void *k; memcpy(&k, nvn_hm_key_at_c(&g_unpin, i), 8); nvn_hm_del(&g_unpin, &k); continue; }   // the backward shift may bring another entry to i
        i++;
    }
    g_unpin_next = g_unpin.n * 2 + 1024;
}
static void **g_pin_new; static uint32_t g_pin_nnew, g_pin_cnew; static _Atomic uint32_t g_pin_has_new;   // retired while pinned since the last pool_gpu
static int pool_pin_keys(void *o, void *k[4]) {   // the allocations a table entry naming o keeps (always the same for the same object: a view's parent and buffer never change)
    int n = 0; k[n++] = o;
    id x = (__bridge id)o;
    if (![x conformsToProtocol:@protocol(MTLTexture)]) return n;
    id<MTLTexture> t = (id<MTLTexture>)x; while (t.parentTexture) t = t.parentTexture;
    if ((__bridge void *)t != o) k[n++] = (__bridge void *)t;
    if (t.buffer) k[n++] = (__bridge void *)t.buffer;
    id root = objc_getAssociatedObject(x, &g_atomic_root_key); if (root) k[n++] = (__bridge void *)root;
    return n;
}
static int tex_pinned(void *o) { if (!atomic_load_explicit(&g_ptab_any, memory_order_relaxed)) return 0; hl_mutex_lock(&g_pin_mu); int p = g_pin.n && nvn_hm_get(&g_pin, &o) != NULL; pthread_mutex_unlock(&g_pin_mu); return p; }   // a pool table names it (tex_idle_reclaim)
static void pin_add(void *k, uint32_t code) {
    hl_mutex_lock(&g_pin_mu);
    pin_list *l = nvn_hm_get(&g_pin, &k);
    if (!l || l->n == l->cap) { uint32_t c = l ? l->cap * 2 : 4; pin_list *g = realloc(l, sizeof *g + c * sizeof g->e[0]); if (!g) MDIE("pool pins: out of memory"); if (!l) g->n = 0; g->cap = c; l = g; nvn_hm_put(&g_pin, &k, l); }
    l->e[l->n++] = code;
    if (g_unpin.n) nvn_hm_del(&g_unpin, &k);   // named again: the pins cover it
    pthread_mutex_unlock(&g_pin_mu);
}
static int pin_del(void *k, uint32_t code) {   // 1: no entry names k any more and res_remove was asked to retire it while pinned (the caller retires it now)
    int ret = 0;
    hl_mutex_lock(&g_pin_mu);
    pin_list *l = nvn_hm_get(&g_pin, &k);
    if (l) { for (uint32_t j = 0; j < l->n; j++) if (l->e[j] == code) { l->e[j] = l->e[--l->n]; break; }
        if (!l->n) { nvn_hm_del(&g_pin, &k); free(l); ret = nvn_hm_del(&g_pin_ret, &k) != NULL;
            nvn_hm_put(&g_unpin, &k, (void *)(uintptr_t)(g_fence + 1)); if (g_unpin.n >= g_unpin_next) unpin_prune(); } }   // submit thread: g_fence + 1 = the open submission. Also when ret: a second retire request may still be on its way (the pool's finalize and the serial's delete each queue one)
    pthread_mutex_unlock(&g_pin_mu);
    return ret;
}
static int pool_pin_retire(void *r) {   // res_remove (g_res_mu held): 1 = pinned, stays resident
    if (!atomic_load_explicit(&g_ptab_any, memory_order_relaxed)) return 0;
    hl_mutex_lock(&g_pin_mu);
    int pinned = g_pin.n && nvn_hm_get(&g_pin, &r) != NULL, late = 0;
    if (!pinned && g_unpin.n) { void *v = nvn_hm_get(&g_unpin, &r); late = v && (uint64_t)(uintptr_t)v > pin_done(); }   // unpinned this submission: retire behind it (g_unpin).
    //   Look up, not take: a texture often gets two retire requests (the pool's finalize and the serial's delete) and both may arrive late; the entry goes with unpin_prune / pin_add
    if (pinned && !nvn_hm_get(&g_pin_ret, &r)) {
        nvn_hm_put(&g_pin_ret, &r, (void *)1);
        if (g_pin_nnew == g_pin_cnew) { uint32_t c = g_pin_cnew ? g_pin_cnew * 2 : 64; void **g = realloc(g_pin_new, c * sizeof *g); if (!g) MDIE("pool pins: out of memory"); g_pin_new = g; g_pin_cnew = c; }
        g_pin_new[g_pin_nnew++] = r;
        atomic_store_explicit(&g_pin_has_new, 1, memory_order_release);
    }
    pthread_mutex_unlock(&g_pin_mu);
    if (late) { defer_obj_release((__bridge id)r); atomic_fetch_add_explicit(&g_unpin_late, 1, memory_order_relaxed); }   // g_res_mu held: defer_obj_release only takes g_deferred_mu, which nothing holds while taking another lock
    return pinned || late;
}
// Recycled COW buffers from pool_ent_put (caller holds g_rmu): buffers whose bound_fence has passed are already in the residency set,
// so reusing them avoids per-COW MTLBuffer allocation and res_commit() on the submit thread.
enum { PCOW_SLOTS = 128 };
static struct { __strong id<MTLBuffer> buf; uint64_t fence; } g_pcow[PCOW_SLOTS];
// Entry i of table ti names o (NULL: the dummy)
static void pool_ent_put(int ti, uint32_t i, void *o, uint64_t rid) {
    pool_tab *t = &g_ptab[ti]; void *old = t->obj[i];
    uint64_t val = o ? rid : t->dummy;
    uint64_t *slot = t->slots;
    if (slot[i] != val && old != NULL && t->bound_fence > pin_done()) {
        // GPU is still in-flight reading t->buf: copy-on-write a fresh buffer so in-flight draws keep their intact snapshot (#674)
        uint64_t done = pin_done();
        NSUInteger len = t->buf.length;
        id<MTLBuffer> b = nil; int reuse = -1;
        for (int k = 0; k < PCOW_SLOTS; k++) if (g_pcow[k].buf && g_pcow[k].buf.length == len && g_pcow[k].fence <= done) { reuse = k; b = g_pcow[k].buf; break; }
        if (!b) {
            b = [g_dev newBufferWithLength:len options:MTLResourceStorageModeShared];
            if (b) res_add(b);
        }
        if (b) {
            uint64_t *ns = (uint64_t *)((uint8_t *)b.contents + DMSH_POOL_HEAD);
            memcpy((uint8_t *)ns - DMSH_POOL_HEAD, (const uint8_t *)slot - DMSH_POOL_HEAD, DMSH_POOL_HEAD + 8 * ((size_t)t->n + 1));
            id<MTLBuffer> prev = t->buf; uint64_t pf = t->bound_fence;
            t->buf = b; t->slots = ns; t->gpu = b.gpuAddress; t->bound_fence = 0; g_psnap_gen++;
            if (reuse >= 0) {
                g_pcow[reuse].buf = prev; g_pcow[reuse].fence = pf;
            } else {
                int dst = 0;
                for (int k = 0; k < PCOW_SLOTS; k++) { if (!g_pcow[k].buf) { dst = k; break; } if (g_pcow[k].fence < g_pcow[dst].fence) dst = k; }
                if (g_pcow[dst].buf) defer_obj_release(g_pcow[dst].buf);
                g_pcow[dst].buf = prev; g_pcow[dst].fence = pf;
            }
            slot = t->slots;
        }
    }
    slot[i] = val;
    if (old == o) return;
    uint32_t code = (uint32_t)ti << 20 | i; void *k[4]; int nk;
    if (o) { CFRetain(o); nk = pool_pin_keys(o, k); for (int j = 0; j < nk; j++) pin_add(k[j], code); }
    t->obj[i] = o;
    if (old) { nk = pool_pin_keys(old, k); for (int j = 0; j < nk; j++) if (pin_del(k[j], code)) defer_obj_release((__bridge id)k[j]);
        defer_obj_unref((__bridge id)old); CFRelease(old); }
}
// ----- What an ID names
static int pool_covers(const pool_tab *t, int id_) { return t->used && id_ >= t->base && (uint32_t)(id_ - t->base) < t->n; }
static int pool_rw_covers(int id_) { for (int k = 0; k < g_ptab_max; k++) if (g_ptab[k].rw && !g_ptab[k].samp && pool_covers(&g_ptab[k], id_)) return 1; return 0; }   // an image table names id_
static void pool_evict_id(int id_) {   // every table entry for texture ID id_ to the dummy (g_rmu held, submit thread): a pool-held texture reclaim let go (alias_dead_views)
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (t->used && !t->samp && pool_covers(t, id_)) pool_ent_put(k, (uint32_t)(id_ - t->base), NULL, 0); }
}
// A stand-in the entries name now (pool_proxy_id): it leaves the residency set when the last entry naming it goes (pin_del returns 1: its retire is noted as asked for already).
//   Not through res_remove while pinned (pool_pin_retire): that queues its entries to be looked up again, which made the texture it stands in for again at once. Named by none: behind this submission
static void pool_px_handoff(id<MTLTexture> px) {
    void *k = (__bridge void *)px;
    hl_mutex_lock(&g_pin_mu); int pinned = g_pin.n && nvn_hm_get(&g_pin, &k) != NULL; if (pinned) nvn_hm_put(&g_pin_ret, &k, (void *)1); pthread_mutex_unlock(&g_pin_mu);
    if (!pinned) defer_obj_release(px);
}
// The entries for texture ID id_ that name view ov to its stand-in's view pv, the others to the dummy (g_rmu held, submit thread; alias_dead_views). 0: no entry named ov
static int pool_proxy_id(int id_, void *ov, void *pv) {
    int hit = 0; uint64_t rid = ((__bridge id<MTLTexture>)pv).gpuResourceID._impl;
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (!t->used || t->samp || !pool_covers(t, id_)) continue;
        uint32_t i = (uint32_t)(id_ - t->base); int me = t->obj[i] == ov && !t->rw; pool_ent_put(k, i, me ? pv : NULL, me ? rid : 0); hit |= me; }
    if (hit) { g_treg[id_].px = 1; g_px_live++; }
    return hit;
}
// The texture ID id_ names, made if the budget allows (limit: the largest texture made up front; a texture a shader read is made up to POOL_REQ_BYTES a frame). NULL: the dummy;
//   *left: registered and left out by the budget (pool_left_scan makes it later). write: for an image table, which writes it: a render target no pass has written yet is made too
//   (as an image slot makes it), else a target only shaders write through a pool stays the dummy for good
static void *pool_tex_obj(int id_, uint64_t limit, int *left, uint64_t *rid, int write) {
    *left = 0;
    if (id_ <= 0 || id_ >= g_ntreg || !g_treg[id_].ok) return NULL;
    treg_t *r = &g_treg[id_];
    if (!r->view && !tex_storage_live(r)) { pool_miss_set(id_, PM_STORAGE); return NULL; }
    if (!r->view && !write && pool_unwritten_target(&r->t)) { r->was_seen = 0; r->hot_f = 0; *left = 2; pool_miss_set(id_, PM_UNWRITTEN); return NULL; }   // a target: the dummy until a pass writes it (tracked in g_punwritten so the next pool_gpu after the pass populates it immediately, #674)
    int made = r->view || tex_get(r->t.serial);
    int seen = pool_seen(id_), hot_rereg = !seen && r->was_seen;
    if (!made && pool_tex_size(&r->t) > limit && !((seen || hot_rereg) && g_walk_req < POOL_REQ_BYTES)) { *left = 1; pool_miss_set(id_, PM_LEFT); return NULL; }
    if (hot_rereg) { r->was_seen = 0; r->hot_f = (uint32_t)atomic_load(&g_cur_frame) + 1; }
    void *tv = NULL; g_pool_look++; uint64_t tr = tex_fast_rid(id_, &tv); g_pool_look--;
    if (!made && tv) { g_walk_spent += pool_tex_size(&r->t); if (seen || hot_rereg) g_walk_req += pool_tex_size(&r->t); }
    if (!tv || !tr) { pool_miss_set(id_, PM_FAILED); return NULL; }
    pool_miss_set(id_, PM_MADE);
    r->tt1 = (uint8_t)((__bridge id<MTLTexture>)tv).textureType + 1;
    *rid = tr; return tv;
}
static void *pool_samp_obj(int id_, uint64_t *rid) {
    if (id_ <= 0 || id_ >= g_nsreg || !g_sreg_ok[id_]) return NULL;
    void *s = samp_fast(id_); if (!s) return NULL;
    *rid = ((__bridge id<MTLSamplerState>)s).gpuResourceID._impl; return s;
}
// What entry id_ of texture table t names, given the texture o the ID holds (pool_tex_obj; NULL: the dummy). A table of another texture type: the dummy (as Ryujinx leaves a target of other
//   dimensions unbound). A texture buffer below Metal's linear-texture alignment: the dummy, counted, first case red: the slot path reads it through an aligned copy made before each draw
//   (tba_copy) or a lead the shader adds (tbl_view), and neither fits a table that outlives the draw; the in-place view would read from the offset rounded down. An image table
//   (rw): a texture without the shader-write usage is upgraded before the next pass (img_wr_note; the upgrade bumps g_ser_gen, and pool_seen_scan looks the IDs shaders touched up again),
//   the dummy until then, as for an image slot; another numeric class than the shader declares, the class view (img_fit). Caller holds g_rmu
// Aligned pool-backed copies for unaligned TARGET_BUFFER entries in read-only tex_pool tables (g_ptba):
//   unlike slot-bound unaligned tbufs (tba_copy in the frame arena), pool tables outlive a draw / submission,
//   so each active unaligned pool-table tbuf keeps an aligned buffer-texture copy refreshed whenever GPU or CPU writes change its storage.
typedef struct {
    int tid;
    uint64_t ser, addr, src_off, len, wr_epoch, pend_gen, sub_serial, fence, hash;
    uint64_t stamp;      // dirty-page generation taken (after protecting the span) before the bytes were last read: a CPU write after it shows in nvn_dirty_since_span
    const void *span;    // the tracked range holding [addr, addr + len) (nvn_dirty_span); NULL = untracked, every check hashes the bytes
    __unsafe_unretained id<MTLBuffer> src;
    const void *pool;
    MTLPixelFormat pf;
    uint32_t width, n, row;
    __strong id<MTLBuffer> buf;
    __strong id<MTLTexture> tex;
    uint8_t needs_gpu, hash_ok;
} ptba_e;
static ptba_e *g_ptba; static int g_nptba, g_cptba;
static uint64_t g_pool_tb_unaligned, g_pool_tb_aligned, g_pool_tb_syncs, g_pool_tb_hashes;   // hashes: CPU-side rechecks that read the bytes (t_nvn_tbuf_cache)
static void ptba_retire_at(int i) {   // caller holds g_rmu
    ptba_e *e = &g_ptba[i];
    if (e->tex) { defer_obj_release(e->tex); e->tex = nil; }
    if (e->buf) { defer_obj_release(e->buf); e->buf = nil; }
    int last = --g_nptba;
    if (i != last) {
        g_ptba[i] = g_ptba[last];
        g_ptba[last].tex = nil;
        g_ptba[last].buf = nil;
    }
}
static void ptba_drop_tid(int tid) {   // caller holds g_rmu
    for (int i = 0; i < g_nptba; ) { if (g_ptba[i].tid == tid) ptba_retire_at(i); else i++; }
}
static void ptba_drop_pool(const void *pool) {   // caller holds g_rmu
    if (!pool) return;
    for (int i = 0; i < g_nptba; ) { if (g_ptba[i].pool == pool) ptba_retire_at(i); else i++; }
}
static void ptba_drop_range(uintptr_t lo, uintptr_t hi) {   // 登记 / 删池时调：调用方可能已持 g_rmu（encode_args_ 里地址兜底登记池），已持就不再拿
    if (hi <= lo) return;
    int held = t_rmu_held;
    if (!held) rmu_lock();
    for (int i = 0; i < g_nptba; ) {
        if (g_ptba[i].addr >= (uint64_t)lo && g_ptba[i].addr < (uint64_t)hi) ptba_retire_at(i);
        else i++;
    }
    if (!held) rmu_unlock();
}
static void ptba_rebind_serial(int tid, uint64_t ser) {   // caller holds g_rmu
    for (int i = 0; i < g_nptba; i++) if (g_ptba[i].tid == tid) g_ptba[i].ser = ser;
}
static void ptba_session_reset(void) {
    for (int i = 0; i < g_nptba; i++) {
        if (g_ptba[i].tex) { res_remove(g_ptba[i].tex); g_ptba[i].tex = nil; }
        if (g_ptba[i].buf) { res_remove(g_ptba[i].buf); g_ptba[i].buf = nil; }
    }
    free(g_ptba); g_ptba = NULL; g_nptba = g_cptba = 0;
}
static int ptba_alloc_copy(uint32_t n, uint32_t row, MTLPixelFormat pf, id<MTLBuffer> *out_b, id<MTLTexture> *out_t) {
    size_t blen = ((size_t)row + 255) & ~(size_t)255; if (!blen) blen = 256;
    id<MTLBuffer> ab = [g_dev newBufferWithLength:blen options:MTLResourceStorageModeShared];
    if (!ab) return 0;
    res_add(ab);
    MTLTextureDescriptor *d = [MTLTextureDescriptor textureBufferDescriptorWithPixelFormat:pf width:n resourceOptions:ab.resourceOptions usage:MTLTextureUsageShaderRead];
    id<MTLTexture> av = [ab newTextureWithDescriptor:d offset:0 bytesPerRow:row];
    if (!av) { defer_obj_release(ab); return 0; }
    res_add(av);
    *out_b = ab; *out_t = av;
    return 1;
}
static id<MTLTexture> ptba_get_or_make(int id_, id<MTLTexture> x, NSUInteger sourceOff) {   // caller holds g_rmu
    const tex_t *tt = (id_ > 0 && id_ < g_ntreg && g_treg[id_].ok) ? &g_treg[id_].t : NULL;
    if (!tt || !x.buffer) return nil;
    int bw = 0, bh = 0, bpb = nvn_fmt_bpb(tt->d.format, &bw, &bh);
    NSUInteger al = tbuf_alignment((uint32_t)x.pixelFormat);
    uint64_t avail = x.buffer.length > sourceOff ? x.buffer.length - sourceOff : 0;
    uint64_t want = (uint64_t)x.width * (uint64_t)bpb;
    size_t len = (size_t)(want < avail ? want : avail);
    uint32_t n = bpb > 0 ? (uint32_t)(len / (size_t)bpb) : 0;
    if (!n || !bpb || len > (64u << 20)) return nil;
    for (int i = 0; i < g_nptba; i++) {
        ptba_e *e = &g_ptba[i];
        if (e->tid == id_ && e->ser == tt->serial && e->src == x.buffer && e->src_off == sourceOff && e->pf == x.pixelFormat && e->width == (uint32_t)x.width && e->len == len)
            return e->tex;
    }
    ptba_drop_tid(id_);
    uint32_t row = (uint32_t)(((size_t)n * (size_t)bpb + al - 1) / al * al);
    id<MTLBuffer> ab = nil; id<MTLTexture> av = nil;
    if (!ptba_alloc_copy(n, row, x.pixelFormat, &ab, &av)) return nil;
    uint64_t addr = tt->mem ? (uint64_t)(uintptr_t)tt->mem : 0;
    int gpend = addr && (pend_hits(addr, len) || gw_live(addr, addr + len) || sbw_hits(addr, addr + len));
    const void *span = addr ? nvn_dirty_span((const void *)(uintptr_t)addr, len) : NULL; uint64_t stamp = 0;
    if (span) { nvn_dirty_protect((const void *)(uintptr_t)addr, len); stamp = nvn_dirty_now(); }   // protect, stamp, then read (as pkg_upload_): a write after the stamp shows at the next check
    if (x.buffer.contents) memcpy(ab.contents, (const uint8_t *)x.buffer.contents + sourceOff, len);
    int gpu_done_now = 0;
    if (gpend && g_cb && !g_enc && on_sub_thread()) {
        enc_b_copy_buffer(blit(), x.buffer, sourceOff, ab, 0, len);
        enc_b_end(g_blit); g_blit = nil;
        gpu_done_now = 1;
        g_pool_tb_syncs++;
    }
    if (g_nptba == g_cptba) {
        int c = g_cptba ? g_cptba * 2 : 32;
        ptba_e *g = calloc((size_t)c, sizeof *g);
        if (!g) { defer_obj_release(av); defer_obj_release(ab); return nil; }
        for (int i = 0; i < g_nptba; i++) {
            g[i] = g_ptba[i];
            g_ptba[i].tex = nil;
            g_ptba[i].buf = nil;
        }
        free(g_ptba);
        g_ptba = g; g_cptba = c;
    }
    ptba_e *ne = &g_ptba[g_nptba++];
    memset(ne, 0, sizeof *ne);
    ne->tid = id_; ne->ser = tt->serial; ne->addr = addr; ne->src_off = sourceOff; ne->len = len;
    ne->wr_epoch = g_wr_epoch; ne->pend_gen = g_pend_gen; ne->sub_serial = g_sub_serial; ne->fence = g_fence + 1;
    ne->src = x.buffer; ne->pool = tt->pool; ne->pf = x.pixelFormat; ne->width = (uint32_t)x.width; ne->n = n; ne->row = row;
    ne->buf = ab; ne->tex = av; ne->span = span; ne->stamp = stamp;
    ne->needs_gpu = (uint8_t)(gpend && !gpu_done_now);
    ne->hash_ok = (uint8_t)(!gpend && x.buffer.contents != NULL);
    ne->hash = ne->hash_ok ? span_hash((const uint8_t *)x.buffer.contents + sourceOff, len) : 0;
    if (!g_pool_tb_aligned++) MLOG("texture buffer at an unaligned pool offset (%lu, alignment %lu, texture ID %d): bound through an aligned copy in a pool table (%zu bytes; first case)",
                                     (unsigned long)sourceOff, (unsigned long)al, id_, len);
    return av;
}
static int pool_tex_update(int id_, uint64_t limit);
static uint64_t pool_gpu(int samp, int dtt, int dpf, int rw, int base, __unsafe_unretained id<MTLBuffer> *out);
static int ptba_prepare(NvShader *const sh[5]) {   // caller saw PREP_POOL_TBUF
    rmu_lock();
    for (int k = 0; k < 5; k++) {
        NvShader *s = sh[k]; if (!s || !(s->prep & PREP_POOL_TBUF)) continue;
        for (int i = 0; i < s->rf.nb; i++) {
            const nvn_rbind *b = &s->rf.b[i];
            if (b->kind == NVN_RB_TEXP && !b->rw && (MTLTextureType)b->dtt == MTLTextureTypeTextureBuffer) {
                __unsafe_unretained id<MTLBuffer> pb = nil;
                (void)pool_gpu(0, b->dtt, b->dpf, 0, S.tex_base, &pb);
            }
        }
    }
    // GPU copies to encode once the lock is released: grows as needed (a fixed table left entries past its end swapped to an unfilled copy with needs_gpu cleared)
    typedef struct { __unsafe_unretained id<MTLBuffer> src, dst; size_t src_off, len; } ptba_job;
    static ptba_job *jobs; static int jcap;   // submit thread only
    int njobs = 0;
    for (int i = 0; i < g_nptba; ) {
        ptba_e *e = &g_ptba[i];
        if (e->tid <= 0 || e->tid >= g_ntreg || !g_treg[e->tid].ok || g_treg[e->tid].t.serial != e->ser || g_treg[e->tid].gone) { ptba_retire_at(i); continue; }
        int gpu_dirty = e->needs_gpu || ((e->wr_epoch != g_wr_epoch || e->pend_gen != g_pend_gen) && e->addr && (pend_hits(e->addr, e->len) || gw_live(e->addr, e->addr + e->len) || sbw_hits(e->addr, e->addr + e->len)));
        uint64_t new_h = 0, st = 0;
        int cpu_dirty = 0;
        // CPU writes: hash the bytes only when the dirty-page tracking says the span was written since the last read (or it is untracked); a check per submission otherwise
        if (!gpu_dirty && e->sub_serial != g_sub_serial && e->src.contents &&
            (!e->span || nvn_dirty_since_span(e->span, (const void *)(uintptr_t)e->addr, e->len, e->stamp))) {
            if (e->span) { nvn_dirty_protect((const void *)(uintptr_t)e->addr, e->len); st = nvn_dirty_now(); }   // protect, stamp, then read
            new_h = span_hash((const uint8_t *)e->src.contents + e->src_off, e->len); g_pool_tb_hashes++;
            if (!e->hash_ok || new_h != e->hash) cpu_dirty = 1; else e->stamp = st;
        }
        if (gpu_dirty && njobs == jcap) {   // room for this entry's copy first: without it the entry keeps its current copy and needs_gpu, and syncs next time
            int c = jcap ? 2 * jcap : 32; ptba_job *q = realloc(jobs, (size_t)c * sizeof *q);
            if (q) { jobs = q; jcap = c; } else { e->needs_gpu = 1; i++; continue; }
        }
        if (gpu_dirty || cpu_dirty) {
            id<MTLBuffer> nb = nil; id<MTLTexture> nt = nil;
            if (ptba_alloc_copy(e->n, e->row, e->pf, &nb, &nt)) {
                defer_obj_release(e->tex); defer_obj_release(e->buf);
                e->tex = nt; e->buf = nb; e->fence = g_fence + 1;
                e->wr_epoch = g_wr_epoch; e->pend_gen = g_pend_gen; e->sub_serial = g_sub_serial;
                if (gpu_dirty) {
                    e->needs_gpu = 0; e->hash_ok = 0;
                    if (e->span) { nvn_dirty_protect((const void *)(uintptr_t)e->addr, e->len); e->stamp = nvn_dirty_now(); }   // a CPU write after the GPU copy is taken shows next time
                    jobs[njobs].src = e->src; jobs[njobs].src_off = e->src_off; jobs[njobs].dst = nb; jobs[njobs].len = e->len; njobs++;
                } else {
                    memcpy(nb.contents, (const uint8_t *)e->src.contents + e->src_off, e->len);
                    e->hash = new_h; e->hash_ok = 1; e->stamp = st;
                }
                g_pool_tb_syncs++;
                pool_tex_update(e->tid, 0);
            }
        } else e->sub_serial = g_sub_serial;
        i++;
    }
    rmu_unlock();
    if (!njobs) return 0;
    if (g_enc) rp_end();
    id ce = blit();
    for (int k = 0; k < njobs; k++) enc_b_copy_buffer(ce, jobs[k].src, jobs[k].src_off, jobs[k].dst, 0, jobs[k].len);
    return 1;
}
static void *pool_fit(const pool_tab *t, int id_, void *o, uint64_t *rid) {
    if (!o) return NULL;
    __unsafe_unretained id<MTLTexture> x = (__bridge id<MTLTexture>)o;
    if ((int)x.textureType != t->dtt) return NULL;
    NSUInteger sourceOff = x.textureType == MTLTextureTypeTextureBuffer ? tbuf_origin(x) : 0;
    if (sourceOff && sourceOff % tbuf_alignment((uint32_t)x.pixelFormat)) {
        if (!t->rw) {
            id<MTLTexture> av = ptba_get_or_make(id_, x, sourceOff);
            if (av) {
                if (t->dpf == NVN_DPF_FLOAT && pf_int32_to_float(av.pixelFormat) != MTLPixelFormatInvalid) {
                    uint64_t r2 = 0; id<MTLTexture> fv = tex_float_fit(id_, av, &r2);
                    if (fv) { *rid = r2; return (__bridge void *)fv; }
                }
                *rid = av.gpuResourceID._impl;
                return (__bridge void *)av;
            }
        }
        if (!g_pool_tb_unaligned++) MLOG("【红】 texture buffer at an unaligned pool offset (%lu, alignment %lu, texture ID %d) named in a pool table: the dummy (first case)",
                                         (unsigned long)sourceOff, (unsigned long)tbuf_alignment((uint32_t)x.pixelFormat), id_);
        return NULL; }
    if (!t->rw) {
        if (t->dpf == NVN_DPF_FLOAT && pf_int32_to_float(x.pixelFormat) != MTLPixelFormatInvalid) { uint64_t r2 = 0; id<MTLTexture> v = tex_float_fit(id_, x, &r2); if (v) { *rid = r2; return (__bridge void *)v; } }
        return o;
    }
    if (!(x.usage & MTLTextureUsageShaderWrite)) {
        if (!mtl_fmt_depth(x.pixelFormat) && id_ > 0 && id_ < g_ntreg && g_treg[id_].ok && !fmt_compressed(g_treg[id_].t.d.format)) img_wr_note(id_);
        return NULL; }
    if ((t->dpf != NVN_DPF_FLOAT && mtl_pf_dpf(x.pixelFormat) != t->dpf) || (t->dpf == NVN_DPF_FLOAT && pf_int32_to_float(x.pixelFormat) != MTLPixelFormatInvalid)) {
        uint64_t r2 = 0; id<MTLTexture> v = img_fit(id_, x, t->dpf, &r2);
        if (v) { *rid = r2; return (__bridge void *)v; }
        if (t->dpf != NVN_DPF_FLOAT) return NULL;
    }
    return o;
}
static void wd_flat_written(uint64_t ser);   // widen_glue.inc
// An image table bound in this submission: every texture it names may be written (which IDs the shader writes only the GPU knows), so each is noted as an image slot's texture is
//   (its pool GPU-written for tex_cpu_content, its guest bytes stale for a partial CPU update, the widen measurement void), once a submission and table. Caller holds g_rmu
static void pool_mark_writes(pool_tab *t) {
    if (!t->rw || t->wsub == g_sub_serial + 1) return;
    t->wsub = g_sub_serial + 1;
    for (uint32_t i = 0; i < t->n; i++) { int tid = t->base + (int)i; if (!t->obj[i] || tid <= 0 || tid >= g_ntreg || !g_treg[tid].ok) continue;
        nvn_be_pool_gpu_written(g_treg[tid].t.pool); gpw_mark_view(&g_treg[tid].t, &g_treg[tid].v, g_treg[tid].has_v, 1); wd_flat_written(g_treg[tid].t.serial); }
}
// Looks texture ID id_ up again for every table it lies in. Returns 1 if it was left out by the budget
static int pool_tex_update(int id_, uint64_t limit) {
    int any = 0, want = 0; uint8_t tt1 = id_ > 0 && id_ < g_ntreg && g_treg[id_].ok ? g_treg[id_].tt1 : 0;
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (!t->samp && pool_covers(t, id_)) { any = 1; want |= !tt1 || tt1 - 1 == t->dtt; } }
    if (!any) return 0;
    int left = 0; uint64_t rid = 0, ridw = 0; void *o = want ? pool_tex_obj(id_, limit, &left, &rid, 0) : NULL, *ow = o; int gotw = o != NULL;   // an ID of a type no table holds: nothing to look up or make
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (t->samp || !pool_covers(t, id_)) continue;
        if (t->rw && !gotw) { int lw = 0; ow = want ? pool_tex_obj(id_, limit, &lw, &ridw, 1) : NULL; gotw = 1; }
        uint64_t r = t->rw ? (ow == o ? rid : ridw) : rid; void *f = pool_fit(t, id_, t->rw ? ow : o, &r); pool_ent_put(k, (uint32_t)(id_ - t->base), f, r); }
    return left;
}
static void pool_samp_update(int id_) {
    uint64_t rid = 0; void *o = NULL; int got = 0;
    for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (!t->samp || !pool_covers(t, id_)) continue;
        if (!got) { o = pool_samp_obj(id_, &rid); got = 1; } pool_ent_put(k, (uint32_t)(id_ - t->base), o, rid); }
}
// ----- What changed. Dirty IDs: registration paths mark them (under g_rmu) while a table exists; each is looked up again once at the next pool_gpu
typedef struct { uint32_t *bits, *list; uint32_t n, cap, nbits; } pool_dset;
static pool_dset g_pdirty[2], g_pleft, g_punwritten;   // [0] texture IDs, [1] sampler IDs; g_pleft: budget left out; g_punwritten: skipped by pool_unwritten_target until a pass writes them (#674)
static void pu_watch(int id_);   // 进「等着被画」名单并挂事件下标（见 pool_unwritten_scan 前）
static void pu_settle(int id_, int lr);   // 池条目重判之后：还在等着被画（lr == 2）就挂名单，否则（建了 / 被预算挡下 / 视图）从名单拿掉
static void pool_dset_add(pool_dset *d, int id_) {
    if (id_ < 0 || id_ >= (1 << 20)) return;
    if (!d->bits) { d->bits = calloc((1u << 20) / 32, 4); if (!d->bits) MDIE("pool dirty set: out of memory"); }
    uint32_t w = (uint32_t)id_ >> 5, b = 1u << (id_ & 31); if (d->bits[w] & b) return;
    if (d->n == d->cap) { uint32_t c = d->cap ? d->cap * 2 : 256; uint32_t *g = realloc(d->list, c * sizeof *g); if (!g) MDIE("pool dirty set: out of memory"); d->list = g; d->cap = c; }
    d->bits[w] |= b; d->list[d->n++] = (uint32_t)id_;
}
static void pool_dset_clear(pool_dset *d) { for (uint32_t j = 0; j < d->n; j++) d->bits[d->list[j] >> 5] &= ~(1u << (d->list[j] & 31)); d->n = 0; }
static int pool_dset_has(const pool_dset *d, int id_) { return id_ >= 0 && id_ < (1 << 20) && d->bits && (d->bits[(uint32_t)id_ >> 5] >> (id_ & 31) & 1); }
static void pool_dset_del(pool_dset *d, int id_) {   // 从集合里拿掉一个（名单按事件重判用；名单只有几千个、拿掉只在事件之后，线性找即可）
    if (!pool_dset_has(d, id_)) return;
    d->bits[(uint32_t)id_ >> 5] &= ~(1u << (id_ & 31));
    for (uint32_t j = 0; j < d->n; j++) if (d->list[j] == (uint32_t)id_) { d->list[j] = d->list[--d->n]; break; }
}
static void pool_dirty(int samp, int id_) { if (atomic_load_explicit(&g_ptab_any, memory_order_relaxed)) { pool_dset_add(&g_pdirty[samp != 0], id_); if (!samp) pool_miss_set(id_, PM_DIRTY); } }
// At most once a submission: the bits the shaders set since go into g_seen_done, and their textures are made (up to POOL_REQ_BYTES a frame; the rest, and targets not yet written, wait in
// g_seen_todo) and put into the tables. The IDs shaders read are looked up again when a texture changed somewhere (g_ser_gen: storage swapped or taken over, a shared texture replaced
// while its old one stays alive elsewhere, a target first written) or guest memory did (a CPU-written texture is checked against guest writes only when it is looked up, tex_by_id
// view_pkg): what nothing retires or registers still reaches what shaders read within a submission. Shaders read a few hundred of the tens of thousands of IDs
static uint64_t g_seen_dirty = ~0ull, g_seen_ser = ~0ull, g_seen_new = ~0ull, g_seen_ep = ~0ull;
static inline int pool_seen_dg_due(uint64_t dg, uint64_t ep) {
    return (g_cb && ep) ? (ep != g_seen_ep && dg != g_seen_dirty) : (dg != g_seen_dirty);
}
static inline int pool_tabs_match(int id_, void *tv, uint64_t tr) {
    if (!tv || !tr) return 0;
    uint8_t tt1 = g_treg[id_].tt1;
    for (int k = 0; k < g_ptab_max; k++) {
        const pool_tab *t = &g_ptab[k];
        if (t->samp || !pool_covers(t, id_)) continue;
        if (t->rw) return 0;
        if (tt1 && tt1 - 1 != t->dtt) continue;
        uint32_t idx = (uint32_t)(id_ - t->base);
        if (t->obj[idx] != tv) return 0;
        if (t->slots[idx] != tr) return 0;
    }
    return 1;
}
static void pool_seen_word(unsigned i, int recheck, int dg_chg, int sg_chg, uint64_t sg, uint64_t ep) {
    for (uint32_t bits = g_seen_todo[i]; bits; bits &= bits - 1) {
        int b = __builtin_ctz(bits), id_ = (int)i * 32 + b;
        if (id_ <= 0 || id_ >= g_ntreg || !g_treg[id_].ok || (!g_treg[id_].view && !tex_storage_live(&g_treg[id_]))) { g_seen_todo[i] &= ~(1u << b); continue; }
        if (!g_treg[id_].view && pool_unwritten_target(&g_treg[id_].t) && !pool_rw_covers(id_)) continue;   // waits for a pass to write it; unless an image table names it:
        //   a shader's write through that table set the bit, and a target only shaders write through a pool is made here (no table walk makes it up front any more, #2269)
        if (!g_treg[id_].view && !tex_get(g_treg[id_].t.serial)) { if (g_walk_req >= POOL_REQ_BYTES) break; }
        g_seen_todo[i] &= ~(1u << b);
        int unmade = !g_treg[id_].view && !tex_get(g_treg[id_].t.serial);
        int dummy = 0;   // the case line says whether a table entry this ID reads held the dummy or still the texture it had (#2269 「made before (since dropped)」: not yet known which)
        for (int k = 0; k < g_ptab_max && unmade && !dummy; k++) { const pool_tab *t = &g_ptab[k]; if (!t->samp && !t->rw && pool_covers(t, id_) && !t->obj[id_ - t->base]) dummy = 1; }
        int in_left = g_pleft.bits && (g_pleft.bits[(uint32_t)id_ >> 5] >> (id_ & 31) & 1);   // left out by the up-front budget (pool_left_scan's queue) vs never looked up since it registered
        uint64_t spent = g_walk_spent; int why = id_ < (1 << 20) ? g_pool_miss[id_] : PM_NEVER;
        static const char *const k_drop[] = {"not dropped in the last 4096", "dropped (other)", "dropped: stale sRGB / linear view", "dropped: the game finalized it",
                                             "dropped: its storage taken over", "dropped: idle reclaim"};
        int dwhy = 0; uint64_t dframe = 0;
        if (unmade) {
            pool_mark_event(NVN_PM_UNMADE_READ);
            hl_mutex_lock(&g_smu); uint64_t ser = g_treg[id_].t.serial;
            for (uint32_t k = 0; k < DROP_RING && k < g_drop_next; k++) { uint32_t j = (g_drop_next - 1 - k) % DROP_RING; if (g_drop_ring[j].ser == ser) { dwhy = g_drop_ring[j].why; dframe = g_drop_ring[j].frame; break; } }
            pthread_mutex_unlock(&g_smu); }
        { int lr = pool_tex_update(id_, 0); if (pool_dset_has(&g_punwritten, id_)) pu_settle(id_, lr); } g_pool_upd_seen++;
        int was_hot_pre = !unmade && ph_pre_take(id_);
        if ((unmade && (g_treg[id_].view || tex_get(g_treg[id_].t.serial))) || was_hot_pre) {
            if (!g_treg[id_].gone && tex_storage_live(&g_treg[id_])) ph_record_tex(&g_treg[id_].t);
            if (unmade && g_treg[id_].px == 2) { g_treg[id_].px = 0; g_rcs.win_back++; }   // a miss on its stand-in: made again from guest memory
            if (unmade) {
                g_pool_seen_late++;
                // The first cases one by one (#2269): which way each was missed — waiting in the budget queue, or not there (a registration path that never looked it up)
                if (g_pool_seen_late <= 32 || rc_log_on()) MLOG("pool tables: made only once a shader read the dummy, case %llu: ID %d %ux%u format %#x %llu KB, %s (%s), table entry %s, serial %s (frame %llu); made this frame so far %llu MB (up-front budget %u MB), frame %llu",
                    (unsigned long long)g_pool_seen_late, id_, g_treg[id_].t.d.width, g_treg[id_].t.d.height, g_treg[id_].t.d.format,
                    (unsigned long long)(pool_tex_size(&g_treg[id_].t) >> 10), in_left ? "waiting in the budget queue" : "not in the budget queue", k_pool_miss[why], dummy ? "the dummy" : "still the texture it had", k_drop[dwhy], (unsigned long long)dframe,
                    (unsigned long long)(spent >> 20), POOL_FRAME_BYTES >> 20, (unsigned long long)atomic_load(&g_cur_frame));
            }
        }
    }
    if (recheck) for (uint32_t bits = g_seen_done[i] & ~g_seen_todo[i]; bits; bits &= bits - 1) {
        int id_ = (int)i * 32 + __builtin_ctz(bits);
        if (id_ < g_ntreg && g_treg[id_].ok) {
            const treg_t *r = &g_treg[id_];
            if (!dg_chg && !sg_chg && r->view && r->view_ser == sg && pool_tabs_match(id_, r->view, r->view_rid)) continue;   // only g_ser_new_gen moved: already-cached views already synced in pool tables skip re-resolving
            if (!sg_chg && r->view && r->view_ser == sg && (!r->view_pkg || (g_cb && ep && r->view_ep == ep)) && pool_tabs_match(id_, r->view, r->view_rid)) continue;   // guest-memory dirty bumps only affect CPU-written textures not yet checked this epoch
            g_pool_upd_seen++;
            if (r->view && !pool_rw_covers(id_)) {
                void *tv = NULL; g_pool_look++; uint64_t tr = tex_fast_rid(id_, &tv); g_pool_look--;
                if (pool_tabs_match(id_, tv, tr)) continue;
            }
            { int lr = pool_tex_update(id_, 0); if (pool_dset_has(&g_punwritten, id_)) pu_settle(id_, lr); }
        }
    }
}
static void pool_seen_scan(void) {
    if (!g_seen_ptr) return;
    uint64_t dg = nvn_dirty_now(), sg = g_ser_gen, sng = g_ser_new_gen, ep = g_pkg_epoch;
    int new_sub = (g_seen_sub != g_sub_serial);
    int dg_chg = pool_seen_dg_due(dg, ep), sg_chg = (sg != g_seen_ser), new_chg = (sng != g_seen_new);
    int recheck = (dg_chg || sg_chg || new_chg);
    if (!new_sub && !recheck) return;
    g_seen_sub = g_sub_serial;
    if (dg_chg) { g_seen_dirty = dg; g_seen_ep = ep; }
    g_seen_ser = sg; g_seen_new = sng;
    if (new_sub) {
        pool_walk_frame();
        pool_seen_fold();
        uint32_t *w = g_seen_ptr; unsigned words = MIN((unsigned)g_ntreg / 32 + 1, (unsigned)POOL_SEEN_WORDS); const uint64_t now = reclaim_now();
        for (unsigned i = 0; i < words; i++) {
            // Taken and cleared: the bits a shader set since the last submission are when each ID was last read (rd_ns, tex_idle_reclaim); g_seen_done keeps which were ever read
            uint32_t rd = atomic_load_explicit((_Atomic uint32_t *)&w[i], memory_order_relaxed) ? atomic_exchange((_Atomic uint32_t *)&w[i], 0) : 0;
            if (rd) pool_read_stamp(i, rd, now);
            uint32_t fresh = rd & ~g_seen_done[i];
            if (fresh) {
                g_seen_done[i] |= fresh; g_seen_todo[i] |= fresh;
                if (!(g_seen_listed[i >> 5] & (1u << (i & 31)))) { g_seen_listed[i >> 5] |= 1u << (i & 31); g_seen_words[g_nseen_words++] = (uint16_t)i; }
            }
            if (g_seen_todo[i] || (recheck && g_seen_done[i])) pool_seen_word(i, recheck, dg_chg, sg_chg, sg, ep);
        }
    } else {
        for (uint32_t k = 0; k < g_nseen_words; ) {
            unsigned i = g_seen_words[k];
            if (!g_seen_done[i]) { g_seen_listed[i >> 5] &= ~(1u << (i & 31)); g_seen_words[k] = g_seen_words[--g_nseen_words]; continue; }
            k++;
            pool_seen_word(i, 1, dg_chg, sg_chg, sg, ep);
        }
    }
    if (g_ph_dirty) ph_save_maybe(0, 0);
}
// Steady-state bindless pool read-mark specialization (Dsh.cs POOL_MARK_FC = 218, ported from nxnative c0fdbda57): the variant without the sampled-pool bitmap load and atomic OR
//   gives Apple GPUs hidden surface removal and early Z back. When it may be used is nvn_pool_mark.h; here are the switch, the locks and the Metal functions.
//   Exact-size reads and image writes always set both marks. On by default on the Mac (DM_NVN_POOL_MARK_SKIP=0 keeps the marks), never elsewhere.
//   Memory-pressure reclaim needs exact read timestamps, so a known headroom keeps the marks.
static nvn_pool_mark g_pool_markwin = NVN_POOL_MARK_INIT;
static int pool_mark_skip_on(void) {
#if TARGET_OS_OSX
    uint64_t av;
    return s2a_port_sw(S2A_SW_POOL_MARK_SKIP) && !mem_avail(&av);
#else
    return 0;
#endif
}
static void pool_mark_event(nvn_pm_ev ev) {
    if (pool_mark_skip_on()) nvn_pm_event(&g_pool_markwin, atomic_load_explicit(&g_cur_frame, memory_order_relaxed), ev);
}
// No marked frame since frame `from` whose reads are back: a texture without a read mark may have been read all the same. 0 wherever the marks are always on
static int pool_mark_blind(uint32_t from) { return pool_mark_skip_on() && !nvn_pm_marked_since(from, atomic_load_explicit(&g_cur_frame, memory_order_relaxed)); }
static int pool_mark_off(void) {
    if (!pool_mark_skip_on()) return 0;
    int held = t_rmu_held, first;
    if (!held) rmu_lock();
    int backlog = !g_seen_buf || g_pleft.n;
    if (!held) rmu_unlock();
    uint64_t f = atomic_load_explicit(&g_cur_frame, memory_order_relaxed);
    nvn_pm_answer a = nvn_pm_ask(&g_pool_markwin, f, backlog, &first);
    if (first) MLOG("pool mark skip active at frame %llu", (unsigned long long)f);
    return a == NVN_PM_OFF;
}
// Once a frame, while there is room: the textures the budget left out, in the order they were left out (first in, first made). Made smallest first, a stream of small new
//   textures took each frame's room and a large one waited until a shader read it, the dummy that submission (#2269: 1920x1920 BC textures of 14 MB on Ocarina of Time at 60 Hz,
//   left out for frames while 300–600 KB ones kept arriving). In order, each is made within the frames the ones before it take. The first that does not fit this frame's room
//   ends the walk (it is made first next frame); one larger than a whole frame's room never fits and does not hold up the rest (a shader's read makes it, pool_seen_word)
static uint64_t g_left_frame = ~0ull;
static void pool_left_scan(void) {
    uint64_t f = atomic_load(&g_cur_frame); if (!g_pleft.n || f == g_left_frame) return;
    g_left_frame = f;
    uint64_t room0 = pool_room(), spent0 = g_walk_spent; if (!room0) return;   // once a walk (system calls, as the registration batch); each make takes its bytes off
    uint32_t stk[64], m = g_pleft.n; uint32_t *ids = m <= 64 ? stk : malloc(m * sizeof *ids); if (!ids) return;
    memcpy(ids, g_pleft.list, m * sizeof *ids); pool_dset_clear(&g_pleft);
    int full = 0;
    for (uint32_t j = 0; j < m; j++) {
        int id_ = (int)ids[j];
        if (full || (pool_unmade(id_) && pool_tex_size(&g_treg[id_].t) > POOL_FRAME_BYTES)) { pool_dset_add(&g_pleft, id_); continue; }   // after the walk ended / never fits a frame: stays queued, in order
        uint64_t used = g_walk_spent - spent0, room = room0 > used ? room0 - used : 0;
        if (pool_unmade(id_) && pool_tex_size(&g_treg[id_].t) > room) { full = 1; pool_dset_add(&g_pleft, id_); continue; }
        g_pool_upd_left++; int lr = pool_tex_update(id_, room); if (lr == 1) pool_dset_add(&g_pleft, id_); pu_settle(id_, lr);
    }
    if (ids != stk) free(ids);
}
// 进名单：这个 ID 等着被画（pool_unwritten_target 为真），按它现在的序列号与别名键挂下标，任一事件到了就进待判（caller holds g_rmu）
static void pu_watch(int id_) {
    pool_dset_add(&g_punwritten, id_);
    const tex_t *t = &g_treg[id_].t; alias_key ak; alias_key_of(&ak, t); uint64_t ser = t->serial;
    hl_mutex_lock(&g_smu); pu_ids_add(&g_pu_by_ser, &ser, id_); pu_ids_add(&g_pu_by_ak, &ak, id_); pthread_mutex_unlock(&g_smu);
    // 挂上下标之后再判一次：判「没画过」到挂下标之间，别的线程可能已经建了纹理 / 加了共享表（那时下标里还没有它，唤醒落空——0400486024DEC000 420 秒对照局漏 15 次的来路）
    if (!pool_unwritten_target(t)) { hl_mutex_lock(&g_smu); uint32_t w = atomic_load(&g_pu_nwoken);
        if (w + 1 > g_pu_woken_cap) { uint32_t c = g_pu_woken_cap ? g_pu_woken_cap * 2 : 64; int *g = realloc(g_pu_woken, c * sizeof *g); if (!g) abort(); g_pu_woken = g; g_pu_woken_cap = c; }
        g_pu_woken[w] = id_; atomic_store(&g_pu_nwoken, w + 1); pthread_mutex_unlock(&g_smu); }
}
static void pu_settle(int id_, int lr) { if (lr == 2) pu_watch(id_); else pool_dset_del(&g_punwritten, id_); }
// 每 300 次提交一次：名单里已注销 / 已退的 ID 拿掉（它们不会再有事件）；开发设施开着时另把名单整张判一遍，与事件的结果对照——还在名单、没进待判、却已经不是
//   「没画过」的，就是事件漏了：打红、当场补判（玩家包不判，只拿掉注销的）
// 弱链接[nvntest]：s2a_dev_on（runtime/src/os.c 提供；宿主 / iOS 照常链上，NVN 单测不链原生层，按这行放行未定义）
int s2a_dev_on(void) __attribute__((weak_import));
static void pool_unwritten_scan(void);
static void pu_check(void) {
    static uint64_t last; uint64_t f = g_fence; if (f - last < 300) return; last = f;
    int dev = s2a_dev_on && s2a_dev_on(); uint32_t missed = 0; int first[4] = {0}; uint32_t pruned = 0;
    uint32_t m = g_punwritten.n, *ids = m ? malloc(m * sizeof *ids) : NULL; if (!ids) return;
    memcpy(ids, g_punwritten.list, m * sizeof *ids);
    for (uint32_t j = 0; j < m; j++) { int id_ = (int)ids[j];
        if (id_ <= 0 || id_ >= g_ntreg || !g_treg[id_].ok || g_treg[id_].gone) { pool_dset_del(&g_punwritten, id_); pruned++; continue; }
        if (dev && (g_treg[id_].view || !pool_unwritten_target(&g_treg[id_].t))) {
            hl_mutex_lock(&g_smu); uint32_t w = atomic_load(&g_pu_nwoken); int queued = 0;
            for (uint32_t q = 0; q < w && !queued; q++) queued = g_pu_woken[q] == id_;   // 别的线程刚唤醒、还没轮到判的不算漏
            if (queued) { pthread_mutex_unlock(&g_smu); continue; }
            if (missed < 4) first[missed] = id_; missed++;   // 漏了：直接放进待判（下面 pool_unwritten_scan 照常判）
            if (w + 1 > g_pu_woken_cap) { uint32_t c = g_pu_woken_cap ? g_pu_woken_cap * 2 : 64; int *g = realloc(g_pu_woken, c * sizeof *g); if (!g) abort(); g_pu_woken = g; g_pu_woken_cap = c; }
            g_pu_woken[w] = id_; atomic_store(&g_pu_nwoken, w + 1);
            pthread_mutex_unlock(&g_smu);
        } }
    free(ids);
    if (missed) { g_pu_missed += missed; MLOG("【红】 render targets waiting to be drawn: the event-driven recheck missed %u (first IDs %d %d %d %d; %llu so far), the whole-list check caught them: rechecked now", missed, first[0], first[1], first[2], first[3], (unsigned long long)g_pu_missed); pool_unwritten_scan(); }
    static uint64_t said; if (dev && f - said >= 9000) { said = f; MLOG("render targets waiting to be drawn: %u on the list, %llu woken by events so far, %u pruned now, whole-list check %llu missed so far", g_punwritten.n, (unsigned long long)g_pu_wakes, pruned, (unsigned long long)g_pu_missed); }
}
// When a render pass creates/writes a target that was previously skipped by pool_unwritten_target, populate its pool entry immediately in the same submission (#674): only the IDs an event woke (g_pu_woken)
static void pool_unwritten_scan(void) {
    if (!atomic_load_explicit(&g_pu_nwoken, memory_order_acquire)) return;
    int stk[64]; int *ids = NULL; uint32_t m = 0;
    hl_mutex_lock(&g_smu); m = atomic_load(&g_pu_nwoken); ids = m <= 64 ? stk : malloc(m * sizeof *ids); if (ids) { memcpy(ids, g_pu_woken, m * sizeof *ids); atomic_store(&g_pu_nwoken, 0); } pthread_mutex_unlock(&g_smu);
    if (!ids) return;
    for (uint32_t j = 0; j < m; j++) {
        int id_ = ids[j];
        if (!pool_dset_has(&g_punwritten, id_)) continue;   // 已判过（同一 ID 被两件事唤醒）
        pool_dset_del(&g_punwritten, id_);
        if (id_ <= 0 || id_ >= g_ntreg || !g_treg[id_].ok || g_treg[id_].gone) continue;
        if (!g_treg[id_].view && pool_unwritten_target(&g_treg[id_].t)) { pu_watch(id_); continue; }
        int left = 0; uint64_t rid = 0; void *o = pool_tex_obj(id_, 0, &left, &rid, 0);
        if (left == 1) pool_dset_add(&g_pleft, id_);
        else if (left == 2) pu_watch(id_);
        else if (o) {
            for (int k = 0; k < g_ptab_max; k++) { const pool_tab *t = &g_ptab[k]; if (t->samp || t->rw || !pool_covers(t, id_)) continue;
                uint64_t r = rid; void *f = pool_fit(t, id_, o, &r); pool_ent_put(k, (uint32_t)(id_ - t->base), f, r); }
        }
    }
    if (ids != stk) free(ids);
}
// ----- Tables
static void pool_tab_put_n(pool_tab *t, uint32_t n) {   // the IDs a table covers grew to n (the registration table grew): new entries the dummy until their IDs are looked up
    if (n <= t->n) return;
    if (DMSH_POOL_HEAD + 8 * ((size_t)n + 1) > t->buf.length) {   // past its room: a larger buffer takes over, the old one leaves behind this submission (a draw already encoded reads it)
        uint32_t cap = n + n / 4 + 1; size_t len = (DMSH_POOL_HEAD + 8 * (size_t)cap + 0xffff) & ~(size_t)0xffff;
        id<MTLBuffer> b = [g_dev newBufferWithLength:len options:MTLResourceStorageModeShared];
        if (!b) { RED_ONCE(173, "cannot grow a %s pool table to %u IDs: IDs past %u read the dummy", t->samp ? "sampler" : "texture", n, t->n); return; }
        res_add(b); g_pool_made++;
        uint8_t *bc = b.contents;
        memcpy(bc, (const uint8_t *)t->slots - DMSH_POOL_HEAD, DMSH_POOL_HEAD + 8 * (size_t)t->n);
        cap = (uint32_t)((len - DMSH_POOL_HEAD) / 8);   // obj holds as many entries as t->cap says (the buffer's room, rounded up to 64 KB), as pool_tab_new's calloc: sized to n + n/4 + 1 it
                                                        //   fell short of t->cap, a later growth within the room skipped the realloc and pool_ent_put read past it (11-06 第47版 SIGSEGV objc_retain 0x1f7)
        void **o = realloc(t->obj, (size_t)cap * sizeof *o); if (!o) MDIE("pool table: out of memory");
        memset(o + t->n, 0, (size_t)(cap - t->n) * sizeof *o); t->obj = o;
        defer_obj_release(t->buf); t->buf = b; t->slots = (uint64_t *)(bc + DMSH_POOL_HEAD); t->gpu = b.gpuAddress; t->cap = cap; t->bound_fence = 0; g_psnap_gen++;
    } else if (t->cap < n + 1) { void **o = realloc(t->obj, (size_t)(n + 1) * sizeof *o); if (!o) MDIE("pool table: out of memory"); memset(o + t->n, 0, (size_t)(n + 1 - t->n) * sizeof *o); t->obj = o; t->cap = n + 1; }
    uint64_t *e = t->slots;
    for (uint32_t i = t->n; i <= n; i++) e[i] = t->dummy;
    t->n = n; *(uint32_t *)((uint8_t *)t->slots - DMSH_POOL_HEAD) = n;   // the bound last: a draw in flight with the old bound reads only entries it had
}
static void pool_tab_drop(int ti) {   // a key pushed out by a sixteenth other: its entries let go behind this submission
    pool_tab *t = &g_ptab[ti]; if (!t->used) return;
    for (uint32_t i = 0; i < t->n; i++) if (t->obj[i]) pool_ent_put(ti, i, NULL, 0);
    defer_obj_release(t->buf); t->buf = nil; t->slots = NULL; free(t->obj); t->obj = NULL; t->used = 0;
    while (g_ptab_max > 0 && !g_ptab[g_ptab_max - 1].used) g_ptab_max--;
    g_psnap_gen++;
}
static int pool_tab_new(int samp, int dtt, int dpf, int rw, int base) {   // the one whole walk a key gets. -1: no memory
    int ti = -1; for (int k = 0; k < POOL_TABS && ti < 0; k++) if (!g_ptab[k].used) ti = k;
    if (ti < 0) { ti = (int)(g_ptab_next++ % POOL_TABS); pool_tab_drop(ti); }
    uint64_t t0 = mach_absolute_time();
    int n = (samp ? g_nsreg : g_ntreg) - base; if (n < 1) n = 1;
    uint32_t cap = (uint32_t)n + (uint32_t)n / 4 + 1; size_t len = (DMSH_POOL_HEAD + 8 * (size_t)cap + 0xffff) & ~(size_t)0xffff;
    id<MTLBuffer> b = [g_dev newBufferWithLength:len options:MTLResourceStorageModeShared];
    void **obj = calloc((len - DMSH_POOL_HEAD) / 8, sizeof *obj);
    if (!b || !obj) { free(obj); RED_ONCE(172, "cannot allocate a %s pool table of %d IDs: its reads fault on the GPU", samp ? "sampler" : "texture", n); return -1; }
    res_add(b); g_pool_made++; g_pool_walks++;
    atomic_store(&g_ptab_any, 1);
    pool_tab *t = &g_ptab[ti];
    uint8_t *c = b.contents; uint64_t *e = (uint64_t *)(c + DMSH_POOL_HEAD);
    *t = (pool_tab){.buf = b, .slots = e, .gpu = b.gpuAddress, .cap = (uint32_t)((len - DMSH_POOL_HEAD) / 8), .n = (uint32_t)n, .used = 1, .samp = samp, .dtt = dtt, .dpf = dpf, .rw = rw, .base = base, .obj = obj};
    if (ti + 1 > g_ptab_max) g_ptab_max = ti + 1;
    // the dummy: an image table's takes writes (D3D semantics drop a write to nothing: a dedicated texture, so the read dummies stay 0), a texture buffer table's is a buffer texture
    if (samp) t->dummy = dummy_samp_rid();
    else if (rw) { id<MTLTexture> di = dummy_img(dtt, dpf, 0); t->dummy = di ? di.gpuResourceID._impl : 0; }
    else if (dtt == (int)MTLTextureTypeTextureBuffer) t->dummy = dummy_tbuf(dpf) ? g_dummy_tbuf_rid[dpf & 3] : 0;
    else t->dummy = dummy_tex(dtt, dpf) ? g_dummy_tex_rid[dtt & 15][dpf & 3] : 0;
    memset(c, 0, DMSH_POOL_HEAD); *(uint32_t *)c = (uint32_t)n; if (!samp) *(uint64_t *)(c + 8) = pool_seen_gpu(base, ti);
    for (uint32_t i = 0; i <= (uint32_t)n; i++) e[i] = t->dummy;
    // Nothing made up front for the table (#2269): of the tens of thousands of IDs it covers shaders read a few hundred (made when read: pool_seen_word), and those it leaves out
    //   are not queued for later either — queued, pool_left_scan made every cold texture 32 MB a frame (0400486024DEC000: 50,244 textures / 26.9 GB in 3 minutes, 15.4 GB in all)
    int real = 0, left = 0;
    for (int i = 0; i < n; i++) {
        int id_ = base + i; uint64_t rid = 0; void *o = NULL; int lft = 0;
        if (samp) o = pool_samp_obj(id_, &rid);
        else if (id_ > 0 && id_ < g_ntreg && g_treg[id_].ok && g_treg[id_].tt1 && g_treg[id_].tt1 - 1 != dtt) {}   // an ID of another texture type, seen before: nothing to look up or charge
        else {
            uint64_t ilim = ph_prewarm_limit(id_, rw);
            int was_unmade = ilim && !tex_get(g_treg[id_].t.serial);
            o = pool_tex_obj(id_, ilim, &lft, &rid, rw);
            if (ilim && was_unmade && tex_get(g_treg[id_].t.serial)) { g_ph_spent += ilim; g_ph_hit_n++; ph_pre_set(id_); }
            o = pool_fit(t, id_, o, &rid);
        }
        if (lft == 1) left++; pu_settle(id_, lft);
        if (o) { pool_ent_put(ti, (uint32_t)i, o, rid); real++; }
    }
    g_psnap_gen++;
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    double ms = (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6; g_pool_walk_ms += ms;
    MLOG("pool for handles traced to no slot: %s pool (texture type %d, class %d) at base %d, %d IDs of which %d hold %s and %d left out by the budget, walked once in %.2f ms (table %d)",
         samp ? "sampler" : rw ? "image" : "texture", samp ? -1 : dtt, samp ? -1 : dpf, base, n, real, samp ? "samplers" : "textures of the type", left, ms, ti);
    return ti;
}
static int g_pool_last_ntreg, g_pool_last_nsreg;
// Everything that changed since the last call, then the table of this key (made on its first ask)
static uint64_t pool_gpu(int samp, int dtt, int dpf, int rw, int base, __unsafe_unretained id<MTLBuffer> *out) {
    static mach_timebase_info_data_t tb; if (!tb.denom) mach_timebase_info(&tb);
    uint64_t t0 = mach_absolute_time(); g_pool_calls++;
    if (atomic_load_explicit(&g_ptab_any, memory_order_relaxed)) {
        if (g_ntreg != g_pool_last_ntreg || g_nsreg != g_pool_last_nsreg) {
            for (int k = 0; k < g_ptab_max; k++) if (g_ptab[k].used) { int n = (g_ptab[k].samp ? g_nsreg : g_ntreg) - g_ptab[k].base; if (n > (int)g_ptab[k].n) pool_tab_put_n(&g_ptab[k], (uint32_t)n); }
            g_pool_last_ntreg = g_ntreg; g_pool_last_nsreg = g_nsreg;
        }
        // retired while pinned: their entries are looked up again (the lookup finds what replaced them), which unpins them
        if (atomic_load_explicit(&g_pin_has_new, memory_order_acquire)) {
            hl_mutex_lock(&g_pin_mu); uint32_t nr = g_pin_nnew; void **rs = nr ? malloc(nr * sizeof *rs) : NULL; if (rs) memcpy(rs, g_pin_new, nr * sizeof *rs); else nr = 0; g_pin_nnew = 0; atomic_store_explicit(&g_pin_has_new, 0, memory_order_relaxed); pthread_mutex_unlock(&g_pin_mu);
            for (uint32_t j = 0; j < nr; j++) {
                hl_mutex_lock(&g_pin_mu); pin_list *l = nvn_hm_get(&g_pin, &rs[j]); uint32_t m = l ? l->n : 0; uint32_t *codes = m ? malloc(m * 4) : NULL; if (codes) memcpy(codes, l->e, m * 4); else m = 0; pthread_mutex_unlock(&g_pin_mu);
                for (uint32_t q = 0; q < m; q++) { const pool_tab *t = &g_ptab[codes[q] >> 20]; uint32_t i = codes[q] & 0xfffff; if (!t->used || i >= t->n) continue;
                    g_pool_upd_ret++; if (t->samp) pool_samp_update(t->base + (int)i); else { int id_ = t->base + (int)i, lr = pool_tex_update(id_, pool_room_live());   // what replaced it is live too
                        if (lr == 1) pool_dset_add(&g_pleft, id_); pu_settle(id_, lr); } }
                free(codes);
            }
            free(rs);
        }
        for (int s = 0; s < 2; s++) if (g_pdirty[s].n) {
            uint32_t stk[64], m = g_pdirty[s].n; uint32_t *ids = m <= 64 ? stk : malloc(m * sizeof *ids); if (!ids) break;
            memcpy(ids, g_pdirty[s].list, m * sizeof *ids); pool_dset_clear(&g_pdirty[s]);
            uint64_t room0 = s ? 0 : pool_room_live(), spent0 = g_walk_spent;   // once a batch (headroom and device size are system calls); each texture then takes what the batch made so far off it
            for (uint32_t j = 0; j < m; j++) { g_pool_upd_dirty++; if (s) pool_samp_update((int)ids[j]); else { uint64_t used = g_walk_spent - spent0, room = room0 > used ? room0 - used : 0; int lr = pool_tex_update((int)ids[j], room); if (lr == 1) pool_dset_add(&g_pleft, (int)ids[j]); pu_settle((int)ids[j], lr); } }
            if (!s) g_live_spent += g_walk_spent - spent0;   // this frame's registration batches so far (pool_room_live)
            if (ids != stk) free(ids);
        }
        pool_unwritten_scan(); pu_check();
        pool_seen_scan();
        pool_left_scan();
    }
    int ti = -1; for (int k = 0; k < g_ptab_max && ti < 0; k++) { const pool_tab *t = &g_ptab[k]; if (t->used && t->samp == samp && t->dtt == dtt && t->dpf == dpf && t->rw == rw && t->base == base) ti = k; }
    if (ti < 0) ti = pool_tab_new(samp, dtt, dpf, rw, base);
    if (ti >= 0) pool_mark_writes(&g_ptab[ti]);
    g_pool_ms += (double)(mach_absolute_time() - t0) * tb.numer / tb.denom / 1e6;
    if (!(g_pool_calls & 0x3fff)) {   // how the tables stand: whole walks, buffers, entries looked up again by cause, time in all
        unsigned nseen = 0; uint64_t bseen = 0; for (int id_ = 1; id_ < g_ntreg; id_++) if (g_treg[id_].ok && pool_seen(id_)) { nseen++; bseen += pool_tex_size(&g_treg[id_].t); }
        unsigned hn_ = 0; uint64_t hb_ = 0;   // pool-held serials and what their textures made now take (#2269: is it bounded)
        typedef struct { uintptr_t p; uint64_t b; } held_tex;
        hl_mutex_lock(&g_smu);
        held_tex *ht = g_pool_held.n ? malloc(g_pool_held.n * sizeof *ht) : NULL; uint32_t nht = 0;
        for (uint32_t i = 0; i < g_pool_held.cap; i++) { if (!nvn_hm_val_at(&g_pool_held, i)) continue; hn_++; uint64_t k; memcpy(&k, nvn_hm_key_at_c(&g_pool_held, i), 8);
            __unsafe_unretained id o = hm_get_id(&g_by_serial, &k); id<MTLTexture> x = [o isKindOfClass:[NvPkg class]] ? ((NvPkg *)o)->tex : [o conformsToProtocol:@protocol(MTLTexture)] ? (id<MTLTexture>)o : nil;
            // own storage only, once per texture: one over a (zero-copy) buffer or a view reports the whole of what it sits on, and serials sharing a texture (the sharing table)
            //   name the same one — summed per serial it read 14 GB against 6 GB allocated on the whole device
            if (x && !x.buffer && !x.parentTexture && ht && nht < g_pool_held.n) ht[nht++] = (held_tex){(uintptr_t)(__bridge void *)x, x.allocatedSize}; }
        pthread_mutex_unlock(&g_smu);
        if (ht) qsort_b(ht, nht, sizeof *ht, ^int(const void *a, const void *b) { uintptr_t x = ((const held_tex *)a)->p, y = ((const held_tex *)b)->p; return x < y ? -1 : x > y; });
        for (uint32_t i = 0; i < nht; i++) if (!i || ht[i].p != ht[i - 1].p) hb_ += ht[i].b;
        free(ht);
        MLOG("pool tables: %llu calls, whole walks %llu (%.0f ms), buffers %llu; entries looked up again: registrations %llu, retired %llu (late, deferred behind the unpinning submission %llu), read by a shader %llu, left out %llu; %.0f ms in all; %u IDs read by a shader (%llu MB), %u left out, allocated %llu MB; made only once a shader read the dummy %llu (+%llu since the last line), kept the read priority with no marked frame since %llu; pool-held (finalized, a registration still names them) %u, %llu MB of own storage made now, %llu let go by idle reclaim (%llu MB) so far",
             (unsigned long long)g_pool_calls, (unsigned long long)g_pool_walks, g_pool_walk_ms, (unsigned long long)g_pool_made, (unsigned long long)g_pool_upd_dirty, (unsigned long long)g_pool_upd_ret, (unsigned long long)atomic_load(&g_unpin_late),
             (unsigned long long)g_pool_upd_seen, (unsigned long long)g_pool_upd_left, g_pool_ms, nseen, (unsigned long long)(bseen >> 20), g_pleft.n, (unsigned long long)(g_dev.currentAllocatedSize >> 20),
             (unsigned long long)g_pool_seen_late, (unsigned long long)(g_pool_seen_late - g_pool_seen_late_last), (unsigned long long)g_pool_hot_kept,
             hn_, (unsigned long long)(hb_ >> 20), (unsigned long long)g_held_reclaim_n, (unsigned long long)(g_held_reclaim_b >> 20)); g_pool_seen_late_last = g_pool_seen_late; }
    if (ti < 0) { *out = dummy_buf(); return dummy_buf_gpu(); }
    g_ptab[ti].bound_fence = g_fence + 1;
    *out = g_ptab[ti].buf; return g_ptab[ti].gpu;
}
// pool_gpu would only look its table up: no table to make or grow, no retired-while-pinned entries, no dirty / unwritten / seen / left-out work pending.
//   Then the pool addresses in an argument block encoded earlier in this pass are still right and the patch path (encode_args_) may keep them without calling
//   pool_gpu. Mirrors the steps at the top of pool_gpu one for one (their own early returns); a step added there needs its condition here.
//   The same pass also means the same submission, so bound_fence (set when the block was encoded) still covers this draw
static int pool_gpu_settled(void) {
    if (!atomic_load_explicit(&g_ptab_any, memory_order_relaxed)) return 0;
    for (int k = 0; k < g_ptab_max; k++) if (g_ptab[k].used && (g_ptab[k].samp ? g_nsreg : g_ntreg) - g_ptab[k].base > (int)g_ptab[k].n) return 0;
    if (atomic_load_explicit(&g_pin_has_new, memory_order_acquire)) return 0;
    if (g_pdirty[0].n || g_pdirty[1].n) return 0;
    if (atomic_load_explicit(&g_pu_nwoken, memory_order_acquire)) return 0;   // pool_unwritten_scan
    if (g_seen_buf && (g_seen_sub != g_sub_serial || pool_seen_dg_due(nvn_dirty_now(), g_pkg_epoch) || g_ser_gen != g_seen_ser || g_ser_new_gen != g_seen_new)) return 0;   // pool_seen_scan
    if (g_pleft.n && atomic_load(&g_cur_frame) != g_left_frame) return 0;   // pool_left_scan
    return 1;
}
// New session (nvn_be_shutdown_session, the GPU idle): the tables and their pins go, before the owners below remove what they hold from the residency set
static void pool_session_reset(void) {
    uint64_t pm[NVN_PM_ANSWERS]; nvn_pm_reset(&g_pool_markwin, pm);
    if (pm[NVN_PM_OFF] || pm[NVN_PM_BACKLOG] || pm[NVN_PM_WARM] || pm[NVN_PM_PROBE])
        MLOG("pool mark skip summary: off=%llu, kept-on: pleft=%llu warm=%llu probe=%llu",
             (unsigned long long)pm[NVN_PM_OFF], (unsigned long long)pm[NVN_PM_BACKLOG], (unsigned long long)pm[NVN_PM_WARM], (unsigned long long)pm[NVN_PM_PROBE]);
    for (int k = 0; k < POOL_TABS; k++) { pool_tab *t = &g_ptab[k]; if (!t->used) continue;
        for (uint32_t i = 0; i < t->n; i++) if (t->obj[i]) CFRelease(t->obj[i]);
        free(t->obj); res_remove(t->buf); *t = (pool_tab){0}; }
    g_ptab_max = 0;
    hl_mutex_lock(&g_pin_mu);
    for (uint32_t i = 0; i < g_pin.cap; i++) if (nvn_hm_val_at(&g_pin, i)) free(nvn_hm_val_at(&g_pin, i));
    nvn_hm_clear(&g_pin, NULL); nvn_hm_clear(&g_pin_ret, NULL); nvn_hm_clear(&g_unpin, NULL); g_pin_nnew = 0; atomic_store_explicit(&g_pin_has_new, 0, memory_order_relaxed);
    pthread_mutex_unlock(&g_pin_mu);
    atomic_store(&g_ptab_any, 0); g_pool_last_ntreg = g_pool_last_nsreg = 0;
    for (int s = 0; s < 2; s++) pool_dset_clear(&g_pdirty[s]);
    pool_dset_clear(&g_pleft);
    pool_dset_clear(&g_punwritten); hl_mutex_lock(&g_smu); pu_index_clear_locked(); pthread_mutex_unlock(&g_smu);
    memset(g_seen_done, 0, sizeof g_seen_done); memset(g_seen_todo, 0, sizeof g_seen_todo); memset(g_seen_listed, 0, sizeof g_seen_listed); g_nseen_words = 0; g_seen_sub = ~0ull; g_seen_dirty = ~0ull; g_seen_ser = ~0ull; g_seen_new = ~0ull; g_seen_ep = ~0ull;
    if (g_seen_ptr) memset(g_seen_ptr, 0, (1 + POOL_TABS) * POOL_SEEN_WORDS * 4);
    g_psnap_gen++;
}
