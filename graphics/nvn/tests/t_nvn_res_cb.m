// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 駐留集由命令緩衝指名（DM_NVN_RES_CB，nvn_mtl.m res_name / cb_end / cl_cb；做法參考 nxnative 83a74d7dd，MIT）。在真的 Metal 類別上掛鉤數呼叫，期望按語義手寫：
//   開（Metal 4）：① g_res 和圖層的集合一次都沒掛到佇列上 ② 每個 Metal 4 命令緩衝結束時、每個 g_q 的命令緩衝提交時，都已指名 g_res
//                 ③ 交給畫布的命令緩衝也指名了圖層的集合（走補幀那條上屏路徑；present_now 要有前台圖層，這裡只由 tests/nvn_src_test.py 查原文）
//                 ④ 統計行有指名讀數
//   關，或 Metal 3：g_res 照舊掛在佇列上（至少兩條），沒有一個命令緩衝指名，統計行也不提
//   兩種都查：清色再拷回的像素對、沒有命令緩衝報錯
//   反證：cb_end 裡拿掉 res_name → ② 紅；fi_commit 改傳 nil → ③ 紅；res_attach 不看開關 → ① 紅
#include "nvn_mtl_view.h"   // nvn_mtl.m 的聲明視圖（tools/nvn_mtl_view.py），鏈 $(NVN_MTL_VIEW_LIB)
#include <objc/runtime.h>

static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int good_ = !!(c); failures += !good_; printf("%s ", good_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

enum { NAMED_RES = 1, NAMED_LAYER = 2 };
static _Atomic int n_attach, n_attach_layer, n_name, n_end, n_end_bare, n_end_layer, n_classic, n_classic_bare;
static __strong id g_layer_set;   // 補幀用的圖層的駐留集
static char k_flags;
static int flags_of(id cb) { return [objc_getAssociatedObject(cb, &k_flags) intValue]; }
static void flags_set(id cb, int v) { objc_setAssociatedObject(cb, &k_flags, @(v), OBJC_ASSOCIATION_RETAIN); }

// 換掉 obj 的類別上 sel 的實作；同一個 Method 只換一次（新舊佇列可能共用父類別的實作）。mk 收原實作、回新的 block
static Method g_hooked[16]; static int g_nhooked;
static void hook(id obj, SEL sel, id (^mk)(IMP old)) {
    Method m = class_getInstanceMethod(object_getClass(obj), sel); REQUIRE(m);
    for (int i = 0; i < g_nhooked; i++) if (g_hooked[i] == m) return;
    REQUIRE(g_nhooked < 16); g_hooked[g_nhooked++] = m;
    method_setImplementation(m, imp_implementationWithBlock(mk(method_getImplementation(m))));
}
static void hook_attach(id q) {
    hook(q, @selector(addResidencySet:), ^id(IMP old) { return ^(id me, id set) {
        if (set == (id)g_res) atomic_fetch_add(&n_attach, 1);
        if (set && set == g_layer_set) atomic_fetch_add(&n_attach_layer, 1);
        ((void (*)(id, SEL, id))old)(me, @selector(addResidencySet:), set); }; });
}
static void hook_name(id cb) {
    hook(cb, @selector(useResidencySet:), ^id(IMP old) { return ^(id me, id set) {
        if (set == (id)g_res) atomic_fetch_add(&n_name, 1);
        flags_set(me, flags_of(me) | (set == (id)g_res ? NAMED_RES : 0) | (set && set == g_layer_set ? NAMED_LAYER : 0));
        ((void (*)(id, SEL, id))old)(me, @selector(useResidencySet:), set); }; });
}
static void hooks_install(void) {   // 在 mtl_init 之前：佇列一建好就會掛集合
    id<MTLDevice> dev = MTLCreateSystemDefaultDevice(); REQUIRE(dev);
    id<MTLCommandQueue> q = [dev newCommandQueue]; id<MTLCommandBuffer> cb = [q commandBuffer];
    hook_attach(q); hook_name(cb);
    hook(cb, @selector(commit), ^id(IMP old) { return ^(id<MTLCommandBuffer> me) {
        if (g_q && me.commandQueue == g_q) { atomic_fetch_add(&n_classic, 1); if (!(flags_of(me) & NAMED_RES)) atomic_fetch_add(&n_classic_bare, 1); }
        ((void (*)(id, SEL))old)(me, @selector(commit)); }; });
    if (@available(macOS 26.0, iOS 26.0, *)) if ([dev supportsFamily:MTLGPUFamilyMetal4]) {
        id<MTL4CommandQueue> q4 = [dev newMTL4CommandQueue]; id<MTL4CommandBuffer> cb4 = [dev newCommandBuffer]; REQUIRE(q4 && cb4);
        hook_attach(q4); hook_name(cb4);
        hook(cb4, @selector(beginCommandBufferWithAllocator:), ^id(IMP old) { return ^(id me, id alloc) {
            flags_set(me, 0); ((void (*)(id, SEL, id))old)(me, @selector(beginCommandBufferWithAllocator:), alloc); }; });
        hook(cb4, @selector(endCommandBuffer), ^id(IMP old) { return ^(id me) {
            int f = flags_of(me); atomic_fetch_add(&n_end, 1);
            if (!(f & NAMED_RES)) atomic_fetch_add(&n_end_bare, 1);
            if (f & NAMED_LAYER) atomic_fetch_add(&n_end_layer, 1);
            ((void (*)(id, SEL))old)(me, @selector(endCommandBuffer)); }; });
    }
}

enum { POOL = 4 << 20, ROUNDS = 8, W = 64, H = 64, FRAMES = 4 };
static float want(int r, int c) { return c == 3 ? 1.0f : (float)((r * (c + 1)) % 3 + 1) * 0.25f; }

static void draw_rounds(void) {
    uint8_t *memory = NULL; REQUIRE(!posix_memalign((void **)&memory, 65536, POOL)); memset(memory, 0, POOL);
    pool_t *pool = calloc(1, sizeof *pool); REQUIRE(pool);
    *pool = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = memory, .size = POOL};
    nvn_be_pool_add(memory, POOL);
    static tex_t t; t.magic = MAGIC('T', 'E', 'X', 0); t.serial = nvn_new_serial();
    t.d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA16F, .width = W, .height = H, .depth = 1, .levels = 1};
    t.pool = pool; t.off = 0; t.mem = memory; nvn_tex_layout(&t.d, &t.L); nvn_be_tex_init(&t); REQUIRE(t.L.size && t.L.size <= POOL);
    id<MTLBuffer> back = [g_dev newBufferWithLength:ROUNDS * 256 options:MTLResourceStorageModeShared]; REQUIRE(back); res_add(back);
    uint64_t fence = 0;
    for (int r = 0; r < ROUNDS; r++) {
        nvn_be_sub_begin();
        p_clear_tex c; memset(&c, 0, sizeof c);
        c.tex = &t; c.value_type = CLEAR_TEX_FLOAT; c.mask = 0xf; c.r = (NVNcopyRegion){0, 0, 0, W, H, 1};
        for (int k = 0; k < 4; k++) c.c.f[k] = want(r, k);
        clear_tex(&c);
        [blit() copyFromTexture:tex_mtl(&t) sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(W / 2, H / 2, 0) sourceSize:MTLSizeMake(1, 1, 1)
                       toBuffer:back destinationOffset:(NSUInteger)r * 256 destinationBytesPerRow:256 destinationBytesPerImage:256];
        enc_close_blit();
        fence = nvn_be_sub_commit();
    }
    REQUIRE(nvn_be_wait(fence, 20000000000ull));
    for (int r = 0; r < ROUNDS; r++) {
        const __fp16 *p = (const __fp16 *)((const uint8_t *)back.contents + r * 256); int ok = 1;
        for (int k = 0; k < 3; k++) ok &= fabsf((float)p[k] - want(r, k)) < 0.01f;
        CHECK(ok, "第 %d 輪讀回 %.3f %.3f %.3f，期望 %.3f %.3f %.3f", r, (float)p[0], (float)p[1], (float)p[2], want(r, 0), want(r, 1), want(r, 2));
    }
}
// 補幀路徑：屏外圖層，每幀至少有一個命令緩衝畫進畫布。回交出的幀數（0 = 這台機器不補幀）
API_AVAILABLE(macos(26.0), ios(26.0)) static int present_frames(int named) {
    setenv("DM_PRESENT_FI", "1", 1); g_fi_state = -1; s2a_fi_set_live(1);
    CAMetalLayer *l = [CAMetalLayer layer]; l.device = g_dev; l.pixelFormat = MTLPixelFormatBGRA8Unorm; l.drawableSize = CGSizeMake(640, 360); l.framebufferOnly = NO;
    g_layer_set = l.residencySet; REQUIRE(g_layer_set);
    if (!named) [g_q4 addResidencySet:l.residencySet];   // 開關關著時由 present_now 掛，這裡沒走它
    if (!fi_wanted()) return 0;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:640 height:360 mipmapped:NO];
    td.usage = MTLTextureUsageShaderRead; td.storageMode = MTLStorageModeShared;
    id<MTLTexture> src = [g_dev newTextureWithDescriptor:td]; REQUIRE(src); res_add(src); res_commit();
    int n = 0;
    for (; n < FRAMES; n++) { if (fi_frame(src, NULL, l, 1.0 / 30, 1000 + n) < 0) break; usleep(33000); }
    for (int w = 0; n && w < 3000; w++) { pthread_mutex_lock(&g_pq_mu); int done = g_pq_done >= 1000u + n - 1; pthread_mutex_unlock(&g_pq_mu); if (done) break; usleep(10000); }
    return n;
}

int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(120);
        setenv("DM_PSO_MANIFEST", "off", 1); setenv("DM_PSO_ARCHIVE", "0", 1);
        hooks_install();
        mtl_init();
        const char *e = getenv("DM_NVN_RES_CB"); int named = e && !strcmp(e, "1") && !g_m3;
        printf("DEVICE %s backend=Metal%d named=%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4, named);
        char s[1400]; nvn_be_res_stats(s, sizeof s);   // 清掉初始化時的窗口
        draw_rounds();
        nvn_be_drain();   // 舊佇列（g_q）上的命令緩衝
        int frames = 0;
        if (@available(macOS 26.0, iOS 26.0, *)) if (!g_m3) frames = present_frames(named);
        nvn_be_drain();
        nvn_be_res_stats(s, sizeof s);
        CHECK(!mtl_last_commit_error(), "沒有命令緩衝報錯");
        CHECK(atomic_load(&n_classic) >= 1, "g_q 上提交 %d 個命令緩衝（至少 1）", atomic_load(&n_classic));
        if (!g_m3) CHECK(atomic_load(&n_end) >= ROUNDS, "結束 %d 個 Metal 4 命令緩衝（至少 %d）", atomic_load(&n_end), ROUNDS);
        if (named) {
            CHECK(!atomic_load(&n_attach) && !atomic_load(&n_attach_layer), "① 掛到佇列上：g_res %d 次、圖層的集合 %d 次（期望都是 0）", atomic_load(&n_attach), atomic_load(&n_attach_layer));
            CHECK(!atomic_load(&n_end_bare) && !atomic_load(&n_classic_bare), "② 沒指名 g_res 的命令緩衝：Metal 4 %d 個、g_q %d 個（期望都是 0）", atomic_load(&n_end_bare), atomic_load(&n_classic_bare));
            if (frames) CHECK(atomic_load(&n_end_layer) >= frames, "③ 指名圖層集合的命令緩衝 %d 個（至少 %d 幀）", atomic_load(&n_end_layer), frames);
            else printf("SKIP ③ 這台機器不補幀\n");
            CHECK(strstr(s, "named on ") != NULL, "④ 統計行有指名讀數：%s", s);
        } else {
            CHECK(atomic_load(&n_attach) >= 2, "g_res 掛在 %d 條佇列上（至少 2）", atomic_load(&n_attach));
            CHECK(!atomic_load(&n_name) && !strstr(s, "named on "), "指名 %d 次（期望 0），統計行不提", atomic_load(&n_name));
        }
        printf("%s t_nvn_res_cb: %u checks %u failures, backend Metal%d\n", failures ? "✗" : "✓", checks, failures, g_m3 ? 3 : 4);
        return failures != 0;
    }
}
