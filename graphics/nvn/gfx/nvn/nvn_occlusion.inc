// Conditional rendering and occlusion queries: which report a condition waits for, the visibility buffer, and how samples-passed counts reach the guest.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- Conditional rendering (profile render_cond) ----------
// SetRenderEnableConditional(mode, rec) enables rendering if the 64-bit counter of the report at rec equals (RENDER_IF_EQUAL) or differs from (RENDER_IF_NOT_EQUAL) the one at
// rec + 16, until the next SetRenderEnable(true). Tears of the Kingdom wraps nearly every ClearColor / ClearDepthStencil this way: rec is set to 1 from the CPU when the target
// needs a clear, each clear is followed by ReportCounter(TIMESTAMP_TOP, rec), and rec + 16 is never written. A timestamp report puts 0 in the counter field (the time goes in the
// second field), so after one clear the two compare equal and later conditional clears of that target are skipped. The host used to ignore the condition and write the time
// into both fields, so every clear ran: the first tile-lighting round, the half-resolution scene depth its light volumes test against and the light accumulation were cleared
// before the composite read them, and the 3D scene came out black.
// Metal has no predication, so the condition is evaluated here at replay, on the CPU, from the records in memory. A report replayed earlier in this submission is not written yet
// (that happens when the GPU completes): a timestamp one counts with its known counter 0; a samples-passed result (an occlusion query, written from the visibility buffers) is
// unknown, and a condition on it keeps drawing, as before (occlusion culling only saves work). Inside a block evaluated false, draws and clears are dropped
static int g_rc_skip;   // a render-enable block evaluated false is active
// Neither table may drop an entry: a timestamp report forgotten leaves the condition reading the 1 the CPU wrote, so the clear runs again. They held 256 reports a submission of
// both kinds; Ocarina of Time (Switch 2) reports about 600 occlusion queries in a frame it walks in (320 standing), the table filled, the timestamp reports after them were
// forgotten, the conditional depth clears ran 3 more times before the lit materials' EQUAL depth test, and the frame came out white (half the frames while walking).
// Now only timestamps are kept per submission, the query addresses apart, and both tables grow (upstream reference implementation (MIT), the same fix for Splatoon Raiders)
static uint64_t *g_rc_pend; static uint32_t g_rc_npend, g_rc_pcap;   // timestamp reports replayed in this submission: their counter is 0, though memory does not show it yet
// Submitted timestamp reports are still pending until their completion handler
// writes memory and publishes g_done. A later submission must see their known 0,
// not the old CPU counter. Only the submit thread owns this table.
typedef struct { uint64_t addr, fence; } rc_submitted;
static rc_submitted *g_rc_submitted; static uint32_t g_rc_nsubmitted, g_rc_scap;
static uint64_t rc_done(void) { hl_mutex_lock(&g_mu); uint64_t done = g_done; pthread_mutex_unlock(&g_mu); return done; }
static void rc_retire(void) {
    if (!g_rc_nsubmitted) return;
    uint64_t done = rc_done(); uint32_t n = 0;
    for (uint32_t i = 0; i < g_rc_nsubmitted; i++) if (g_rc_submitted[i].fence > done) g_rc_submitted[n++] = g_rc_submitted[i];
    g_rc_nsubmitted = n;
}
static void rc_commit(uint64_t fence) {
    rc_retire();
    uint32_t need = g_rc_nsubmitted + g_rc_npend;
    if (need > g_rc_scap) { uint32_t cap = g_rc_scap ? g_rc_scap : 256; while (cap < need) cap *= 2;
        rc_submitted *p = realloc(g_rc_submitted, (size_t)cap * sizeof *p); if (!p) MDIE("no memory for submitted timestamp reports"); g_rc_submitted = p; g_rc_scap = cap; }
    for (uint32_t i = 0; i < g_rc_npend; i++) g_rc_submitted[g_rc_nsubmitted++] = (rc_submitted){g_rc_pend[i], fence};
}
static uint64_t *g_rc_occ; static uint32_t g_rc_ocap, g_rc_on;   // addresses ever written by a non-timestamp report (open addressing, a power of two): conditions on them keep drawing
static int rc_occ_has(uint64_t a) { if (!g_rc_ocap) return 0; for (uint32_t i = (uint32_t)(a >> 4) & (g_rc_ocap - 1);; i = (i + 1) & (g_rc_ocap - 1)) { if (g_rc_occ[i] == a) return 1; if (!g_rc_occ[i]) return 0; } }
static void rc_occ_add(uint64_t a) {
    if (rc_occ_has(a)) return;
    if ((g_rc_on + 1) * 2 > g_rc_ocap) { uint32_t oc = g_rc_ocap, nc = oc ? oc * 2 : 4096; uint64_t *old = g_rc_occ, *t = calloc(nc, 8); if (!t) MDIE("no memory for the query report table");
        for (uint32_t k = 0; k < oc; k++) if (old[k]) { uint32_t i = (uint32_t)(old[k] >> 4) & (nc - 1); while (t[i]) i = (i + 1) & (nc - 1); t[i] = old[k]; }
        g_rc_occ = t; g_rc_ocap = nc; free(old); }
    uint32_t i = (uint32_t)(a >> 4) & (g_rc_ocap - 1); while (g_rc_occ[i]) i = (i + 1) & (g_rc_ocap - 1);
    g_rc_occ[i] = a; g_rc_on++;
}
static void rc_note(uint64_t a, int kind) {
    if (kind == 2) { rc_occ_add(a); return; }   // rc_value asks this table first
    for (uint32_t i = 0; i < g_rc_npend; i++) if (g_rc_pend[i] == a) return;
    if (g_rc_npend == g_rc_pcap) { uint32_t nc = g_rc_pcap ? g_rc_pcap * 2 : 256; uint64_t *t = realloc(g_rc_pend, (size_t)nc * 8); if (!t) MDIE("no memory for the timestamp report table"); g_rc_pend = t; g_rc_pcap = nc; }
    g_rc_pend[g_rc_npend++] = a;
}
static int rc_value(uint64_t a, uint64_t *v) {   // 0 = unknown at encode time
    if (rc_occ_has(a)) return 0;
    for (uint32_t i = g_rc_npend; i-- > 0;) if (g_rc_pend[i] == a) { *v = 0; return 1; }
    for (uint32_t i = g_rc_nsubmitted; i-- > 0;) if (g_rc_submitted[i].addr == a) {
        if (g_rc_submitted[i].fence > rc_done()) { *v = 0; return 1; }
        break;   // completed: subsequent CPU writes are authoritative again
    }
    *v = *(const volatile uint64_t *)a; return 1;
}
// ---------- Occlusion queries (NVN_COUNTER_TYPE_SAMPLES_PASSED) ----------
// NVN semantics: samples passed is a cumulative counter on the queue - ResetCounter zeroes it, every draw afterwards adds to it, and ReportCounter writes out the cumulative value at that moment (+ timestamp) when the GPU completes.
// Metal: every render pass attaches a visibility result buffer; draws during counting use counting mode, with a new slot per pass (no reliance on accumulation across passes); a reset empties the 'slot table since the reset',
// and a report hands the slot table together with its buffer (retained) to the completion callback to sum and write back; after a report a new slot is used, so later draws are not counted into the reported value.
// (Previously always wrote 0: occlusion query = 'fully occluded', campfires / light sources got culled - the character select screen calls ResetCounter 21 times per frame)
// fence: the fence of the submission the slot's pass was encoded in (g_fence + 1 then; segment cuts do not advance it), so the slot's value is final once g_done reaches it.
// Slots whose submission has completed are folded into g_vis_base (vis_fold) instead of staying in the table until the next reset: a game that keeps reporting without
// resetting (11-05 Tears of the Kingdom, about 33k frames) grew the table to 8 MiB and every report copied it whole until std::bad_alloc; and the ring buffer a slot points into
// is reused by a later submission once its fence completes, so an unfolded old slot was read after being overwritten.
typedef struct { void *buf; uint32_t slot; uint64_t fence; } vis_slot;
// The slots one report adds, chained to those of the reports before it (since the last reset or fold): a report is base + the sum up to its node. A node's slots are read once, when its
// submission completes, and its running sum is kept, so later reports only add their own. Every report used to copy the whole table (each buffer retained) and the completion read all of
// it again: a game that reports hundreds of times a frame and never resets paid for (reports in flight) squared. A sum is kept only when every submission in it has completed: a second-queue
// submission may complete before an earlier main one (xq2_done), and what it reads of that one is not final.
typedef struct vis_sum { _Atomic int refs; int n, own_ok, cum_ok; uint64_t own, cum, fence; struct vis_sum *prev; vis_slot s[]; } vis_sum;   // under g_vis_lk but refs, n, fence and s
typedef struct { uint64_t base, floor; vis_sum *upto; } vis_list;   // floor: g_vis_floor at the report
enum { VIS_REPORT, VIS_SETTLE };   // post_op mode for kind 3: write a report (vis: vis_list) / read this submission's slots at its completion (vis: vis_sum)
#define VIS_SLOTS 8192
typedef struct { __strong id<MTLBuffer> buf; uint64_t fence; } vis_buf;
// One visibility buffer per counting submission in flight. It was one per allocator, taken at every submission's start: with 4, Age of Calamity (about twelve submissions a frame) waited in nvn_be_sub_begin for the previous frame's GPU work; its first battle went from 18.0 to 16.9 ms a frame on the Mac
// Since a frame's submissions share a command allocator (g_alloc_frame), more submissions are in flight than allocators, so the ring holds one for every submission that can be
// in flight and a submission takes one only at its first pass that counts samples (vis_take): most count none (a compute piece, a copy, a piece between two waits). It grows on
// demand, each buffer kept resident and reused once its submission's fence passes (SUB_FLIGHT_MAX x 64 KiB = 32 MiB at most). Ported from nxnative (MIT)
enum { VIS_RING = SUB_FLIGHT_MAX };
static vis_buf g_vis_ring[VIS_RING]; static int g_vis_ring_n, g_vis_ring_i = -1;
static id<MTLBuffer> g_vis; static uint32_t g_vis_n;   // This submission's visibility buffer and number of slots used
static int vis_in_ring(id<MTLBuffer> b) { for (int i = 0; i < g_vis_ring_n; i++) if (g_vis_ring[i].buf == b) return 1; return 0; }
static int g_vis_on, g_vis_counting, g_vis_cur = -1; static uint64_t g_vis_cur_pass;
static vis_slot *g_vs; static int g_nvs, g_vscap;      // Slots taken since the last report (vis_cut moves them to a node at a report and at the submission's end)
static vis_sum *g_vis_tail;                            // The newest node since the last reset that is not folded yet
static os_unfair_lock g_vis_lk = OS_UNFAIR_LOCK_INIT;
static void vis_sum_drop(vis_sum *p) {
    while (p && atomic_fetch_sub(&p->refs, 1) == 1) {
        vis_sum *q = p->prev; if (!p->own_ok) for (int k = 0; k < p->n; k++) CFRelease(p->s[k].buf);
        free(p); p = q;
    }
}
// Samples of v's slots and all before it in the chain. fence: the submission whose completion asks (0: none); its slots, and those of every submission g_done has passed, are final
static uint64_t vis_sum_value(vis_sum *v, uint64_t fence) {
    if (!v) return 0;
    uint64_t t = 0, done = g_done; int final = 1; vis_sum *old = NULL;
    hl_unfair_lock(&g_vis_lk);
    for (vis_sum *p = v; p; p = p->prev) {
        if (p->cum_ok) { t += p->cum; break; }
        if (!p->own_ok) {
            uint64_t own = 0; for (int k = 0; k < p->n; k++) own += ((const uint64_t *)((__bridge id<MTLBuffer>)p->s[k].buf).contents)[p->s[k].slot];
            if (p->fence != fence && p->fence > done) { final = 0; t += own; continue; }
            p->own = own; p->own_ok = 1; for (int k = 0; k < p->n; k++) CFRelease(p->s[k].buf);
        }
        t += p->own;
    }
    if (final && !v->cum_ok) { v->cum = t; v->cum_ok = 1; old = v->prev; v->prev = NULL; }
    os_unfair_lock_unlock(&g_vis_lk);
    vis_sum_drop(old);
    return t;
}
static uint64_t g_vis_base;                            // Samples of the slots since the last reset already folded (their submission completed)
// A draw skipped while counting (its pipeline past the stuck-compiler cap, a compiler service failure, DM_NVN_SKIP_SAFE_AT) adds no samples. The count it leaves out is reported as visible:
//   from the skip to the next reset every report is at least the skipped draw's whole target (pixels x samples), as if it covered the target. A game that waits on the count
//   to go on (0100F2C0115B6000 at boot with every shader compiled on the device: behind the title it never reached while skipped draws read 0) sees it as visible; the cost is
//   at most one frame of drawing what was hidden (the depth test still hides it). It used to wait for the pipeline instead: 12-09 on the test phone one Switch 2 title's first
//   uses waited 32+ times for 14.8 s under occlusion queries (task / mesh) and built 437 of 512 non-skippable first uses on the submit thread for that reason alone
static uint64_t g_vis_floor;
static uint64_t g_cnt_report[32], g_cnt_reset[32];       // Report / reset counts per counter type (diagnostics)
static void vis_clear(void) { for (int i = 0; i < g_nvs; i++) CFRelease(g_vs[i].buf); g_nvs = 0; vis_sum_drop(g_vis_tail); g_vis_tail = NULL; g_vis_base = 0; g_vis_floor = 0; g_vis_cur = -1; }
static void vis_skip_floor(void);   // a draw is skipped: see g_vis_floor (defined after g_pass)
static uint64_t vis_report_value(uint64_t sum, const vis_list *l) { return sum > l->floor ? sum : l->floor; }
static uint64_t vis_list_take(vis_list *l, uint64_t fence) {   // the report's value, at the completion of submission fence; frees l
    uint64_t v = vis_report_value(l->base + vis_sum_value(l->upto, fence), l); vis_sum_drop(l->upto); free(l); return v;
}
// Samples-passed counting starts (or restarts from 0): at a ResetCounter, and at the first ReportCounter when the game never reset the counter.
// On the console the counter accumulates from boot whether or not it was reset, and a game may only ever report it and use the difference between two
//   reports (RAGE engine titles: 01007820196A6000 #2486). Counting only after a reset left every report 0 there (2.99 million reports, all 0, in a Mac run):
//   the game took every area as hidden and spawned no townspeople and no mission contact. Counting from the first report gives that report 0 and every
//   later one the samples since, so differences are exact.
// The first start can come inside a render pass that was begun without a visibility buffer (Octopath Traveler 0: Unreal's occlusion queries, once at boot): split the pass
//   here, so the continuation is begun with the buffer and its samples are counted (they used not to be: RED "occlusion query counting began in a pass without a visibility buffer")
static void vis_count_begin(void);   // defined after the encoder state (before defer_replay)
// Fold the slots whose submission has completed into g_vis_base (encode thread; g_done read without the lock as elsewhere: a stale value only folds less).
// Called before a report snapshots the table and before a ring visibility buffer is reused (sub begin), so a slot is never read after its buffer was handed to a new submission.
static void vis_fold(void);
// A submission's visibility buffer, taken from the ring at its first pass that counts samples. The ring holds one for every submission that can be in flight (VIS_RING), so one is
// always free; were none, the pass takes a buffer of its own (rp_begin), retired after the submission as an overflow buffer is, rather than wait for the GPU inside it
static void vis_take(void) {
    if (g_vis_ring_i >= 0) return;
    int pick = -1;
    for (int i = 0; i < g_vis_ring_n; i++) if (g_vis_ring[i].fence <= g_done) { pick = i; break; }
    if (pick < 0 && g_vis_ring_n < VIS_RING) pick = g_vis_ring_n++;
    if (pick < 0) return;
    vis_fold();   // the picked buffer's submission has completed: its slots still in the table are read now, before this submission overwrites them
    g_vis_ring_i = pick; g_vis_ring[pick].fence = UINT64_MAX;
    if (!g_vis_ring[pick].buf) { g_vis_ring[pick].buf = [g_dev newBufferWithLength:VIS_SLOTS * 8 options:MTLResourceStorageModeShared]; res_add(g_vis_ring[pick].buf); }
    g_vis = g_vis_ring[pick].buf; g_vis_n = 0;
}
static void vis_fold(void) {
    uint64_t done = g_done; int j = 0;
    for (int i = 0; i < g_nvs; i++) {
        if (g_vs[i].fence <= done) { g_vis_base += ((const uint64_t *)((__bridge id<MTLBuffer>)g_vs[i].buf).contents)[g_vs[i].slot]; CFRelease(g_vs[i].buf); }
        else g_vs[j++] = g_vs[i];
    }
    g_nvs = j;
    if (g_vis_tail && g_vis_tail->fence <= done) { g_vis_base += vis_sum_value(g_vis_tail, 0); vis_sum_drop(g_vis_tail); g_vis_tail = NULL; }   // every earlier node's fence is no later
}
static void vis_cut(void) {   // the slots taken since the last cut become a node at the chain's end (their buffer references move to it)
    if (!g_nvs) return;
    vis_sum *p = malloc(sizeof *p + (size_t)g_nvs * sizeof(vis_slot)); *p = (vis_sum){.refs = 1, .n = g_nvs, .fence = g_vs[g_nvs - 1].fence, .prev = g_vis_tail};
    memcpy(p->s, g_vs, (size_t)g_nvs * sizeof(vis_slot)); g_nvs = 0; g_vis_tail = p;
}
static vis_list *vis_snapshot(void) {
    vis_fold(); vis_cut();
    vis_list *l = malloc(sizeof *l); *l = (vis_list){g_vis_base, g_vis_floor, g_vis_tail};
    if (g_vis_tail) atomic_fetch_add(&g_vis_tail->refs, 1);
    return l;
}
// Target ranges of buffer writes (copies / inline uniform updates) already encoded in this submission but not yet executed on the GPU: reading these addresses on the CPU side at encode time yields old values (uv_proof avoids them when reading uniforms)
// Inline updates keep where their data sits in the update ring (g_pend_upd: index + 1 into g_upd), so a bindless handle they wrote can be read as the GPU will see it (pend_read).
// The writes are indexed by 4 KB page (a chain per hash bucket, newest first); a write over more than PEND_SPAN pages goes to a short list that every lookup scans.
// The list grows as a submission needs it and keeps its size for the next (pend_room). It used to stop at a fixed count (256, then 8,192), and past it the submission counted as a
// write anywhere (g_pend_over): every partly covered uniform shadow was refused, so every draw that read one ended its render pass. One Switch 2 title's boss stage queues about
// 11,000 writes in a submission (7 inline uniform updates before each of about 1,550 occlusion queries on a 6400x6400 map) and stayed at 1-2 fps past the old limit.
// A write anywhere is left for a list that cannot grow (no memory) and a full wide list. Ported from nxnative 6d5ed7184 (MIT)
enum { PEND_HB_BITS = 13, PEND_HB = 1 << PEND_HB_BITS, PEND_SPAN = 8, PEND_WIDE = 256 };
static uint64_t *g_pend_lo, *g_pend_hi; static int g_npend, g_pend_over, g_pend_cap; static uint8_t *g_pend_kind; static uint32_t *g_pend_upd;   // kind: 1 inline update, 2 copy, 3 fill
// 每次提交只扩大写入的外边界。完全在边界之外的查询无需查页表、宽写或零长写。
// 端点按 pend_last 的严格相交条件比较，零长写在查询内部仍可命中。
static uint64_t g_pend_min = UINT64_MAX, g_pend_max;
static int32_t g_pend_head[PEND_HB]; static uint32_t g_pend_hgen[PEND_HB], g_pend_gen = 1;   // a bucket's chain is valid when its generation is this submission's
typedef struct { int32_t e, next; } pend_node;
static pend_node *g_pend_node; static int g_npnode, g_pnode_cap;
static int32_t g_pend_wide[PEND_WIDE]; static int g_nwide;
// The newest write per byte, by 4 KB page (pend_last): each page this submission wrote holds sorted, disjoint segments {lo, hi, e} of its bytes, e the newest write over them
//   (writes are numbered in order, so a new write simply takes over its range). A lookup is a binary search plus the segments that actually overlap, instead of walking every
//   write the page's hash chain holds: Monster Hunter Rise rewrites inline uniform ranges many times a submission on few pages, and the chain walk for a bound range those
//   writes do not touch went through all of them (11-02 device Time Profiler: pend_last 24 % of the submit thread). Pool or table full → this submission looks up by the chains
enum { PSEG_PAGES = 4096, PSEG_POOL = 65536 };
typedef struct { uint16_t lo, hi; int32_t e; } pseg;   // hi ≤ 4096 (page bytes)
static struct { uint64_t page; uint32_t gen; int32_t off, n, cap; } g_psp[PSEG_PAGES];
static pseg g_pseg[PSEG_POOL]; static int g_npseg, g_pseg_over;
enum { PZERO_MAX = 64 };   // zero-length writes take no segment but still overlap a lookup strictly around their address (a < dst < a + n): kept apart, checked one by one
static int32_t g_pzero[PZERO_MAX]; static int g_npzero;
static int pseg_page(uint64_t page, int make) {   // slot of the page's segment list in this submission; −1 when absent (or no room)
    unsigned h = (unsigned)((page * 0x9E3779B97F4A7C15ull) >> 52) & (PSEG_PAGES - 1);
    for (int i = 0; i < 64; i++, h = (h + 1) & (PSEG_PAGES - 1)) {
        if (g_psp[h].gen != g_pend_gen) { if (!make) return -1; g_psp[h].gen = g_pend_gen; g_psp[h].page = page; g_psp[h].off = g_psp[h].n = g_psp[h].cap = 0; return (int)h; }
        if (g_psp[h].page == page) return (int)h;
    }
    return -1;
}
static int pseg_first(const pseg *v, int n, unsigned lo) { int a = 0, b = n; while (a < b) { int m = (a + b) / 2; if (v[m].hi <= lo) a = m + 1; else b = m; } return a; }   // first with hi > lo
static void pseg_put(uint64_t page, unsigned lo, unsigned hi, int e) {
    int h = pseg_page(page, 1); if (h < 0) { g_pseg_over = 1; return; }
    int n = g_psp[h].n;
    if (n + 2 > g_psp[h].cap) {   // room for the at most two more segments a write adds: move the list to the pool's end with twice the room
        int cap = g_psp[h].cap ? 2 * g_psp[h].cap : 4; if (cap < n + 2) cap = n + 2;
        if (g_npseg + cap > PSEG_POOL) { g_pseg_over = 1; return; }
        memcpy(&g_pseg[g_npseg], &g_pseg[g_psp[h].off], sizeof(pseg) * (size_t)n); g_psp[h].off = g_npseg; g_psp[h].cap = cap; g_npseg += cap;
    }
    pseg *v = &g_pseg[g_psp[h].off]; int i = pseg_first(v, n, lo), j = i; while (j < n && v[j].lo < hi) j++;
    pseg rep[3]; int k = 0;
    if (i < j && v[i].lo < lo) rep[k++] = (pseg){v[i].lo, (uint16_t)lo, v[i].e};
    rep[k++] = (pseg){(uint16_t)lo, (uint16_t)hi, e};
    if (i < j && v[j - 1].hi > hi) rep[k++] = (pseg){(uint16_t)hi, v[j - 1].hi, v[j - 1].e};
    memmove(&v[i + k], &v[j], sizeof(pseg) * (size_t)(n - j)); memcpy(&v[i], rep, sizeof(pseg) * (size_t)k); g_psp[h].n = n - (j - i) + k;
}
typedef struct { uint64_t lo; size_t off; __unsafe_unretained id<MTLBuffer> buf; } upd_ent;   // the ring block lives until this submission completes (mtl_sub_update)
static upd_ent *g_upd; static int g_nupd;   // one per entry at most: sized with the entries
static int *g_ubp_idx;   // every entry a lookup can meet (pend_since): at most one per node of the range's chains, plus the wide list
static int pend_grow(void **p, size_t n, size_t each) { void *q = realloc(*p, n * each); if (!q) return 0; *p = q; return 1; }
// Room for one more entry and nodes more nodes: 0 when memory runs out (the caller counts the write as one anywhere)
static int pend_room(int nodes) {
    if (g_npend == g_pend_cap) { if (g_pend_cap > INT_MAX / 2) return 0; int c = g_pend_cap ? g_pend_cap * 2 : 4096;
        if (!pend_grow((void **)&g_pend_lo, c, sizeof *g_pend_lo) || !pend_grow((void **)&g_pend_hi, c, sizeof *g_pend_hi) || !pend_grow((void **)&g_pend_kind, c, sizeof *g_pend_kind)
            || !pend_grow((void **)&g_pend_upd, c, sizeof *g_pend_upd) || !pend_grow((void **)&g_upd, c, sizeof *g_upd)) return 0;   // a grown array kept at its new size is only spare room
        g_pend_cap = c; }
    if (!g_pnode_cap || g_npnode + nodes > g_pnode_cap) { int c = g_pnode_cap ? g_pnode_cap : 8192; while (c < g_npnode + nodes) { if (c > INT_MAX / 2) return 0; c *= 2; }
        if (!pend_grow((void **)&g_pend_node, c, sizeof *g_pend_node) || !pend_grow((void **)&g_ubp_idx, (size_t)c + PEND_WIDE, sizeof *g_ubp_idx)) return 0;
        g_pnode_cap = c; }
    return 1;
}
// Other writes to guest memory in this submission, which the pend list does not hold: writable storage buffers bound to a shader, texture→buffer copies, counter reports (ubp_get).
// Kept by 4 KB page (Breath of the Wild's particle dispatches bind about ten storage buffers each, hundreds a frame): a set of pages tagged with the submission (g_pend_gen) and with what
// wrote them. A counter report does not count against this submission's shadows: the host writes reports on the CPU when the whole submission has completed, so no draw of it reads one
// (Fire Emblem Engage writes its query reports into the page of a uniform block); it counts for later submissions while this one runs (gw_commit)
enum { SBW_N = 16384, SBW_PAGES = 64 };
static struct { uint64_t page; uint32_t gen; uint8_t src; } g_sbwp[SBW_N]; static int g_nsbw, g_sbw_over;   // src: SBW_* bits; pages in the set this submission; over: a write could not be kept (too large, set full, size not known)
static uint16_t g_sbw_list[SBW_N];   // the slots this submission took, in order (g_nsbw of them): gw_commit reads these instead of all SBW_N slots (nxnative f63ecbd4, MIT: Ocarina of Time M4 Pro 42.8-43.9k -> 38.7-39.3k submit-thread instructions a draw)
// Storage writes too large for the page set (over SBW_PAGES pages) are kept as ranges (#41): they used to mark the submission over, which refused every partly covered uniform shadow
//   after them and, through gw_commit, every shadow of the next submission while this one ran (g_gw_all). A Switch 2 title (0400380020056000) binds a 53 MB writable storage buffer
//   to a compute dispatch every frame: from then on each of its 180–285 occlusion-query quads a frame, 7 inline updates of one uniform block before each, ended its render pass and
//   loaded a whole 6400x6400 (outdoors) or 880x880 color + depth-stencil map, ~50 GB of attachment loads and ~250 ms a frame. A full list joins ranges (sbw_wide_add)
enum { SBW_WIDE = 128 };
typedef struct { uint64_t lo, hi; } sbw_rg;
static sbw_rg g_sbw_wide[SBW_WIDE]; static int g_nsbw_wide;   // this submission's (pend_reset clears them)
// The wide list stays sorted by start and never fails: a range joins any it overlaps (ranges that only touch stay apart); with all SBW_WIDE taken, the two neighbours with the smallest gap
//   between them (the new range counted among them) become one range. A full list used to mark the submission over (g_sbw_over: every later indexed geometry draw waited
//   for the GPU, and through gw_commit every read of the next submission while this one ran); joining keeps the doubt to the bytes between two real writes
static uint64_t g_sbw_joins;   // ranges joined across a gap because the list was full (log line: sbw_note)
// On the list w with *pn ranges (room for cap): the single body behind sbw_wide_add, on an array of the caller's so the unit test can put a guard after it (t_nvn_ubd_index ⑮)
static void wide_add(sbw_rg *w, int *pn, int cap, uint64_t lo, uint64_t hi) {
    int n = *pn, i = 0, at;
    for (int r = n; i < r; ) { int m = (i + r) / 2; if (w[m].lo <= lo) i = m + 1; else r = m; }   // the new range goes before i (the first range starting after lo)
    if (!(i > 0 && w[i - 1].hi > lo) && !(i < n && w[i].lo < hi) && n == cap) {   // no room and nothing to join: close the smallest gap
        uint64_t best = UINT64_MAX; int k = -1;   // the smallest gap between two old ranges: k and k + 1
        for (int j = 0; j + 1 < n; j++) if (j + 1 != i && w[j + 1].lo - w[j].hi < best) { best = w[j + 1].lo - w[j].hi; k = j; }
        uint64_t gl = i > 0 ? lo - w[i - 1].hi : UINT64_MAX, gr = i < n ? w[i].lo - hi : UINT64_MAX;
        g_sbw_joins++;
        if (MIN(gl, gr) <= best) {   // the new range reaches its nearer neighbour
            if (gl <= gr) { w[i - 1].hi = MAX(w[i - 1].hi, hi); at = i - 1; goto swallow; }
            else { w[i].lo = lo; if (hi > w[i].hi) w[i].hi = hi; return; }   // the right neighbour starts at lo now (it stays clear of i − 1: gl > gr ≥ 0)
        } else { w[k].hi = w[k + 1].hi; memmove(w + k + 1, w + k + 2, sizeof *w * (size_t)(n - k - 2)); n--; if (i > k + 1) i--; }
    }
    if (i > 0 && w[i - 1].hi > lo) { at = i - 1; if (hi > w[at].hi) w[at].hi = hi; }
    // Overlapping only the right neighbour: it takes the range in place. Inserting would shift a full list one past its end before the swallow below shrinks it back
    //   (review of #2392: a 16-byte write past g_sbw_wide)
    else if (i < n && w[i].lo < hi) { w[i].lo = lo; if (hi > w[i].hi) w[i].hi = hi; at = i; }
    else { memmove(w + i + 1, w + i, sizeof *w * (size_t)(n - i)); w[i].lo = lo; w[i].hi = hi; n++; at = i; }
swallow:
    while (at + 1 < n && w[at + 1].lo < w[at].hi) {   // swallow the ranges it now reaches
        if (w[at + 1].hi > w[at].hi) w[at].hi = w[at + 1].hi;
        memmove(w + at + 1, w + at + 2, sizeof *w * (size_t)(n - at - 2)); n--; }
    *pn = n;
}
static void sbw_wide_add(uint64_t lo, uint64_t hi) { wide_add(g_sbw_wide, &g_nsbw_wide, SBW_WIDE, lo, hi); }
// DM_NVN_SBW_CAP=<pages>: a smaller page set than SBW_N (tests and frame replays reach the full set without a heavy scene); unset = SBW_N
static int sbw_cap(void) { static int v; if (!v) { const char *e = getenv("DM_NVN_SBW_CAP"); int c = e ? atoi(e) : 0; v = c > 0 && c < SBW_N ? c : SBW_N; if (v != SBW_N) MLOG("DM_NVN_SBW_CAP: storage-write page set capped at %d pages", v); } return v; }
static int sbw_slot(uint64_t pg, int add) {   // open addressing; −1 = not there (or no room to add)
    unsigned h = (unsigned)((pg * 0x9E3779B97F4A7C15ull) >> 50) & (SBW_N - 1);
    for (int i = 0; i < 64; i++, h = (h + 1) & (SBW_N - 1)) {
        if (g_sbwp[h].gen != g_pend_gen) { if (!add || g_nsbw >= sbw_cap()) return -1; g_sbwp[h].page = pg; g_sbwp[h].gen = g_pend_gen; g_sbwp[h].src = 0; g_sbw_list[g_nsbw++] = (uint16_t)h; return (int)h; }
        if (g_sbwp[h].page == pg) return (int)h; }
    return -1;
}
enum { SBW_GPU = 1, SBW_REPORT = 2 };
static uint32_t g_sbw_gen;   // bumped by every write noted that this submission's shadows must respect (a cached shadow made before it is checked again)
static uint64_t g_sbw_pages, g_sbw_wide_fb;   // pages walked by sbw_note (submit cost line, hle_nvn.c); writes the full page set sent to the wide list (log line)
// Ranges already noted whole in this submission (same start, size and source): noting one again changes no page and no shadow verdict, so it returns at once
//   and does not bump g_sbw_gen (10-31 Monster Hunter Rise: the same multi-MB writable storage buffer bound draw after draw walked ~280k pages a frame on the submit thread)
enum { SBW_MEMO = 64 };
static struct { uint64_t lo, n; uint32_t gen; uint8_t src; } g_sbw_memo[SBW_MEMO];
// A writable storage buffer whose size the game never gave (a binding of size 0, or an address kept in a uniform buffer): its bounds table says no clamp (len_fill), so the shader
//   can write from its address to the end of the Metal buffer that holds it, and no further. That is the range to note: it used to be noted as size 0, which sbw_note takes as
//   "too large to keep" and marks the whole submission over (g_sbw_over), so every later indexed geometry draw waited for the GPU and left its geometry run
//   (11-06 Donkey Kong: compute shaders 80c1f2f388617e69 / 1cc137863bec3f11 / c3de3d90f81ac8e0 bind such buffers with 59–320 KB left in theirs)
static uint64_t sbw_to_end(void *mb, uint64_t mo) { uint64_t len = mb ? (uint64_t)[(__bridge id<MTLBuffer>)mb length] : 0; return len > mo ? len - mo : 0; }
static void sbw_note(uint64_t lo, uint64_t n, int src) {
    unsigned m = (unsigned)(((lo ^ (n << 20)) * 0x9E3779B97F4A7C15ull) >> 58) & (SBW_MEMO - 1);
    if (n && g_sbw_memo[m].gen == g_pend_gen && g_sbw_memo[m].lo == lo && g_sbw_memo[m].n == n && (g_sbw_memo[m].src & src) == src) return;
    if (n > (uint64_t)SBW_PAGES << 12 && src == SBW_GPU) {   // a range of its own (see g_sbw_wide)
        int covered = 0;
        for (int i = 0; i < g_nsbw_wide; i++) if (g_sbw_wide[i].lo <= lo && lo + n <= g_sbw_wide[i].hi) { covered = 1; break; }
        if (!covered) { g_sbw_gen++; sbw_wide_add(lo, lo + n); }
        uint8_t had = g_sbw_memo[m].gen == g_pend_gen && g_sbw_memo[m].lo == lo && g_sbw_memo[m].n == n ? g_sbw_memo[m].src : 0;
        g_sbw_memo[m].lo = lo; g_sbw_memo[m].n = n; g_sbw_memo[m].gen = g_pend_gen; g_sbw_memo[m].src = (uint8_t)(had | src);
        return; }
    if (src == SBW_GPU) g_sbw_gen++;
    if (!n || n > (uint64_t)SBW_PAGES << 12) { if (src == SBW_GPU) g_sbw_over = 1; return; }   // a report too large to keep cannot happen (16 bytes)
    g_sbw_pages += ((lo + n - 1) >> 12) - (lo >> 12) + 1;
    for (uint64_t pg = lo >> 12; pg <= (lo + n - 1) >> 12; pg++) { int k = sbw_slot(pg, 1);
        // The page set is full (a platform action game binds a fresh ~15 KB writable storage buffer to most of its 7,000–8,400 draws: ~30k pages a submission against
        //   16,384 slots): the rest of this write goes to the wide list as a range (gw_commit and sbw_hits read it too) instead of marking the submission over, which made
        //   every geometry draw after it wait for the GPU (~2,000 waits a frame, 300–700 ms frames in bursts). A report (16 bytes, the host writes it after completion) still goes over
        if (k < 0) { if (src != SBW_GPU) { g_sbw_over = 1; return; }
            sbw_wide_add(pg << 12, lo + n);
            if (!(++g_sbw_wide_fb & (g_sbw_wide_fb - 1))) MLOG("storage writes: the page set (%d pages) was full, writes went to the range list instead (%llu so far, %llu ranges joined across a gap; %d ranges this submission)",
                sbw_cap(), (unsigned long long)g_sbw_wide_fb, (unsigned long long)g_sbw_joins, g_nsbw_wide);
            break; }
        g_sbwp[k].src |= (uint8_t)src; }
    uint8_t had = g_sbw_memo[m].gen == g_pend_gen && g_sbw_memo[m].lo == lo && g_sbw_memo[m].n == n ? g_sbw_memo[m].src : 0;
    g_sbw_memo[m].lo = lo; g_sbw_memo[m].n = n; g_sbw_memo[m].gen = g_pend_gen; g_sbw_memo[m].src = (uint8_t)(had | src);   // only after every page went in
}
static int sbw_hits(uint64_t lo, uint64_t hi) { for (int i = 0; i < g_nsbw_wide; i++) if (lo < g_sbw_wide[i].hi && g_sbw_wide[i].lo < hi) return 1;
    if (!g_nsbw) return 0; for (uint64_t pg = lo >> 12; pg <= (hi - 1) >> 12; pg++) { int k = sbw_slot(pg, 0); if (k >= 0 && (g_sbwp[k].src & SBW_GPU)) return 1; } return 0; }
static inline unsigned pend_bucket(uint64_t page) { return (unsigned)((page * 0x9E3779B97F4A7C15ull) >> (64 - PEND_HB_BITS)); }
static void pend_reset(void) { g_pend_min = UINT64_MAX; g_pend_max = 0; g_npend = g_pend_over = g_nupd = g_npnode = g_nwide = g_nsbw = g_sbw_over = g_nsbw_wide = g_npseg = g_pseg_over = g_npzero = 0; if (!++g_pend_gen) { memset(g_pend_hgen, 0, sizeof g_pend_hgen); memset(g_psp, 0, sizeof g_psp); memset(g_sbwp, 0, sizeof g_sbwp); memset(g_sbw_memo, 0, sizeof g_sbw_memo); g_pend_gen = 1; } }
static void vc_gpu_write(uint64_t dst, uint64_t n);   // kept index ranges under the written range are not trusted again (ix_range)
static void gpw_clear(uint64_t lo, uint64_t n);   // guest bytes the GPU wrote into memory itself are current again (see gpw_mark)
static int pend_add(uint64_t dst, uint64_t n, int kind) {
    vc_gpu_write(dst, n); gpw_clear(dst, n);
    if (g_pend_over) return -1;
    uint64_t p0 = dst >> 12, p1 = (dst + (n ? n : 1) - 1) >> 12; int narrow = p1 - p0 < PEND_SPAN;
    if (!pend_room(narrow ? (int)(p1 - p0 + 1) : 0)) { g_pend_over = 1; return -1; }
    int e = g_npend;
    if (narrow) {
        for (uint64_t pg = p0; pg <= p1; pg++) { unsigned b = pend_bucket(pg); int k = g_npnode++;
            g_pend_node[k].e = e; g_pend_node[k].next = g_pend_hgen[b] == g_pend_gen ? g_pend_head[b] : -1; g_pend_head[b] = k; g_pend_hgen[b] = g_pend_gen; }
        uint64_t end = dst + n;
        if (!n) { if (g_npzero < PZERO_MAX) g_pzero[g_npzero++] = e; else g_pseg_over = 1; }
        for (uint64_t pg = p0; pg <= p1 && n && !g_pseg_over; pg++) { uint64_t a0 = pg << 12; pseg_put(pg, (unsigned)((dst > a0 ? dst : a0) - a0), (unsigned)((end < a0 + 4096 ? end : a0 + 4096) - a0), e); } }
    else if (g_nwide < PEND_WIDE) g_pend_wide[g_nwide++] = e;
    else { g_pend_over = 1; return -1; }
    if (dst < g_pend_min) g_pend_min = dst;
    if (dst + n > g_pend_max) g_pend_max = dst + n;
    g_pend_lo[e] = dst; g_pend_hi[e] = dst + n; g_pend_kind[e] = (uint8_t)kind; g_pend_upd[e] = 0; return g_npend++;
}
// The newest queued write overlapping [a, a+n): its index, -1 for none, -2 when it cannot be told (overflow)
static int pend_index(uint64_t a, uint64_t n) {
    int best = -1; uint64_t p0 = a >> 12, p1 = (a + (n ? n : 1) - 1) >> 12;
    for (int i = 0; i < g_nwide; i++) { int e = g_pend_wide[i]; if (e > best && a < g_pend_hi[e] && a + n > g_pend_lo[e]) best = e; }
    if (p1 - p0 >= PEND_SPAN) { for (int e = g_npend - 1; e > best; e--) if (a < g_pend_hi[e] && a + n > g_pend_lo[e]) return e; return best; }
    if (!g_pseg_over && n) {   // by the per-page segments (see pseg_put); a zero-length lookup keeps the chain walk's exact test
        uint64_t end = a + n;
        for (int i = 0; i < g_npzero; i++) { int e = g_pzero[i]; if (e > best && a < g_pend_lo[e] && end > g_pend_lo[e]) best = e; }
        for (uint64_t pg = p0; pg <= p1; pg++) { int h = pseg_page(pg, 0); if (h < 0) continue;
            uint64_t a0 = pg << 12; unsigned lo = (unsigned)((a > a0 ? a : a0) - a0), hi = (unsigned)((end < a0 + 4096 ? end : a0 + 4096) - a0);
            const pseg *v = &g_pseg[g_psp[h].off]; int cnt = g_psp[h].n;
            for (int i = pseg_first(v, cnt, lo); i < cnt && v[i].lo < hi; i++) if (v[i].e > best) best = v[i].e; }
        return best;
    }
    for (uint64_t pg = p0; pg <= p1; pg++) { unsigned b = pend_bucket(pg); if (g_pend_hgen[b] != g_pend_gen) continue;
        for (int k = g_pend_head[b]; k >= 0 && g_pend_node[k].e > best; k = g_pend_node[k].next) { int e = g_pend_node[k].e; if (a < g_pend_hi[e] && a + n > g_pend_lo[e]) { best = e; break; } } }
    return best;
}
static inline int pend_last(uint64_t a, uint64_t n) {
    if (g_pend_over) return -2;
    if (a >= g_pend_max || a + n <= g_pend_min) return -1;
    return pend_index(a, n);
}
static int pend_hits(uint64_t a, uint64_t n) { return pend_last(a, n) != -1; }
// The n bytes at a as the last write queued in this submission leaves them, when that write is an inline update covering them all → 1; otherwise → 0 and *kind = what wrote them (0 = too many writes to tell)
static int pend_read(uint64_t a, uint64_t n, void *out, int *kind) {
    int e = pend_last(a, n); *kind = e >= 0 ? g_pend_kind[e] : 0;
    if (e < 0 || !g_pend_upd[e] || a < g_pend_lo[e] || a + n > g_pend_hi[e]) return 0;
    const upd_ent *u = &g_upd[g_pend_upd[e] - 1]; memcpy(out, (const uint8_t *)u->buf.contents + u->off + (a - u->lo), n); return 1;
}
typedef struct { uint64_t ser; uint16_t level, slice; } zskip_zero;
static zskip_zero g_zskip_zero[4096]; static int g_zskip_n, g_zskip_count;
static zskip_zero g_zskip_cand[8]; static uint8_t g_zskip_cand_ok[8];
static void zskip_clear(void);
static int tbdr_on(void);
static id g_cb;
static void main_barrier_reset(void);
static id<MTL4ComputeCommandEncoder> g_blit;
static NSMutableArray<dispatch_block_t> *g_commit_blocks;
// The uniform shadows taken once a shader with stores through loaded pointers has run (g_gml_on), each with the fence of the submission that took it: every shadow made or checked
// again after a GPU write was noted (ubp_get). A write log that shows a pool the prediction left out checks the shadows of its own submission and of the later ones encoded before
// it completed, the ones that relied on its writes (gml_read): the miss matters only if one of them covers a page the stores wrote (upstream reference implementation (MIT))
// A geometry run that took in draws whose pool-table writes were predicted (geo_runset_gsr, nvn_geometry.inc) adds the ranges its draws read and wrote, as it reordered them on that prediction
enum { GSR_N = 16384 };
static struct { uint64_t fence, lo, hi; } g_gsr[GSR_N]; static uint64_t g_gsr_n; static int g_gml_on;
static pthread_mutex_t g_gsr_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_alloc_fence[ALLOC_MAX]; static uint64_t g_alloc_waits, g_alloc_grown;
// The submissions of one frame share an allocator: Metal lets an allocator serve command buffers one after another and asks only that all of them are complete before its reset,
// which is what its fence, the last one's, says. So the pool holds an allocator per frame in flight, not per submission. The queue replays a guest submission in pieces, so a game
// makes many small ones a frame (Ocarina of Time 28-37): the pool's 8 ran out about once a frame and the submit thread waited for the GPU (real device: 1,600-7,500 waits a run).
// ALLOC_SHARE bounds an allocator's memory while no frame ends (a loading screen): after that many submissions the next takes another. Ported from nxnative (MIT)
static uint64_t g_alloc_frame, g_alloc_shared, g_alloc_shares; static int g_alloc_used;   // the current allocator: the frame it was taken in, the submissions it has served since its reset; submissions that shared one so far
int nvn_be_wait(uint64_t fence, uint64_t timeout_ns);
static int nvn_be_wait_ex(uint64_t fence, uint64_t timeout_ns, int strict);
static void up_flush(void);
// The upload batch belongs only to the submit thread (the thread that called nvn_be_sub_begin): the batch's encoder cannot be used across threads. Every entry point asserts current thread == submit thread,
// and on mismatch prints the stack and aborts on the spot - so that 'another thread touched the batch' is exposed deterministically on Mac too, not by timing (real iOS device stuck at the main menu: the present thread flushed the submit thread's batch via q_cb).
static pthread_t g_sub_thread; static _Atomic int g_sub_thread_set;
static int on_sub_thread(void) { return atomic_load(&g_sub_thread_set) && pthread_equal(pthread_self(), g_sub_thread); }
id<MTLLibrary> s2a_src_lib(id<MTLDevice> dev, NSString *src, MTLCompileOptions *o, NSError **e) {   // nvn_helper.h：直连层游戏着色器现编，在提交线程上的记进出图路计数
#if TARGET_OS_OSX
    NSString *kept = !dev || dev == g_dev ? par_lib_path(src, o) : nil; id<MTLLibrary> l = par_lib_get(kept);   // 上次编过的直接载入（pso_archive.h）
    if (l) return l;
    l = s2a_src_lib_counted(dev ?: g_dev, src, o, e, on_sub_thread(), "游戏着色器（提交线程上）");
    if (l && kept && par_write_in_place) par_lib_keep(kept, l);   // 预热 / 预先编译的线程：当场写（预先编译编完就退出）
    else if (l && kept) dispatch_async(s2a_qos_global(S2A_QOS_IO_BG), ^{ @autoreleasepool { par_lib_keep(kept, l); } });
    return l;
#else
    return s2a_src_lib_counted(dev ?: g_dev, src, o, e, on_sub_thread(), "游戏着色器（提交线程上）");
#endif
}
static void up_owner_check(const char *where) {
    if (!atomic_load(&g_sub_thread_set) || on_sub_thread()) return;
    char name[64] = ""; pthread_getname_np(pthread_self(), name, sizeof name);
    MLOG("【红】 upload batches belong to the submit thread only: %s called on thread '%s'", where, name);
    void *bt[32]; int n = backtrace(bt, 32); backtrace_symbols_fd(bt, n, 2);
    abort();
}
// Every command buffer created outside the replay / upload batch goes through this. On the submit thread: flush this batch's uploads first, so that commands that then read or write these textures are ordered after the uploads;
// other threads (the present thread etc.) creating a command buffer do not touch the batch: they do not read or write textures uploaded in this batch; commands that need these textures all come after this replay submission (the batch is flushed before it)
// Old-queue command buffers (readback / diagnostics / present; to be deleted once M4-4 and M4-5 are migrated away): uploads are already on the Metal 4 queue, and there is no ordering guarantee between the two queues -
// wait for the upload to complete after flushing it, and only then can the old queue read the upload result (nvn_be_read_texels waited first and flushed afterwards, the readback beat the upload, 4 failures on t_nvn upload content)
static void up_wait_zero(_Atomic int *v);
static id<MTLCommandBuffer> q_cb(void) { if (on_sub_thread()) { up_flush(); rec_drain(); up_wait_zero(&g_up_pending); } return cl_cb(g_q); }
static post_op *g_post; static int g_npost, g_postcap;
// One autorelease pool per submission: submissions run on a guest thread (long-lived, no run loop, never drains the implicit pool), so objects autoreleased in the Metal replay
// (command buffers, encoders, pass descriptors, etc.) are never released unless put in a pool. Measured on the character select screen of a real iOS device: the host heap grows by about 47 objects per frame, 0.22 MiB/s.
void *objc_autoreleasePoolPush(void); void objc_autoreleasePoolPop(void *);
static void *g_sub_pool;
static int tbdr_on(void);

static void wd_sub_begin(void), wd_sub_end(void), wd_release(uint64_t ser), wd_widen_rts(void), wd_widen_resolve_dst(const tex_t *src, const tex_t *dst);   // S2Arm widen glue (graphics/nvn/widen_glue.inc)
static void rs_rts(void), rs_flush(void);   // S2Arm internal resolution (nvn_rscale_ops.inc)
static _Atomic int g_fit_pillar;   // S2Arm full-screen check, the generic present layer's pillar kinds (nxgal_present_pillar): 1 = the widen core said the frame last handed to present is a 16:9 page kept centred with black bars, 2 = the widen core said its sides were drawn by widened content (black is the game's), 4 =the game draws wide itself (UI mode) and that frame was all 2D (wd_present); read by fit_* on the present thread
void mtl_fit_pillar(int kind) { atomic_store(&g_fit_pillar, kind); }   // nvn_mtl.h：GL 前端（gl_widen.inc gl_wd_present）上屏前设，同 widen_glue.inc wd_present
// S2Arm widen edge push: every vertex function of the B library reads float4 s2a_push at PUSH_SLOT (dm/gfx/tools/dmsh_build.py vs_push); each draw starts with it zero (unpushed)
// and the widen glue's wd_draw sets it for the draws the widen core pushes; bind_vbufs binds it
enum { PUSH_SLOT = 13 };   // = dmsh_build.py PUSH_SLOT; the geometry capture pass (nvn_geometry.inc) binds its own info at 13 after bind_vbufs
static float g_wd_push[4];
static int g_wd_inst, g_wd_vc;   // S2Arm widen: the current draw's instance / vertex (index) count for wd_draw (draw sets them; 0 = unknown, an indirect draw)
// g_sub_serial（提交序号）定义在池表那里（pool_reap 用；并行预编「每次提交只预测一次」也用它）
static uint64_t g_pkg_epoch;   // Packaged-texture check period: a new one at each submission and at each wait on another queue (OP_WAIT_SYNC); see tex_by_id view_ep
// Frame scratch generation: bumped when a submission starts (arena_begin) and when a segment of it is handed to the GPU (arena_cut). A cut segment's blocks are reused as soon as
//   the GPU is done with that segment, while the submission goes on (NvArena), so anything cached in the scratch is valid for one generation, not one submission: the uniform shadows
//   (ubp_get), the widen glue's rewritten copies and support copies, the internal-resolution support copies, the exact-size tables, the expanded buffer textures and vertex conversions,
//   and the indirect-draw conversions / masked multi-draw records. They were keyed by the submission, and after a cut a cache hit could hand out an address in a block already reused
static uint64_t g_arena_gen = 1;
static void ts_sub_begin(void);   // segment boundary timestamps (ts_on, before sub_cut)
static void gstex_sync_all(void);   // GPU 写的稀疏贴图（nvn_stex.inc 胶水，pkg_upload_ 之前）
static void sub_cut_begin(void);   // the segment draw count starts with the submission (before sub_cut)
static void dsnap_stale(void);   // #387 (with fb_prepare)
static void up_pool_trim(void);   // upload staging pool (with up_flush)
static void pool_age(void);   // below (with gmem_scan)
static int g_dsp_game_bar;
static uint32_t g_game_barrier;   // pending NVN barrier bits issued since the last draw pass began (enc_r_begin_pass)
static void gpu_land_eager(void);   // below (with gpu_land)
// 同局交替（S2A_PORT_ALT，見 s2a_port_sw.h）：提交開始時按當前幀號決定這一段是關還是開，換段時記一行，tools/port_ab.py alt 按這些行分段
static void port_alt_tick(void) {
    static int id = -2, seg, last = -1;
    if (id == -2) { const char *e = getenv("S2A_PORT_ALT"); id = e && *e ? s2a_port_alt_parse(e, &seg) : -1;
        if (e && *e && id < 0) MLOG("【紅】同局交替：S2A_PORT_ALT=%s 不能用（名字不在可交替的名單，或段長不在 60–3600）", e); }
    if (id < 0) return;
    unsigned long long f = atomic_load(&g_cur_frame); int v = s2a_port_alt_value(id, seg, f);
    if (v != last) { s2a_port_sw_set(id, v); last = v; MLOG("同局交替：%s=%d 幀 %llu", s2a_port_sw_tab[id].env, v, f); }
}
void nvn_be_sub_begin(void) {
    port_alt_tick();
    adhoc_drop();   // 上一次提交里地址兜底登记的池（addr_adhoc）
    dsnap_stale();   // #387: depth may change between submissions (CPU writes, other queues)
    mtl_init(); g_sub_serial++; hl_mutex_lock(&g_mu); pool_reap(0, 0); pool_age(); pthread_mutex_unlock(&g_mu); big_retire_flush(); g_pkg_epoch++;   // pool_reap：游戏已释放、回放用完的池；pool_age：久不取址的池出驻留集
    wd_sub_begin(); g_seg = 0; g_dsp_game_bar = 0; seg_clk_put(g_sclk); g_sclk = NULL; rc_retire(); g_rc_npend = 0; g_rc_skip = 0;
    up_pool_trim();   // the staging pool's idle blocks go 5 s after their last use, whether or not anything uploads again
    defer_drain();
    rh_trim();   // 回收贴图堆：等太久 / 超量的出驻留集
    defer_reset();
    void treg_sweep_gone(void); treg_sweep_gone();
    warm_claim();
    if (g_cb) MDIE("submit re-entered");
    g_sub_thread = pthread_self(); atomic_store(&g_sub_thread_set, 1);
    atomic_store(&g_last_commit_error, 0); g_handle_read_failed = 0;
    g_sub_pool = objc_autoreleasePoolPush();
    main_barrier_reset(); g_game_barrier = 0; g_cb = rec_cb_new();
    gpu_land_eager();   // GPU writes completed since: their content lands in guest memory (see gpu_land_eager)
    gstex_sync_all();   // GPU 写的稀疏贴图跟上上次提交以来本池的映射（nvn_stex.inc 胶水）
    // Do not wait for the GPU mid-frame (hot real device: with a fixed rotation of 3, when the GPU cannot keep up every frame blocks here, and the submit thread runs at low frequency after waking, instruction count −18% but CPU time +49%):
    // pick an allocator the GPU has finished with; if all are in use create a new one; only at the cap wait for the oldest one. How far ahead it runs is bounded by the wait where the game acquires the swapchain texture, same as the old interface.
    // Metal 3 has no allocators: every submission takes a fresh command buffer (m3_cb)
    if (!g_m3) {
        int alloc_i = -1; uint64_t done = g_done, alloc_frame = atomic_load(&g_cur_frame);
        int alloc_share = g_alloc_used && g_alloc_frame == alloc_frame && g_alloc_shared < ALLOC_SHARE;
        if (alloc_share) alloc_i = g_alloc_cur;
        for (int i = 0; alloc_i < 0 && i < g_alloc_n; i++) if (g_alloc_fence[i] <= done) { alloc_i = i; break; }
        if (alloc_i < 0 && g_alloc_n < ALLOC_MAX) { NSError *ae = nil; MTL4CommandAllocatorDescriptor *ad = [MTL4CommandAllocatorDescriptor new];
            g_alloc4[g_alloc_n] = [g_dev newCommandAllocatorWithDescriptor:ad error:&ae]; if (!g_alloc4[g_alloc_n]) MDIE("failed to create a new MTL4CommandAllocator: %s", ae.localizedDescription.UTF8String);
            alloc_i = g_alloc_n++; g_alloc_grown++; }
        if (alloc_i < 0) { alloc_i = 0; for (int i = 1; i < g_alloc_n; i++) if (g_alloc_fence[i] < g_alloc_fence[alloc_i]) alloc_i = i; g_alloc_waits++; nvn_be_wait_ex(g_alloc_fence[alloc_i], UINT64_MAX, 1); }   // strict: an allocator shared in a frame can hold an earlier main command buffer than its last (second-queue) fence, XQ2
        g_alloc_cur = alloc_i;
        if (alloc_share) { g_alloc_shared++; g_alloc_shares++; }
        else { [g_alloc4[alloc_i] reset]; g_alloc_frame = alloc_frame; g_alloc_shared = 1; g_alloc_used = 1; }
        [g_cb beginCommandBufferWithAllocator:g_alloc4[alloc_i]];
    }
    ts_sub_begin(); sub_cut_begin();
    g_commit_blocks = [NSMutableArray array];
    // The overflow buffer created when the previous submission ran out of slots (see g_vis_n >= VIS_SLOTS): retire it. It used to be just cleared here and stayed in the residency set for good (from d2r-mobile 2eb575877)
    if (g_vis && !vis_in_ring(g_vis)) defer_obj_release(g_vis);
    g_npost = 0; g_vis = nil; g_vis_n = 0; g_vis_cur = -1; pend_reset();
    zskip_clear(); g_zskip_count = 0;
    g_vis_ring_i = -1;   // its visibility buffer is taken by its first pass that counts samples (vis_take)
    void arena_begin(void); arena_begin();
}

static void rp_end(void);
// DM_NVN_PASSGPU_SERIAL=1 (for measurement): before creating each encoder on the main command buffer, encode 'signal n+1 → wait for signal n+1' - the signal is only raised once all prior work has completed,
// so the following encoder starts only after the previous one has fully finished; on TBDR passes no longer overlap in the pipeline, and the per-pass start-to-end span of DM_NVN_GPUPROF is that pass's exclusive time (the whole-frame total is inflated; look only at relative cost)
static void ser_gate(void) {
    static int on = -1; static id<MTLEvent> ev; static uint64_t n;
    if (on < 0) { on = getenv("DM_NVN_PASSGPU_SERIAL") != NULL; if (on) { ev = [g_dev newEvent]; MLOG("DM_NVN_PASSGPU_SERIAL: passes serialized (for measurement; times read high)"); } }
    if (!on) return;
    (void)ev; (void)n;
}
// Metal 4 conservative barriers (first version): a consumer barrier at the start of an encoder (all prior work → this encoder) and a producer barrier at the end (this encoder and earlier → later encoders).
// Only the one at the start is not enough: t_rt_range 'pass 1 → pass 2 → copy' read back black, and after adding the end barrier it is 19/19. Old-queue encoders (upload / diagnostics / present) do not go through these barriers.
static int g_pass_swrite;   // the open draw pass has shader writes (swrite_note)
static int g_pass_writes;   // the same with every writable binding: g_pass_swrite leaves out buffers reached through a uniform buffer or push constant and image pools
static void img_wr_upgrade(void); static int g_imwr_npend;   // textures bound to an image slot without the shader-write usage (img_wr_note), upgraded before the next pass or dispatch
static void img_fit_upgrade(void); static int g_imfit_npend;   // textures an image slot needs a format view of (img_fit), upgraded before the next draw pass opens
static int g_last_end_relaxed;   // the last encoder ended was a draw pass with the relaxed end barrier (nothing else since)
static uint64_t g_bar_skip, g_bar_full;            // draw entries without / with consumer (relaxed mode or proven full producer coverage)
static void gp_end(id e);
// Metal 3 (#278): the old encoders have no queue barriers. Every encoder of g_q3 waits for g_fence3 when it begins (m3_wait) and updates it when it ends (m4_end), so each one runs after
// the one before it, across command buffers too. The resources are tracked, but what shaders reach through argument buffers or GPU addresses is not, so tracking alone does not order them.
// Encoders of the old queue g_q (readbacks, diagnostics) end with a plain endEncoding: a fence orders only the encoders of one queue. relaxed: a draw pass begun without the consumer
// barrier (a draw pass after a draw pass, no barrier beyond fragment ordering between) waits before its fragment stage only, as on Metal 4 its vertex work may overlap the previous pass's fragments
// Metal 3 稀疏贴图（nvn_sparse_tex.inc，老式稀疏堆）：驻留集收不了这种堆（AGX 驱动 commit 崩），渲染 / 计算编码器要逐个 useHeap 才看得到（不然 GPU 缺页）。
//   活着的稀疏堆记在这里（弱引用，贴图一放堆就没），每个 Metal 3 编码器开头（m3_wait）声明一遍；blit 编码器没有 useHeap，也不需要
static NSHashTable<id<MTLHeap>> *g_sp_live_heaps; static pthread_mutex_t g_sp_live_mu = PTHREAD_MUTEX_INITIALIZER; static _Atomic int g_sp_live_any;
static void m3_use_sparse_heaps(id e, int render) {
    if (!atomic_load_explicit(&g_sp_live_any, memory_order_relaxed)) return;
    hl_mutex_lock(&g_sp_live_mu);
    NSArray<id<MTLHeap>> *hs = g_sp_live_heaps.allObjects;
    pthread_mutex_unlock(&g_sp_live_mu);
    NSUInteger n = MIN(hs.count, (NSUInteger)64); if (!n) return;
    __unsafe_unretained id<MTLHeap> arr[64]; for (NSUInteger i = 0; i < n; i++) arr[i] = hs[i];   // hs 持着引用到本函数结束
    if (render) [(id<MTLRenderCommandEncoder>)e useHeaps:arr count:n stages:MTLRenderStageVertex | MTLRenderStageFragment];
    else if ([e respondsToSelector:@selector(useHeaps:count:)]) [(id<MTLComputeCommandEncoder>)e useHeaps:arr count:n];
}
static inline void m3_wait(id e, int render, int relaxed) {
    if (render) [(id<MTLRenderCommandEncoder>)e waitForFence:g_fence3 beforeStages:relaxed ? (MTLRenderStageObject | MTLRenderStageMesh | MTLRenderStageFragment) : (MTLRenderStageObject | MTLRenderStageMesh | MTLRenderStageVertex)];
    else [(id<MTLBlitCommandEncoder>)e waitForFence:g_fence3];   // the compute encoder's selector is the same
    m3_use_sparse_heaps(e, render);
}
// Queue barriers without the main replay's profiling/fence state. Present
// encoders run on their own thread and must not change that state.
static inline void enc_queue_wait(id e, NSUInteger before) {   // these stages of e wait for everything earlier in the queue
    [(id<MTL4CommandEncoder>)e barrierAfterQueueStages:MTLStageAll beforeStages:before visibilityOptions:MTL4VisibilityOptionDevice];
}
static inline void enc_full_barrier_begin(id e) { enc_queue_wait(e, MTLStageAll); }
static inline void enc_full_barrier_end(id e) {
    [(id<MTL4CommandEncoder>)e barrierAfterStages:MTLStageAll beforeQueueStages:MTLStageAll visibilityOptions:MTL4VisibilityOptionDevice];
}
// A full producer covers later encoders in its queue. Only reuse that proof for
// the immediately following main encoder in this same CB: uploads and present
// have separate command buffers and can be submitted in a different order.
// Default off until same-package device comparisons qualify this candidate.
static __unsafe_unretained id g_bar_main_cb, g_bar_main_encoder;
static int g_bar_main_full;
static uint64_t g_bar_covered;
static int producer_cover_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_NVN_PRODUCER_COVER"); on = e && *e ? !strcmp(e, "1") : !TARGET_OS_IPHONE; }
    return on;
}
static void main_barrier_reset(void) { g_bar_main_cb = g_bar_main_encoder = nil; g_bar_main_full = 0; g_last_end_relaxed = 0; }
static int main_barrier_begin(id e, int relaxed) {
    int covered = 0;
    if (producer_cover_on()) {
        covered = g_bar_main_cb == g_cb && g_bar_main_full;
        g_bar_main_cb = g_cb; g_bar_main_encoder = e; g_bar_main_full = 0;
    }
    if (relaxed) return 0;
    if (covered) { g_bar_covered++; return 0; }
    enc_full_barrier_begin(e); return 1;
}
static inline void m4_end(id e) {
    gp_end(e);
    if (g_m3) {
        if ([e conformsToProtocol:@protocol(MTLRenderCommandEncoder)]) [(id<MTLRenderCommandEncoder>)e updateFence:g_fence3 afterStages:MTLRenderStageObject | MTLRenderStageMesh | MTLRenderStageVertex | MTLRenderStageFragment];
        else [(id<MTLBlitCommandEncoder>)e updateFence:g_fence3];
    } else if ([e conformsToProtocol:@protocol(MTL4CommandEncoder)]) {
        enc_full_barrier_end(e);
        if (producer_cover_on()) {
            if (g_bar_main_cb == g_cb && g_bar_main_encoder == e) { g_bar_main_encoder = nil; g_bar_main_full = 1; }
            else main_barrier_reset();   // A separate upload/readback cannot certify the main CB.
        }
    }
    [e endEncoding]; g_last_end_relaxed = 0;
}
// 一个命令缓冲同一时刻只能有一个编码器开着。拷贝与派发共用的 g_blit（Metal 4 是计算编码器）在新编码器开之前必须收尾：由三个开编码器的入口统一做，不靠各调用点
//   自己先收。11-01 异度3：DrawTransformFeedback 的计数换算（tfd_args）只收了渲染遍、没收 g_blit 就开计算编码器，两个编码器同时开着（校验层：Command buffer
//   already has an open command encoder），不开校验层时状态被写坏，到几何路径收尾 g_blit 才崩（SIGSEGV 0x84 ← performEndEncoding ← m4_end ← draw，帧号 3000–7000 不定）
static inline void enc_close_blit(void) { if (g_blit) { m4_end(g_blit); g_blit = nil; } }
// Draw passes are ordered by the game's own barriers (the only scheme since 12-03: the per-game draw_barriers key, DM_NVN_BARRIER and DM_NVN_BAR_FRAG_SKIP are gone). A draw pass ends with a
// barrier from its object, mesh, vertex and fragment stages to the object, mesh, fragment, compute and copy stages of later work, so the next pass's vertex work can overlap this pass's
// fragments (with full barriers every pass waited for the previous one to finish completely: about 350 passes a frame in 01007EF00011E000; an upstream reference (MIT) profile
// with this ordering halved the full barriers and took GPU time from 25 to 18 ms). The next draw pass adds the full consumer barrier when the game issued a barrier that needs more than
// fragment ordering since the last one (BAR_FRAG_ONLY_BITS below, from 40d24f6d6c), or when anything other than a draw pass ran in between (compute, copies and uploads keep their full
// barriers). Only vertex-stage reads of an earlier pass's results with no ORDER_PRIMITIVES barrier between change order (NVN does not promise them either)
void nvn_be_barrier_stats(uint64_t *skip, uint64_t *full) { *skip = g_bar_skip; *full = g_bar_full; }
uint64_t nvn_be_cut_count(void);
