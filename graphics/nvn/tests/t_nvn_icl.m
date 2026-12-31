// 间接绘制参数拷贝核 mdx_mask 的夹紧（#2320，graphics/nvn/gfx/nvn/nvn_mdx_msl.h）：在真 GPU 上跑这支核，逐字比输出。期望按核的规则手算，不跑宿主。
//   A Nintendo Switch Sports 现场的坏参数（索引数 22741334 × 实例数 22610265 > 2^28）→ 索引数夹成 0，计数 +1，记下任务号
//   B 索引数 1000、起始 100、索引缓冲只装得下 600 个 → 夹成 500
//   C 正常参数（612 × 1、缓冲装得下 1023 个）→ 原样，不计数
//   D 起始索引 700 已在缓冲外（装得下 600 个）→ 夹成 0
//   E 反证：同 A 但不夹（st 为空，DM_NVN_IND_CLAMP=0 的形态）→ 坏参数原样拷出（夹紧真的是这条规则做的，不是别处）
//   F 带计数的多重绘制、第 0 笔、计数 0 → 整条拷成 0（原 mdx_run 的掩码），不计数
//   G 不带索引（4 个字，3 × 1）→ 原样
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../gfx/nvn/nvn_mdx_msl.h"

typedef struct { uint64_t rec, cnt, out, st; uint32_t i, words, id, pad; uint64_t lim; } mjob;   // as k_mdx_msl's mjob (nvn_mtl.m mdx_emit_q)
_Static_assert(sizeof(mjob) == 56, "mjob 与核里的 struct mjob 同布局");

static int bad;
#define CK(c, ...) do { if (c) printf("✓ " __VA_ARGS__); else { printf("✗ " __VA_ARGS__); bad++; } printf("\n"); } while (0)

int main(void) {
    @autoreleasepool {
        id<MTLDevice> dev = MTLCreateSystemDefaultDevice();
        if (!dev) { printf("没有 Metal 设备，跳过\n"); return 0; }
        NSError *e = nil;
        id<MTLLibrary> lib = [dev newLibraryWithSource:@(k_mdx_msl) options:nil error:&e];
        id<MTLFunction> f = [lib newFunctionWithName:@"mdx_mask"];
        id<MTLComputePipelineState> ps = f ? [dev newComputePipelineStateWithFunction:f error:&e] : nil;
        if (!ps) { printf("✗ 编不过 mdx_mask：%s\n", e.localizedDescription.UTF8String); return 1; }
        enum { NJ = 7 };
        static const uint32_t rec[NJ][5] = {
            {22741334u, 22610265u, 22544732u, 22937947u, 22610265u},   // A
            {1000u, 1u, 100u, 0u, 0u},                                 // B
            {612u, 1u, 0u, 0u, 0u},                                    // C
            {10u, 1u, 700u, 0u, 0u},                                   // D
            {22741334u, 22610265u, 22544732u, 22937947u, 22610265u},   // E
            {9u, 1u, 0u, 0u, 0u},                                      // F
            {3u, 1u, 0u, 0u, 0u},                                      // G
        };
        id<MTLBuffer> rb = [dev newBufferWithBytes:rec length:sizeof rec options:MTLResourceStorageModeShared];
        id<MTLBuffer> ob = [dev newBufferWithLength:NJ * 32 options:MTLResourceStorageModeShared];
        id<MTLBuffer> sb = [dev newBufferWithLength:65 * 4 options:MTLResourceStorageModeShared];
        uint32_t zero = 0; id<MTLBuffer> cb = [dev newBufferWithBytes:&zero length:4 options:MTLResourceStorageModeShared];
        memset(ob.contents, 0xee, NJ * 32); memset(sb.contents, 0, 65 * 4);
        uint64_t r0 = rb.gpuAddress, o0 = ob.gpuAddress, s0 = sb.gpuAddress;
        mjob j[64] = {0};   // one threadgroup of 64, the rest padding (out 0)
        j[0] = (mjob){r0 + 0 * 20, 0, o0 + 0 * 32, s0, 0, 5, 7, 0, 0};
        j[1] = (mjob){r0 + 1 * 20, 0, o0 + 1 * 32, s0, 0, 5, 8, 0, 600};
        j[2] = (mjob){r0 + 2 * 20, 0, o0 + 2 * 32, s0, 0, 5, 9, 0, 1023};
        j[3] = (mjob){r0 + 3 * 20, 0, o0 + 3 * 32, s0, 0, 5, 10, 0, 600};
        j[4] = (mjob){r0 + 4 * 20, 0, o0 + 4 * 32, 0, 0, 5, 11, 0, 0};
        j[5] = (mjob){r0 + 5 * 20, cb.gpuAddress, o0 + 5 * 32, s0, 0, 5, 12, 0, 0};
        j[6] = (mjob){r0 + 6 * 20, 0, o0 + 6 * 32, s0, 0, 4, 13, 0, 0};
        id<MTLBuffer> jb = [dev newBufferWithBytes:j length:sizeof j options:MTLResourceStorageModeShared];
        id<MTLCommandQueue> q = [dev newCommandQueue]; id<MTLCommandBuffer> c = [q commandBuffer];
        id<MTLComputeCommandEncoder> ce = [c computeCommandEncoder];
        [ce setComputePipelineState:ps]; [ce setBuffer:jb offset:0 atIndex:0];
        [ce useResource:rb usage:MTLResourceUsageRead]; [ce useResource:cb usage:MTLResourceUsageRead];
        [ce useResource:ob usage:MTLResourceUsageWrite]; [ce useResource:sb usage:MTLResourceUsageRead | MTLResourceUsageWrite];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)];
        [ce endEncoding]; [c commit]; [c waitUntilCompleted];
        if (c.error) { printf("✗ 命令缓冲出错：%s\n", c.error.localizedDescription.UTF8String); return 1; }
        const uint32_t (*o)[8] = (const uint32_t (*)[8])ob.contents; const uint32_t *st = (const uint32_t *)sb.contents;
        CK(o[0][0] == 0 && o[0][1] == 22610265u && o[0][2] == 22544732u && o[0][3] == 22937947u && o[0][4] == 22610265u,
           "A 坏参数（2274 万 × 2261 万 > 2^28）：索引数夹成 0、其余照拷（实得 %u）", o[0][0]);
        CK(o[1][0] == 500 && o[1][2] == 100, "B 起始 100、缓冲装 600 个：索引数 1000 → 500（实得 %u）", o[1][0]);
        CK(!memcmp(o[2], rec[2], 20), "C 正常参数原样（实得 %u × %u）", o[2][0], o[2][1]);
        CK(o[3][0] == 0 && o[3][2] == 700, "D 起始 700 已在缓冲外：夹成 0（实得 %u）", o[3][0]);
        CK(o[4][0] == 22741334u && o[4][1] == 22610265u, "E 反证：不夹（st 空）时坏参数原样拷出（实得 %u × %u）", o[4][0], o[4][1]);
        CK(o[5][0] == 0 && o[5][1] == 0 && o[5][4] == 0, "F 计数 0 的多重绘制第 0 笔：整条拷成 0");
        CK(!memcmp(o[6], rec[6], 16) && o[6][4] == 0xeeeeeeeeu, "G 不带索引的 4 个字原样、第 5 个字不碰");
        uint32_t ids[3] = {st[1], st[2], st[3]}; int seen7 = 0, seen8 = 0, seen10 = 0;
        for (int k = 0; k < 3; k++) { seen7 |= ids[k] == 7; seen8 |= ids[k] == 8; seen10 |= ids[k] == 10; }
        CK(st[0] == 3 && seen7 && seen8 && seen10, "计数：夹了 A / B / D 三笔（实得 %u），记下的任务号 = {7, 8, 10}（实得 %u %u %u）；C / E / F / G 不计", st[0], ids[0], ids[1], ids[2]);
        // H：同一段多重绘制由 GPU 编成间接命令缓冲（icbx_encode）再整段执行：顶点着色器按 顶点号 + 32 × 实例号 计数，对着手算的次数比
        id<MTLLibrary> xl = [dev newLibraryWithSource:@(k_icbx_msl) options:nil error:&e];
        id<MTLFunction> xf = [xl newFunctionWithName:@"icbx_encode"]; id<MTLComputePipelineState> xp = xf ? [dev newComputePipelineStateWithFunction:xf error:&e] : nil;
        id<MTLLibrary> vl = [dev newLibraryWithSource:@"#include <metal_stdlib>\nusing namespace metal; vertex void v(uint i [[vertex_id]], uint n [[instance_id]], device atomic_uint *o [[buffer(0)]]) { atomic_fetch_add_explicit(&o[(i + 32 * n) & 255], 1u, memory_order_relaxed); }" options:nil error:&e];
        MTLRenderPipelineDescriptor *rd = [MTLRenderPipelineDescriptor new]; rd.vertexFunction = [vl newFunctionWithName:@"v"]; rd.rasterizationEnabled = NO; rd.supportIndirectCommandBuffers = YES;
        id<MTLRenderPipelineState> rp = rd.vertexFunction ? [dev newRenderPipelineStateWithDescriptor:rd error:&e] : nil;
        if (!xp || !rp) { printf("✗ H 编不过：%s\n", e.localizedDescription.UTF8String); return 1; }
        MTLIndirectCommandBufferDescriptor *xd = [MTLIndirectCommandBufferDescriptor new];
        xd.commandTypes = MTLIndirectCommandTypeDraw | MTLIndirectCommandTypeDrawIndexed; xd.inheritPipelineState = YES; xd.inheritBuffers = YES;
        id<MTLIndirectCommandBuffer> icb = [dev newIndirectCommandBufferWithDescriptor:xd maxCommandCount:64 options:MTLResourceStorageModePrivate];
        // 5 笔、计数 4：① 索引 {4,5,6} 基顶点 1；② 实例数 0（不画）；③ 起始 9、要 6 个、只剩 3 个（夹）；④ 从 0 起 3 个、基实例 2（实例号仍从基实例起）；⑤ 过了计数
        static const uint32_t xr[5][5] = {{3, 1, 0, 1, 0}, {3, 0, 0, 0, 0}, {6, 1, 9, 0, 0}, {3, 2, 0, 0, 2}, {3, 1, 0, 20, 0}};
        static const uint16_t xi[12] = {4, 5, 6, 0, 0, 0, 0, 0, 0, 11, 12, 13};
        typedef struct { uint64_t icb, rec, cnt, range, st, ib, lim, stride; uint32_t loc, max_n, prim, itype, id, pad; } xjob;
        _Static_assert(sizeof(xjob) == 88, "xjob 与核里的 struct xjob 同布局");
        uint32_t four = 4; id<MTLBuffer> xrb = [dev newBufferWithBytes:xr length:sizeof xr options:0], xib = [dev newBufferWithBytes:xi length:sizeof xi options:0], xcb = [dev newBufferWithBytes:&four length:4 options:0];
        id<MTLBuffer> xa = [dev newBufferWithLength:256 options:0], xs = [dev newBufferWithLength:260 options:0], xo = [dev newBufferWithLength:1024 options:0];
        *(xjob *)xa.contents = (xjob){icb.gpuResourceID._impl, xrb.gpuAddress, xcb.gpuAddress, xa.gpuAddress + 112, xs.gpuAddress, xib.gpuAddress, 12, 20, 7, 5, 4, 1, 33, 0};
        c = [q commandBuffer]; ce = [c computeCommandEncoder]; [ce setComputePipelineState:xp]; [ce setBuffer:xa offset:0 atIndex:0];
        [ce useResource:xrb usage:MTLResourceUsageRead]; [ce useResource:xcb usage:MTLResourceUsageRead]; [ce useResource:xib usage:MTLResourceUsageRead];
        [ce useResource:xs usage:MTLResourceUsageRead | MTLResourceUsageWrite]; [ce useResource:icb usage:MTLResourceUsageWrite];
        [ce dispatchThreadgroups:MTLSizeMake(1, 1, 1) threadsPerThreadgroup:MTLSizeMake(64, 1, 1)]; [ce endEncoding];
        MTLRenderPassDescriptor *pd = [MTLRenderPassDescriptor new]; pd.renderTargetWidth = pd.renderTargetHeight = 16; pd.defaultRasterSampleCount = 1;
        id<MTLRenderCommandEncoder> re = [c renderCommandEncoderWithDescriptor:pd]; [re setRenderPipelineState:rp]; [re setVertexBuffer:xo offset:0 atIndex:0];
        [re useResource:xib usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
        [re executeCommandsInBuffer:icb indirectBuffer:xa indirectBufferOffset:112]; [re endEncoding]; [c commit]; [c waitUntilCompleted];
        if (c.error) { printf("✗ H 命令缓冲出错：%s\n", c.error.localizedDescription.UTF8String); return 1; }
        const uint32_t *xg = (const uint32_t *)((const uint8_t *)xa.contents + 112), *xn = xo.contents, *xst = xs.contents;
        uint32_t want[256] = {0}; want[5]++; want[6]++; want[7]++; want[11]++; want[12]++; want[13]++;
        for (int n = 2; n < 4; n++) for (int i = 4; i < 7; i++) want[i + 32 * n]++;
        int same = 1; for (int i = 0; i < 256; i++) same &= !!xn[i] == !!want[i];   // 顶点着色器可能多跑（缓存失效），只比跑没跑到
        CK(xg[0] == 7 && xg[1] == 4, "H 执行范围 = {起点 7, 计数 4}（实得 %u, %u）", xg[0], xg[1]);
        CK(same, "H 整段执行画到的顶点 / 实例与逐笔的规则一致：实例数 0 与过了计数的不画、越界的索引夹掉");
        CK(xst[0] == 1 && xst[1] == 33, "H 夹了一笔（③），记任务号 33（实得 %u 笔、%u）", xst[0], xst[1]);
    }
    if (bad) printf("✗ t_nvn_icl：%d 项不符\n", bad); else printf("✓ t_nvn_icl：11 项全过（夹 A / B / D、原样 C / G、计数 0 整条拷 0 的 F、反证 E、计数与任务号；H 整段编成命令缓冲）\n");
    return bad ? 1 : 0;
}
