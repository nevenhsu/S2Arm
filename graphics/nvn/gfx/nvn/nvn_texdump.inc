// Diagnostic DM_NVN_TEXDUMP: color targets of chosen frames written to files.
//   Part of nvn_mtl.m (one translation unit: its file-level state is shared)
// ---------- DM_NVN_TEXDUMP=frame[,frame...]:path (%d remains "serial*100+layer*10+mip level"): save each selected guest frame's color targets ----------
// Diagnostic: before the first render pass of the next frame is opened, wait for the GPU to finish, then draw each one (the mip level used by that frame) by full-screen sampling into RGBA8 and save as PNG (float formats are clamped to [0,1])
static long g_td_frame = -2; static const char *g_td_path; static NSMutableArray *g_td_list; static int g_td_done;
static char *g_td_owned_path;
static NSIndexSet *g_td_frames;   // only the explicit comma-list mode; sorted and deduplicated
static NSMutableArray *g_td_3d;   // 3D textures sampled in the selected frame: @[texture, serial] (at most 16; saved by td_dump as slice atlases)
static void td_note_3d(id<MTLTexture> t, uint64_t ser) {
    if (g_td_done || (long)atomic_load(&g_cur_frame) != g_td_frame) return;
    if (!g_td_3d) g_td_3d = [NSMutableArray array];
    if (g_td_3d.count >= 16) return;
    for (NSArray *e in g_td_3d) if ([e[1] unsignedLongLongValue] == ser) return;
    [g_td_3d addObject:@[t.parentTexture && t.parentTexture.textureType == MTLTextureType3D ? t.parentTexture : t, @(ser)]];
}
// 诊断局（DM_NVN_TEXDUMP）选中的那一帧采样到的块压缩（BC）2D 贴图：第 0 级缩到 ≤512 存图，并逐张记来历（池 / 偏移 / 块高 / 打包与否）。
//   #2181 火影第二局起场地条纹：原先只存渲染目标，分不清「贴图内容本身坏了（上传 / 跨局复用）」还是「内容对、采样错了」。
//   最多 16 张、按边长从大到小留（场地贴图大），总量照诊断包的 diagrun 上限走（每张 ≤512×512 PNG）
static NSMutableArray *g_td_bc;   // @[texture, serial, 边长, 来历文字]
static void td_note_bc(id<MTLTexture> t, const tex_t *tt) {
    if (g_td_done || (long)atomic_load(&g_cur_frame) != g_td_frame || !tt) return;
    if (!g_td_bc) g_td_bc = [NSMutableArray array];
    uint64_t ser = tt->serial; for (NSArray *e in g_td_bc) if ([e[1] unsignedLongLongValue] == ser) return;
    NSUInteger edge = MAX(tt->d.width, tt->d.height);
    if (g_td_bc.count >= 16) { NSUInteger mi = 0; for (NSUInteger i = 1; i < g_td_bc.count; i++) if ([g_td_bc[i][2] unsignedIntegerValue] < [g_td_bc[mi][2] unsignedIntegerValue]) mi = i;
        if ([g_td_bc[mi][2] unsignedIntegerValue] >= edge) return; [g_td_bc removeObjectAtIndex:mi]; }
    id o = serial_get(ser); int pkg = [o isKindOfClass:[NvPkg class]];
    char info[256]; snprintf(info, sizeof info, "NVN 格式 %#x %ux%ux%u 级 %u 池 %p+%#llx 块高 log2 %u 块深 log2 %u 打包布局 %d 标志 %#x %s", tt->d.format, tt->d.width, tt->d.height, tt->d.depth, tt->d.levels,
             (const void *)tt->pool, (unsigned long long)tt->off, tt->L.tileH, tt->L.tileD, tt->d.pkg_layout, (unsigned)tt->d.flags, pkg ? "打包贴图（游戏数据）" : "按存储共享");
    [g_td_bc addObject:@[t.parentTexture ? t.parentTexture : t, @(ser), @(edge), @(info)]];
}
static void td_dump(void);
static void td_path(char *path, size_t n, int index) {
    if (!g_td_frames) { snprintf(path, n, g_td_path, index); return; }   // legacy single-frame / size filenames
    char base[1024]; if (snprintf(base, sizeof base, g_td_path, index) >= (int)sizeof base) MDIE("TEXDUMP output path is too long");
    const char *dot = strrchr(base, '.'), *slash = strrchr(base, '/');
    if (dot && slash && dot < slash) dot = NULL;
    int prefix = (int)(dot ? dot - base : strlen(base));
    if (snprintf(path, n, "%.*s_f%ld%s", prefix, base, g_td_frame, dot ? dot : "") >= (int)n) MDIE("TEXDUMP output path is too long");
}
static void td_clear(int pending_gpu) {
    // Only entries with a pass index own a diagnostic copy. Game attachments stay resident.
    for (NSArray *e in g_td_list) if (e.count > 4) { if (pending_gpu) defer_obj_release(e[0]); else res_remove(e[0]); }
    [g_td_list removeAllObjects];
    [g_td_3d removeAllObjects];   // 3D textures are the game's own (no copy): just forget them
    [g_td_bc removeAllObjects];   // 同上：BC 贴图是游戏自己的
}
// DM_NVN_TEXDUMP=size=WxH:path instead picks the frame by content: the first frame that opens a render pass whose first color attachment level is WxH (for one-off work whose frame differs between runs)
static unsigned g_td_w, g_td_h;
void td_note(MTL4RenderPassDescriptor *pd, NSUInteger nc) {
    // 输出路径经 nvn_diag_path：相对路径落文档根（iOS 重装换容器 UUID，绝对路径给不准；12-17 #2696 一局诊断图全写失败）
    if (g_td_frame == -2) { const char *e = getenv("DM_NVN_TEXDUMP"), *c = e ? strchr(e, ':') : NULL; g_td_frame = c ? atol(e) : -1; static char td_buf[1200]; g_td_path = c ? nvn_diag_path(c + 1, td_buf, sizeof td_buf) : NULL; g_td_list = [NSMutableArray array];
        if (c && !strncmp(e, "size=", 5) && sscanf(e + 5, "%ux%u", &g_td_w, &g_td_h) == 2) g_td_frame = LONG_MAX;
        else if (c && memchr(e, ',', (size_t)(c - e))) {
            NSMutableIndexSet *frames = [NSMutableIndexSet indexSet];
            for (const char *q = e; q < c;) {
                char *end; errno = 0; long f = strtol(q, &end, 10);
                if (*q < '0' || *q > '9' || errno || f < 0 || f == LONG_MAX || end > c || (end != c && (*end != ',' || end + 1 == c))) MDIE("invalid DM_NVN_TEXDUMP frame list: %s", e);
                [frames addIndex:(NSUInteger)f]; q = end == c ? c : end + 1;
            }
            if (!frames.count || !c[1]) MDIE("invalid DM_NVN_TEXDUMP frame list: %s", e);
            g_td_frames = frames; g_td_frame = (long)frames.firstIndex;
        } }
    if (g_td_frame < 0 || g_td_done) return;
    long f = (long)atomic_load(&g_cur_frame);
    if (g_td_frame == LONG_MAX) { id<MTLTexture> t0 = nc ? pd.colorAttachments[0].texture : nil; NSUInteger lv = pd.colorAttachments[0].level;
        if (t0 && MAX(t0.width >> lv, 1ul) == g_td_w && MAX(t0.height >> lv, 1ul) == g_td_h) { g_td_frame = f; MLOG("[texdump] first %ux%u render target at frame %ld: dumping this frame", g_td_w, g_td_h, f); } }
    while (f > g_td_frame) {
        td_dump();
        NSUInteger next = g_td_frames ? [g_td_frames indexGreaterThanIndex:(NSUInteger)g_td_frame] : NSNotFound;
        if (next == NSNotFound) return;
        g_td_frame = (long)next; g_td_done = 0;   // adjacent selected frames start collecting in this same td_note call
    }
    if (f != g_td_frame) return;
    for (NSUInteger i = 0; i < nc && i < 8; i++) {
        id<MTLTexture> t = pd.colorAttachments[i].texture; if (!t) continue;
        uint64_t ser = i < (NSUInteger)R.rt.n && R.rt.color[i] ? R.rt.color[i]->serial : 0;
        NSUInteger lv = pd.colorAttachments[i].level, sl = t.textureType == MTLTextureType2DArray ? pd.colorAttachments[i].slice : 0;
        BOOL seen = NO; for (NSArray *e in g_td_list) if (e.count < 5 && [e[1] unsignedLongLongValue] == ser && [e[2] unsignedIntegerValue] == lv && [e[3] unsignedIntegerValue] == sl) seen = YES;
        if (!seen) [g_td_list addObject:@[t, @(ser), @(lv), @(sl)]];
    }
}
void dm_gfx_texdump_next(const char *path) {
    if (g_td_frame == -2) td_note(nil, 0);   // read DM_NVN_TEXDUMP first, so it does not override the request
    // Render replay thread, like td_note/ts_after. A replaced copy may still be in the current submission; retire it without waiting here.
    rp_end();   // finish any selected pass's snapshot before discarding the old collection
    td_clear(1);
    free(g_td_owned_path); g_td_owned_path = strdup(path);
    if (!g_td_owned_path) MDIE("TEXDUMP output path allocation failed");
    g_td_path = g_td_owned_path; g_td_list = [NSMutableArray array]; g_td_frames = nil; g_td_done = 0; g_td_frame = (long)atomic_load(&g_cur_frame) + 1;
}
static void td_dump(void) {
    g_td_done = 1;
    rp_end(); if (g_blit) { enc_b_end(g_blit); g_blit = nil; }
    mtl_finish_gpu();
    static id<MTLRenderPipelineState> ps, ps_i[2], ps_3d[3]; static id<MTLSamplerState> sp;
    if (!ps) {
        static const char *src_msl =
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 p [[position]]; float2 uv; };\n"
            "vertex V vs(uint id [[vertex_id]]) { float2 uv = float2((id << 1) & 2, id & 2); V o; o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = uv; return o; }\n"
            "fragment float4 fs(V in [[stage_in]], texture2d<float> t [[texture(0)]], sampler s [[sampler(0)]]) { float4 c = t.sample(s, in.uv); return float4(c.rgb, 1); }\n";
        NSError *e = nil; id<MTLLibrary> lib = [g_dev newLibraryWithSource:@(src_msl) options:nil error:&e];
        MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
        d.vertexFunction = [lib newFunctionWithName:@"vs"]; d.fragmentFunction = [lib newFunctionWithName:@"fs"];
        d.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
        ps = [g_dev newRenderPipelineStateWithDescriptor:d error:&e];
        MTLSamplerDescriptor *sd = [MTLSamplerDescriptor new]; sp = [g_dev newSamplerStateWithDescriptor:sd];
        if (!ps) { MLOG("【红】 TEXDUMP pipeline failed %s", e.localizedDescription.UTF8String); td_clear(0); return; }
        // Integer targets (G-buffer normals / material IDs): a float view reads them as undefined (shows black); read the integer and show 0-255 per channel (signed: +128)
        // 3D textures: every slice side by side (16 per row), RGB and alpha as separate images (alpha is often the transmittance of a fog / light volume)
        static const char *int_msl =
            "#include <metal_stdlib>\nusing namespace metal;\n"
            "struct V { float4 p [[position]]; float2 uv; };\n"
            "vertex V vs(uint id [[vertex_id]]) { float2 uv = float2((id << 1) & 2, id & 2); V o; o.p = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); o.uv = uv; return o; }\n"
            "fragment float4 fu(V in [[stage_in]], texture2d<uint> t [[texture(0)]]) { uint4 c = t.read(uint2(in.p.xy)); return float4(float3(min(c.rgb, 255u)) / 255.0, 1); }\n"
            "fragment float4 fi(V in [[stage_in]], texture2d<int> t [[texture(0)]]) { int4 c = t.read(uint2(in.p.xy)); return float4(float3(clamp(c.rgb + 128, 0, 255)) / 255.0, 1); }\n"
            "static bool cell(float2 p, uint4 k, thread uint3 &c) {   // k: slice width, height, depth, slices per row\n"
            "    uint2 q = uint2(p); uint z = (q.y / k.y) * k.w + q.x / k.x; c = uint3(q.x % k.x, q.y % k.y, z); return z < k.z; }\n"
            "#define PICK(c) (a ? float4(c.aaa, 1) : float4(c.rgb, 1))\n"
            "fragment float4 f3(V in [[stage_in]], texture3d<float> t [[texture(0)]], constant uint4 &k [[buffer(0)]], constant uint &a [[buffer(1)]]) { uint3 q; if (!cell(in.p.xy, k, q)) return float4(0.25, 0, 0.25, 1); float4 c = t.read(q); return PICK(c); }\n"
            "fragment float4 f3u(V in [[stage_in]], texture3d<uint> t [[texture(0)]], constant uint4 &k [[buffer(0)]], constant uint &a [[buffer(1)]]) { uint3 q; if (!cell(in.p.xy, k, q)) return float4(0.25, 0, 0.25, 1); float4 c = float4(min(t.read(q), 255u)) / 255.0; return PICK(c); }\n"
            "fragment float4 f3i(V in [[stage_in]], texture3d<int> t [[texture(0)]], constant uint4 &k [[buffer(0)]], constant uint &a [[buffer(1)]]) { uint3 q; if (!cell(in.p.xy, k, q)) return float4(0.25, 0, 0.25, 1); float4 c = float4(clamp(t.read(q) + 128, 0, 255)) / 255.0; return PICK(c); }\n";
        id<MTLLibrary> il = [g_dev newLibraryWithSource:@(int_msl) options:nil error:&e];
        const char *fn[5] = {"fu", "fi", "f3", "f3u", "f3i"};
        for (int k = 0; il && k < 5; k++) {
            d.vertexFunction = [il newFunctionWithName:@"vs"]; d.fragmentFunction = [il newFunctionWithName:@(fn[k])];
            id<MTLRenderPipelineState> p = [g_dev newRenderPipelineStateWithDescriptor:d error:&e];
            if (k < 2) ps_i[k] = p; else ps_3d[k - 2] = p;
        }
        if (!il || !ps_i[0] || !ps_i[1] || !ps_3d[0] || !ps_3d[1] || !ps_3d[2]) MLOG("【红】 TEXDUMP integer / 3D pipelines failed %s (those targets are dumped as float)", e.localizedDescription.UTF8String);
    }
    MLOG("[texdump] frame %ld: %lu color targets", g_td_frame, (unsigned long)g_td_list.count);
    // DM_NVN_TEXRAW=index,...: save raw bytes by texture index (including 3D; file: %d in the path is replaced with the index, suffix .raw, first-line text header: width height depth format bytes-per-row)
    for (const char *q = getenv("DM_NVN_TEXRAW"); q && *q; q = strchr(q, ',') ? strchr(q, ',') + 1 : q + strlen(q)) {
        if (!strncmp(q, "info", 4)) {   // DM_NVN_TEXRAW=info: the textures remembered by DM_NVN_TEXINFO
            static char buf[256]; size_t o = 0; for (int i = 0; i < g_texinfo_n; i++) o += snprintf(buf + o, sizeof buf - o, "%s%llu", i ? "," : "", (unsigned long long)g_texinfo_ser[i]);
            if (o) { static char env[300]; snprintf(env, sizeof env, "%s", buf); setenv("DM_NVN_TEXRAW", env, 1); q = getenv("DM_NVN_TEXRAW"); MLOG("[texraw] info → %s", q); } else continue;
        }
        uint64_t ser = (uint64_t)atoll(q); id o = serial_get(ser);
        id<MTLTexture> t = [o isKindOfClass:[NvPkg class]] ? ((NvPkg *)o)->tex : o;
        if (!t) { MLOG("[texraw] ser=%llu not in the serial table", ser); continue; }
        int bw, bh; NSUInteger w = t.width, h = t.height, dz = t.depth;
        size_t bpp = t.pixelFormat == MTLPixelFormatRGBA16Float ? 8 : t.pixelFormat == MTLPixelFormatRGBA32Float ? 16 : 4; (void)bw; (void)bh;
        size_t row = w * bpp, img = row * h;
        id<MTLBuffer> buf = [g_dev newBufferWithLength:img * dz options:MTLResourceStorageModeShared];
        id<MTLCommandBuffer> cb = q_cb(); id<MTLBlitCommandEncoder> b = [cb blitCommandEncoder];
        MTLBlitOption bo = t.pixelFormat == MTLPixelFormatDepth32Float_Stencil8 ? MTLBlitOptionDepthFromDepthStencil : MTLBlitOptionNone;   // depth-stencil: the 32-bit float depth plane only
        [b copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(w, h, dz) toBuffer:buf destinationOffset:0 destinationBytesPerRow:row destinationBytesPerImage:img options:bo];
        [b endEncoding]; if (!cb_run(cb)) continue;
        char path[1024]; td_path(path, sizeof path, (int)ser); strlcat(path, ".raw", sizeof path);
        FILE *f = fopen(path, "wb"); if (f) { fprintf(f, "%lu %lu %lu %lu %zu\n", (unsigned long)w, (unsigned long)h, (unsigned long)dz, (unsigned long)t.pixelFormat, row); fwrite(buf.contents, 1, img * dz, f); fclose(f); }
        MLOG("[texraw] ser=%llu %lux%lux%lu format %lu → %s", ser, (unsigned long)w, (unsigned long)h, (unsigned long)dz, (unsigned long)t.pixelFormat, path);
    }
    for (NSArray *e in g_td_list) {
        id<MTLTexture> t = e[0]; uint64_t ser = [e[1] unsignedLongLongValue]; NSUInteger lv = [e[2] unsignedIntegerValue], sl = [e[3] unsignedIntegerValue];
        // 2D arrays are saved by the attached layer (file index ser*100 + layer*10 + level; layer 0 is named like 2D)
        if (t.textureType != MTLTextureType2D && t.textureType != MTLTextureType2DArray) { MLOG("[texdump] ser=%llu type %lu skipped", ser, (unsigned long)t.textureType); continue; }
        if (getenv("DM_NVN_SNAPRAW")) {   // Also save the raw bytes (converting an HDR target to an 8-bit image truncates; first-line text header: width height format bytes-per-row)
            NSUInteger rw = MAX(t.width >> lv, 1u), rh = MAX(t.height >> lv, 1u);
            size_t bpp = t.pixelFormat == MTLPixelFormatRGBA16Float ? 8 : t.pixelFormat == MTLPixelFormatRGBA32Float ? 16 : t.pixelFormat == MTLPixelFormatR16Float || t.pixelFormat == MTLPixelFormatR16Unorm ? 2 : 4;
            id<MTLBuffer> rb = [g_dev newBufferWithLength:rw * rh * bpp options:MTLResourceStorageModeShared];
            id<MTLCommandBuffer> rc = q_cb(); id<MTLBlitCommandEncoder> bb = [rc blitCommandEncoder];
            [bb copyFromTexture:t sourceSlice:0 sourceLevel:lv sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(rw, rh, 1) toBuffer:rb destinationOffset:0 destinationBytesPerRow:rw * bpp destinationBytesPerImage:rw * rh * bpp];
            [bb endEncoding]; if (!cb_run(rc)) continue;
            char rp_[1024]; td_path(rp_, sizeof rp_, (int)(ser * 100 + lv));
            if (e.count > 4) { char tail[64]; snprintf(tail, sizeof tail, "_s%03d", [e[4] intValue]); strlcat(rp_, tail, sizeof rp_); }   // TEXSNAP copies of one target: one file per pass
            strlcat(rp_, ".raw", sizeof rp_);
            FILE *f = fopen(rp_, "wb"); if (f) { fprintf(f, "%lu %lu %lu %zu\n", (unsigned long)rw, (unsigned long)rh, (unsigned long)t.pixelFormat, rw * bpp); fwrite(rb.contents, 1, rw * rh * bpp, f); fclose(f); }
        }
        id<MTLTexture> v = mtl_view(t, t.pixelFormat, MTLTextureType2D, NSMakeRange(lv, 1), NSMakeRange(sl, 1));
        NSUInteger w = MAX(t.width >> lv, 1u), h = MAX(t.height >> lv, 1u);
        MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
        od.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; od.storageMode = MTLStorageModePrivate;
        id<MTLTexture> o = [g_dev newTextureWithDescriptor:od];
        id<MTLCommandBuffer> cb = q_cb();
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = o; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
        int cls = mtl_fmt_depth(t.pixelFormat) ? NVN_DPF_DEPTH : mtl_pf_dpf(t.pixelFormat);
        id<MTLRenderPipelineState> use = cls == NVN_DPF_UINT && ps_i[0] ? ps_i[0] : cls == NVN_DPF_SINT && ps_i[1] ? ps_i[1] : ps;
        [en setRenderPipelineState:use]; [en setFragmentTexture:v atIndex:0]; [en setFragmentSamplerState:sp atIndex:0];
        [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [en endEncoding]; if (!cb_run(cb)) continue;
        char path[1024]; td_path(path, sizeof path, (int)(ser * 100 + sl * 10 + lv));
        if (e.count > 4) { td_path(path, sizeof path, 0); char *dot = strrchr(path, '.'), *slash = strrchr(path, '/'); char ext[16] = ""; if (dot && slash && dot < slash) dot = NULL; if (dot) { strlcpy(ext, dot, sizeof ext); *dot = 0; }
            char tail[64]; snprintf(tail, sizeof tail, "_s%03d_%llu_%lu%s", [e[4] intValue], (unsigned long long)ser, (unsigned long)lv, ext); strlcat(path, tail, sizeof path); }   // TEXSNAP copy
        MLOG("[texdump] ser=%llu lv=%lu layer %lu format %lu %lux%lu", ser, (unsigned long)lv, (unsigned long)sl, (unsigned long)t.pixelFormat, (unsigned long)w, (unsigned long)h);
        shot(o, path, 0, NULL);
    }
    // 3D textures the frame sampled (td_note_3d): level 0, every slice in a grid of 16 per row; <TEXDUMP path with %d = 0>_v3d_<serial>_rgb.png / _a.png
    for (NSArray *e in g_td_3d) {
        id<MTLTexture> t = e[0]; uint64_t ser = [e[1] unsignedLongLongValue];
        int cls = mtl_pf_dpf(t.pixelFormat); id<MTLRenderPipelineState> use = ps_3d[cls == NVN_DPF_UINT ? 1 : cls == NVN_DPF_SINT ? 2 : 0];
        NSUInteger W = t.width, H = t.height, D = t.depth, cols = MIN(D, (NSUInteger)16), rows = (D + cols - 1) / cols;
        if (!use || W * cols > 8192 || H * rows > 8192) { MLOG("[texdump] 3D ser=%llu %lux%lux%lu format %lu: not saved (%s)", ser, (unsigned long)W, (unsigned long)H, (unsigned long)D, (unsigned long)t.pixelFormat, use ? "atlas too large" : "no pipeline"); continue; }
        for (uint32_t a = 0; a < 2; a++) {
            MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W * cols height:H * rows mipmapped:NO];
            od.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; od.storageMode = MTLStorageModePrivate;
            id<MTLTexture> o = [g_dev newTextureWithDescriptor:od];
            id<MTLCommandBuffer> cb = q_cb();
            MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
            rp.colorAttachments[0].texture = o; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
            id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
            uint32_t k[4] = {(uint32_t)W, (uint32_t)H, (uint32_t)D, (uint32_t)cols};
            [en setRenderPipelineState:use]; [en setFragmentTexture:t atIndex:0]; [en setFragmentBytes:k length:sizeof k atIndex:0]; [en setFragmentBytes:&a length:sizeof a atIndex:1];
            [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [en endEncoding]; if (!cb_run(cb)) continue;
            char path[1024]; td_path(path, sizeof path, 0); char *dot = strrchr(path, '.'), *slash = strrchr(path, '/'); char ext[16] = "";
            if (dot && slash && dot < slash) dot = NULL;
            if (dot) { strlcpy(ext, dot, sizeof ext); *dot = 0; }
            char tail[64]; snprintf(tail, sizeof tail, "_v3d_%llu_%s%s", (unsigned long long)ser, a ? "a" : "rgb", ext); strlcat(path, tail, sizeof path);
            MLOG("[texdump] 3D ser=%llu %lux%lux%lu format %lu (%s) → %lu slices per row", ser, (unsigned long)W, (unsigned long)H, (unsigned long)D, (unsigned long)t.pixelFormat, a ? "alpha" : "rgb", (unsigned long)cols);
            shot(o, path, 0, NULL);
        }
    }
    // 采样到的 BC 贴图（td_note_bc）：第 0 级第 0 层，缩到 ≤512 存 <TEXDUMP 路径 %d=0>_vbc_<序号>.png；日志逐张记来历
    for (NSArray *e in g_td_bc) {
        id<MTLTexture> t = e[0]; uint64_t ser = [e[1] unsignedLongLongValue];
        id<MTLTexture> v = mtl_view(t, t.pixelFormat, MTLTextureType2D, NSMakeRange(0, 1), NSMakeRange(0, 1));
        NSUInteger w = t.width, h = t.height, m = MAX(w, h); if (m > 512) { w = MAX(w * 512 / m, 1u); h = MAX(h * 512 / m, 1u); }
        MTLTextureDescriptor *od = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:w height:h mipmapped:NO];
        od.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead; od.storageMode = MTLStorageModePrivate;
        id<MTLTexture> o = [g_dev newTextureWithDescriptor:od];
        id<MTLCommandBuffer> cb = q_cb();
        MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
        rp.colorAttachments[0].texture = o; rp.colorAttachments[0].loadAction = MTLLoadActionDontCare; rp.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLRenderCommandEncoder> en = [cb renderCommandEncoderWithDescriptor:rp];
        [en setRenderPipelineState:ps]; [en setFragmentTexture:v atIndex:0]; [en setFragmentSamplerState:sp atIndex:0];
        [en drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3]; [en endEncoding]; if (!cb_run(cb)) continue;
        char path[1024]; td_path(path, sizeof path, 0); char *dot = strrchr(path, '.'), *slash = strrchr(path, '/'); char ext[16] = "";
        if (dot && slash && dot < slash) dot = NULL;
        if (dot) { strlcpy(ext, dot, sizeof ext); *dot = 0; }
        char tail[64]; snprintf(tail, sizeof tail, "_vbc_%llu%s", (unsigned long long)ser, ext); strlcat(path, tail, sizeof path);
        MLOG("[texdump] BC ser=%llu Metal 格式 %lu → %lux%lu：%s", ser, (unsigned long)t.pixelFormat, (unsigned long)w, (unsigned long)h, [e[3] UTF8String]);
        shot(o, path, 0, NULL);
    }
    td_clear(0);
}
// DM_NVN_TEXSNAP=in-frame index,... (together with the frame number and path of DM_NVN_TEXDUMP): as soon as these render passes end, copy their color attachments and save them together with the end-of-frame dump
// (the same target is often cleared and reused within a frame, so the end-of-frame state cannot reflect the output of intermediate passes); saved as <TEXDUMP path with %d = 0>_s<in-frame index>_<serial>_<level>.png
static int g_ts_idx[64], g_ts_n = -1, g_ts_on; static uint64_t g_ts_first, g_ts_curf = ~0ull;
static __strong id<MTLTexture> g_ts_att[8]; static uint64_t g_ts_ser[8]; static NSUInteger g_ts_lv[8]; static int g_ts_na;
void ts_note(MTL4RenderPassDescriptor *pd, NSUInteger nc) {
    if (g_ts_n < 0) { g_ts_n = 0; const char *e = getenv("DM_NVN_TEXSNAP");
        for (const char *q = e; q && *q && g_ts_n < 64; q = strchr(q, ',') ? strchr(q, ',') + 1 : q + strlen(q)) g_ts_idx[g_ts_n++] = atoi(q); }
    g_ts_on = 0; if (!g_ts_n || g_td_frame < 0 || g_td_done) return;
    uint64_t f = atomic_load(&g_cur_frame); if (f != g_ts_curf) { g_ts_curf = f; g_ts_first = g_stat_pass; }
    if ((long)f != g_td_frame) return;
    int idx = (int)(g_stat_pass - g_ts_first); for (int i = 0; i < g_ts_n; i++) if (g_ts_idx[i] == idx) g_ts_on = idx + 1;
    g_ts_na = 0; if (!g_ts_on) return;
    for (NSUInteger i = 0; i < nc && i < 8; i++) { id<MTLTexture> t = pd.colorAttachments[i].texture; if (!t) continue;
        g_ts_att[g_ts_na] = t; g_ts_ser[g_ts_na] = R.rt.color[i] ? R.rt.color[i]->serial : 0; g_ts_lv[g_ts_na] = pd.colorAttachments[i].level; g_ts_na++; }
}
