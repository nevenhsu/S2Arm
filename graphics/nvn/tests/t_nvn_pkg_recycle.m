// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 反覆重建的小張隨包貼圖重用回收堆（DM_NVN_PKG_RECYCLE，nvn_texture.inc pkg_recycled / pkg_churn_note）。期望按語義手寫：
//   每一輪：新物件、新序號、同形狀，上傳、核對內容、放掉
//   開：① 前兩輪照舊獨立分配（還不熱） ② 第三輪起放進堆 ③ 之後各輪重用同一塊堆，不再新建、不再有駐留集進出 ④ 每輪內容都是這一輪的（不是堆裡上一輪的）
//       ⑤ 有人還拿著舊貼圖時，新的一張不得用同一塊堆 ⑥ 超過 4 MiB 的不放
//   關：從頭到尾都獨立分配，內容一樣對
//   反證：pkg_churn_note 拿掉 → ② 紅；rh_place_cap 不掛 NvRecycledHeap → ③ 紅
#include "nvn_mtl_view.h"   // nvn_mtl.m 的聲明視圖（tools/nvn_mtl_view.py），鏈 $(NVN_MTL_VIEW_LIB)

static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int good_ = !!(c); failures += !good_; printf("%s ", good_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
enum { POOL = 4 << 20, TEX_OFF = (1 << 20) + 0x200, SIDE = 256 };
typedef struct { pool_t p; uint8_t *mem; int idx; } box;
static void make_pool(box *b) {
    REQUIRE(!posix_memalign((void **)&b->mem, 65536, POOL)); memset(b->mem, 0xAA, POOL);
    b->p = (pool_t){.magic = MAGIC('P', 'O', 'O', 'L'), .flags = NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED, .mem = b->mem, .size = POOL};
    nvn_be_pool_add(b->mem, POOL);
    b->idx = -1; for (int i = 0; i < g_npool; i++) if (g_pools[i].key == b->mem) b->idx = i;
    REQUIRE(b->idx >= 0);
}
static void make_tex(tex_t *t, box *b, uint32_t v) {
    memset(t, 0, sizeof *t); t->magic = MAGIC('T', 'E', 'X', 0); t->serial = nvn_new_serial();
    t->d = (nvn_texdesc){.target = NVN_TEXTURE_TARGET_2D, .format = NVN_FORMAT_RGBA8, .width = SIDE, .height = SIDE, .depth = 1, .levels = 1};
    t->pool = &b->p; t->off = TEX_OFF; t->mem = b->mem + TEX_OFF; nvn_tex_layout(&t->d, &t->L);
    REQUIRE(t->L.size >= (uint64_t)SIDE * SIDE * 4 && TEX_OFF + t->L.size + 0x200 <= POOL);
    for (uint64_t i = 0; i < t->L.size / 4; i++) ((uint32_t *)t->mem)[i] = v;   // 上传前写好：上传会给这段加写保护
    nvn_be_tex_init(t); nvn_be_tex_cpu_written(t);   // CPU 写过的块线性贴图：走随包上传（pkg_upload_）
}
static unsigned wrong_texels(id<MTLTexture> m, uint32_t v) {   // 旧式队列拷到共享缓冲读回
    static id<MTLCommandQueue> q; if (!q) q = [g_dev newCommandQueue];
    id<MTLBuffer> out = [g_dev newBufferWithLength:SIDE * SIDE * 4 options:MTLResourceStorageModeShared]; REQUIRE(out);
    id<MTLCommandBuffer> cb = [q commandBuffer]; id<MTLBlitCommandEncoder> e = [cb blitCommandEncoder];
    [e copyFromTexture:m sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(SIDE, SIDE, 1) toBuffer:out destinationOffset:0 destinationBytesPerRow:SIDE * 4 destinationBytesPerImage:SIDE * SIDE * 4];
    [e endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(cb.status == MTLCommandBufferStatusCompleted);
    unsigned n = 0; const uint32_t *w = out.contents; for (int i = 0; i < SIDE * SIDE; i++) n += w[i] != v;
    return n;
}
static void settle(void) { uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); nvn_be_drain(); nvn_be_sub_begin(); }
static NvPkg *upload(tex_t *t) {   // 生產的建法（tex_mtl_ 裡的 NvPkg），只是不進序號表：什麼時候放掉由這裡決定
    NvPkg *pk = [NvPkg new]; pk->tex = pkg_upload(t, &pk->stamp, nil, &pk->ph, &pk->nph, 0, 0); REQUIRE(pk->tex); settle(); return pk;
}
int main(void) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0); alarm(120);
        mtl_init();
        const char *e = getenv("DM_NVN_PKG_RECYCLE"); int on = e && !strcmp(e, "1");
        printf("DEVICE %s backend=Metal%d on=%d\n", g_dev.name.UTF8String, g_m3 ? 3 : 4, on);
        nvn_be_sub_begin();
        static box P; static tex_t t; make_pool(&P);
        enum { ROUNDS = 8 }; uint64_t made2 = 0; __weak id<MTLHeap> first = nil;
        for (int r = 0; r < ROUNDS; r++) {
            {   // 不另開 autoreleasepool：提交自己開、關一個（nvn_be_sub_begin / commit），套在外面會交錯
                uint32_t v = 0x01010101u * (uint32_t)(r + 1); make_tex(&t, &P, v);
                NvPkg *pk = upload(&t); unsigned bad = wrong_texels(pk->tex, v); id<MTLHeap> h = pk->tex.heap;
                CHECK(!bad, "④ 第 %d 輪內容：%u 個紋素不對", r, bad);
                if (!on || r < 2) CHECK(!h, "%s 第 %d 輪獨立分配", on ? "①" : "關：", r);
                else CHECK(h != nil, "② 第 %d 輪在回收堆裡", r);
                if (on && r == 2) { first = h; made2 = g_rh_made; }
                if (on && r > 2) CHECK(h == first && g_rh_made == made2, "③ 第 %d 輪重用同一塊堆（新建 %llu，期望 %llu）", r, (unsigned long long)g_rh_made, (unsigned long long)made2);
                pk = nil;
            }
            settle();
        }
        if (on) {
            make_tex(&t, &P, 0xA1A1A1A1u); NvPkg *a = upload(&t); id<MTLTexture> held = a->tex; a = nil; settle();
            make_tex(&t, &P, 0xB2B2B2B2u); NvPkg *b = upload(&t);
            CHECK(b->tex.heap != held.heap, "⑤ 舊的還有人拿著：新的一張在別處");
            CHECK(!wrong_texels(held, 0xA1A1A1A1u) && !wrong_texels(b->tex, 0xB2B2B2B2u), "⑤ 兩張內容都對");
            MTLTextureDescriptor *d = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:2048 height:2048 mipmapped:NO]; d.storageMode = MTLStorageModePrivate;
            CHECK(!rh_place_cap(d, PKG_RH_MAX, 1), "⑥ 16 MiB 的不放");
        }
        printf("%s t_nvn_pkg_recycle: %u checks %u failures, backend Metal%d\n", failures ? "✗" : "✓", checks, failures, g_m3 ? 3 : 4);
        return failures != 0;
    }
}
