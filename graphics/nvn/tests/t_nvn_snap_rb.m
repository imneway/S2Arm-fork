// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档图形层成批读回（graphics/nvn/gfx/nvn/nvn_snap_rb.inc）单测。
//   make native-test-nvn_snap_rb（runtime/tests/mk/nvn_snap_rb.mk）。直接包含生产 nvn_mtl.m，在真 Metal 上建贴图、登记进各张表。
//   判据：同一批贴图，成批的存法（*_rb）写出的文件与逐张的存法（fr_dump_gpu / snap_dump_plain / snap_dump_pkg / snap_alias_save）逐字节相同，
//     返回值、字节数、不存张数、「内容没了」张数也相同——逐张的存法是对照，不是由被测实现推出的期望。逐张那边改了文件格式，这里变红，照着改 nvn_snap_rb.inc。
//   ① 压一张 + 写一张（fr_tex_pack + fr_tex_put）= fr_w_tex（LZ4、LZFSE 各一遍，写完拨到另一种压法读回）：0 / 1 / 4096 / 4097 字节、整块 / 多一字节、压得小 / 压不小 / 只有一块压不小
//      （「每块都压小了、加上块表却不比原长小」这条边界造不出样本：LZFSE 压得动时一块至少省 9 字节（Mac 实测 4097～32768 字节、噪声加末尾零），块表一块只占 4 字节）
//   ② 四份文件 × 三种一批上限（缺省 64 MB / 300 KB / 1 字节 = 每张一批）逐字节相同。贴图里有：多块压缩的大图、压不小的噪声图、4×4 小图、BC1 两级、深度模板（两个面）、
//      多重采样（存 / 不认的不存）、只读私有普通贴图、预排布 300 张（一张可清除内容还在、一张已被清掉）、共享存储表（贴图视图、多重采样、不是贴图的对象）、
//      已销毁环（指共享表、贴图、贴图视图、预排布、可清除的预排布、被清掉的预排布、不是贴图的对象，再加 200 张预排布）
//   ③ 成批真的成批：预排布 300 张缺省上限下分 2 批（一批最多 256 张）；上限 1 字节时每张一批
//   ④ 会被清掉的贴图：可清除的存完仍是可清除、被清掉的仍是已清（共享表、预排布两处）
//   ⑤ 读不成（安全停，命令缓冲不交）：与逐张存法一样记没读成、一张不存、文件相同；放开后照常
//   另打读数（不判）：两种存法各跑一遍的耗时与分项
#include "../gfx/nvn/nvn_mtl.m"
static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int ok_ = !!(c); failures += !ok_; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static id<MTLTexture> mk(MTLPixelFormat f, NSUInteger w, NSUInteger h, NSUInteger levels, NSUInteger samples, MTLTextureUsage u) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor new]; d.pixelFormat = f; d.width = w; d.height = h; d.mipmapLevelCount = levels; d.sampleCount = samples;
    d.textureType = samples > 1 ? MTLTextureType2DMultisample : MTLTextureType2D; d.storageMode = MTLStorageModePrivate; d.usage = u;
    id<MTLTexture> t = [g_dev newTextureWithDescriptor:d]; REQUIRE(t); return t;
}
static void blit_in(id<MTLTexture> t, const void *src, NSUInteger len, NSUInteger bpr, NSUInteger bpi, NSUInteger w, NSUInteger h, NSUInteger level, MTLBlitOption opt) {
    id<MTLBuffer> b = [g_dev newBufferWithBytes:src length:len options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [g_q commandBuffer]; id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:bpr sourceBytesPerImage:bpi sourceSize:MTLSizeMake(w, h, 1) toTexture:t destinationSlice:0 destinationLevel:level destinationOrigin:MTLOriginMake(0, 0, 0) options:opt];
    [be endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(!cb.error);
}
static uint32_t rnd(uint32_t *s) { uint32_t x = *s ? *s : 0x9e3779b9u; x ^= x << 13; x ^= x >> 17; x ^= x << 5; *s = x; return x >> 11; }   // xorshift32：取低字节也压不动（线性同余的低位 64 KiB 一循环，LZFSE 能压到一半）
// RGBA8 各级填内容：noise = 1 每字节随机（压不小）；0 = 按种子定的色块（压得小、每张不同）
static void fill(id<MTLTexture> t, uint32_t seed, int noise) {
    for (NSUInteger l = 0; l < t.mipmapLevelCount; l++) {
        NSUInteger w = MAX(1, t.width >> l), h = MAX(1, t.height >> l); uint8_t *p = malloc(w * h * 4); uint32_t s = seed * 2654435761u + (uint32_t)l;
        for (NSUInteger i = 0; i < w * h; i++) { uint32_t v = noise ? rnd(&s) : (uint32_t)((i / w / 8 + i % w / 8) * 37 + seed * 101 + l); memcpy(p + 4 * i, &v, 4); if (noise) p[4 * i + 3] = (uint8_t)rnd(&s); }
        blit_in(t, p, w * h * 4, w * 4, w * h * 4, w, h, l, MTLBlitOptionNone); free(p);
    }
}
static void clear_ms(id<MTLTexture> t, double v) {
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = t; rp.colorAttachments[0].loadAction = MTLLoadActionClear; rp.colorAttachments[0].clearColor = MTLClearColorMake(v, 2 * v, 3 * v, 1); rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [g_q commandBuffer]; [[cb renderCommandEncoderWithDescriptor:rp] endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(!cb.error);
}
static NSData *slurp(const char *p) { NSData *d = [NSData dataWithContentsOfFile:@(p)]; REQUIRE(d); return d; }
static const char *st(MTLPurgeableState s) { return s == MTLPurgeableStateNonVolatile ? "不可清除" : s == MTLPurgeableStateVolatile ? "可清除" : s == MTLPurgeableStateEmpty ? "已清" : "?"; }
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static char g_dir[300];
static const char *pth(const char *name) { static char b[4][400]; static int k; char *o = b[k++ & 3]; snprintf(o, 400, "%s/%s", g_dir, name); return o; }

// ① 压 + 写 = fr_w_tex
static void t_pack(void) {
    static const uint64_t sizes[] = {0, 1, 4096, 4097, FR_CHUNK, FR_CHUNK + 1, 3 * FR_CHUNK + 777, 1 << 20};
    for (int lz4 = 0; lz4 < 2; lz4++)   // 两种压法各跑一遍（缺省 LZ4；S2A_SNAP_TEX_LZFSE=1 用 LZFSE）
    for (unsigned q = 0; q < sizeof sizes / sizeof *sizes; q++) for (int kind = 0; kind < 3; kind++) {   // 0 压得小、1 噪声、2 只有第二块是噪声
        g_fr_tex_lz4 = lz4;
        uint64_t n = sizes[q]; uint8_t *p = malloc(n + 1); uint32_t s = 7 + (uint32_t)q;
        for (uint64_t i = 0; i < n; i++) { int nz = kind == 1 || (kind == 2 && i / FR_CHUNK == 1); p[i] = nz ? (uint8_t)rnd(&s) : (uint8_t)(i / 97); }
        fr_tex_hd h1 = {0}, h2 = {0}; h1.ser = h2.ser = 42 + q; h1.w = h2.w = 3;
        FILE *a = fopen(pth("pk_a"), "wb"), *b = fopen(pth("pk_b"), "wb"); REQUIRE(a && b);
        int ra = fr_w_tex(a, &h1, p, n); fr_ctex c; fr_tex_pack(&h2, p, n, &c); int packed = c.good, rb = fr_tex_put(b, &h2, p, n, &c);
        fclose(a); fclose(b); NSData *da = slurp(pth("pk_a")), *db = slurp(pth("pk_b"));
        CHECK(ra && rb && [da isEqualToData:db] && !memcmp(&h1, &h2, sizeof h1) && !c.c && !c.cl,
              "① %llu 字节 %s：两种写法 %lu / %lu 字节%s、记录头%s（压缩体 %u 字节，%s）", (unsigned long long)n, kind == 0 ? "压得小" : kind == 1 ? "噪声" : "第二块噪声",
              (unsigned long)da.length, (unsigned long)db.length, [da isEqualToData:db] ? "相同" : "不同", memcmp(&h1, &h2, sizeof h1) ? "不同" : "相同", h2.pad, packed ? "压了" : "原样");
        // 读回：把开关拨到另一种再读（读按每块开头认压法、不看开关），内容应与原样逐字节相同；压了的，第一块开头 LZ4 是「bv4」、LZFSE 是「bvx」
        if (n) { g_fr_tex_lz4 = !lz4; FILE *rf = fopen(pth("pk_b"), "rb"); fr_tex_hd hr; uint8_t *back = malloc(n); int rd = rf && fr_r(rf, &hr, sizeof hr) && fr_r_tex(rf, &hr, back); if (rf) fclose(rf);
            const uint8_t *raw = db.bytes; uint32_t nc = 0; if (packed) memcpy(&nc, raw + sizeof hr, 4); const uint8_t *c0 = packed ? raw + sizeof hr + 4 + 4ull * nc : NULL;
            CHECK(rd && !memcmp(back, p, n) && (!packed || (c0[0] == 'b' && c0[1] == 'v' && c0[2] == (lz4 ? '4' : 'x'))),
                  "① %s %llu 字节 %s：读回%s（开关拨到另一种读），第一块开头 %.3s（期望 %s）", lz4 ? "LZ4" : "LZFSE", (unsigned long long)n, kind == 0 ? "压得小" : kind == 1 ? "噪声" : "第二块噪声",
                  rd && !memcmp(back, p, n) ? "与原样相同" : "不同", packed ? (const char *)c0 : "---", packed ? (lz4 ? "bv4" : "bvx") : "没压");
            free(back); }
        free(p);
    }
    g_fr_tex_lz4 = -1;   // 之后各条按环境变量（缺省 LZ4）
}
typedef struct { int gpu_n, gpu_sk, plain_n, plain_sk, pkg_n, pkg_gone, al; uint64_t gpu_b, plain_b, pkg_b; int batches_pkg; double t[4]; } res_t;
static res_t run_old(const char *tag) {
    res_t r = {0}; char n[64]; double t0;
    snprintf(n, sizeof n, "%s_gpu", tag); t0 = now(); r.gpu_n = fr_dump_gpu(pth(n), &r.gpu_b, &r.gpu_sk); r.t[0] = now() - t0;
    snprintf(n, sizeof n, "%s_plain", tag); t0 = now(); r.plain_n = snap_dump_plain(pth(n), &r.plain_b, &r.plain_sk); r.t[1] = now() - t0;
    snprintf(n, sizeof n, "%s_pkg", tag); t0 = now(); r.pkg_n = snap_dump_pkg(pth(n), &r.pkg_b); r.pkg_gone = g_snap_pkg_gone; r.t[2] = now() - t0;
    snprintf(n, sizeof n, "%s_alias", tag); t0 = now(); r.al = snap_alias_save(pth(n)); r.t[3] = now() - t0;
    return r;
}
static res_t run_rb(const char *tag) {
    res_t r = {0}; char n[64]; double t0;
    snprintf(n, sizeof n, "%s_gpu", tag); t0 = now(); r.gpu_n = fr_dump_gpu_rb(pth(n), &r.gpu_b, &r.gpu_sk); r.t[0] = now() - t0;
    snprintf(n, sizeof n, "%s_plain", tag); t0 = now(); r.plain_n = snap_dump_plain_rb(pth(n), &r.plain_b, &r.plain_sk); r.t[1] = now() - t0;
    snprintf(n, sizeof n, "%s_pkg", tag); t0 = now(); r.pkg_n = snap_dump_pkg_rb(pth(n), &r.pkg_b); r.pkg_gone = g_snap_pkg_gone; r.batches_pkg = g_rb_stat.batches; r.t[2] = now() - t0;
    snprintf(n, sizeof n, "%s_alias", tag); t0 = now(); r.al = snap_alias_save_rb(pth(n)); r.t[3] = now() - t0;
    return r;
}
static int same4(const char *a, const char *b, unsigned long len[4]) {
    static const char *const k[4] = {"gpu", "plain", "pkg", "alias"}; int all = 1;
    for (int i = 0; i < 4; i++) { char x[64], y[64]; snprintf(x, sizeof x, "%s_%s", a, k[i]); snprintf(y, sizeof y, "%s_%s", b, k[i]);
        NSData *da = slurp(pth(x)), *db = slurp(pth(y)); len[i] = (unsigned long)da.length;
        if (![da isEqualToData:db]) { all = 0; printf("  %s：逐张存法 %lu 字节、成批 %lu 字节，不同\n", k[i], (unsigned long)da.length, (unsigned long)db.length); } }
    return all;
}
static int res_same(const res_t *a, const res_t *b) {
    return a->gpu_n == b->gpu_n && a->gpu_sk == b->gpu_sk && a->gpu_b == b->gpu_b && a->plain_n == b->plain_n && a->plain_sk == b->plain_sk && a->plain_b == b->plain_b &&
           a->pkg_n == b->pkg_n && a->pkg_gone == b->pkg_gone && a->pkg_b == b->pkg_b && a->al == b->al;
}
int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0); alarm(240); unsetenv("S2A_BG_PURGE");
    { char tmpl[300]; snprintf(tmpl, sizeof tmpl, "%s/t_nvn_snap_rb.XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp"); REQUIRE(mkdtemp(tmpl)); snprintf(g_dir, sizeof g_dir, "%s", tmpl); }
    mtl_init(); printf("BACKEND %s\n", g_m3 ? "Metal3" : "Metal4");
    t_pack();
    const MTLTextureUsage RT = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget, RD = MTLTextureUsageShaderRead;
    NSMutableArray *keep = [NSMutableArray array]; uint64_t ser = 1000;
    // GPU 私有贴图（能当渲染目标）
    { id<MTLTexture> big = mk(MTLPixelFormatRGBA8Unorm, 1024, 1024, 1, 1, RT); fill(big, 1, 0); serial_put(ser++, big);
      id<MTLTexture> nz = mk(MTLPixelFormatRGBA8Unorm, 512, 512, 1, 1, RT); fill(nz, 2, 1); serial_put(ser++, nz);
      id<MTLTexture> tiny = mk(MTLPixelFormatRGBA8Unorm, 4, 4, 1, 1, RT); fill(tiny, 3, 1); serial_put(ser++, tiny);
      id<MTLTexture> bc = mk(MTLPixelFormatBC1_RGBA, 16, 8, 2, 1, RD | MTLTextureUsageShaderWrite * 0); (void)bc;   // BC1 不能当渲染目标：放进只读普通贴图那一组（下面）
      id<MTLTexture> ds = mk(MTLPixelFormatDepth32Float_Stencil8, 32, 16, 1, 1, RT); float dv[32 * 16]; uint8_t sv[32 * 16]; for (int i = 0; i < 32 * 16; i++) { dv[i] = 0.375f; sv[i] = 0x5a; }
      blit_in(ds, dv, sizeof dv, 32 * 4, sizeof dv, 32, 16, 0, MTLBlitOptionDepthFromDepthStencil); blit_in(ds, sv, sizeof sv, 32, sizeof sv, 32, 16, 0, MTLBlitOptionStencilFromDepthStencil); serial_put(ser++, ds);
      id<MTLTexture> ms = mk(MTLPixelFormatRGBA8Unorm, 32, 16, 1, 4, RT); clear_ms(ms, 0.2); serial_put(ser++, ms);
      id<MTLTexture> ms2 = mk(MTLPixelFormatRGBA8Unorm, 32, 16, 1, 4, MTLTextureUsageRenderTarget); clear_ms(ms2, 0.1); serial_put(ser++, ms2);   // 没有 ShaderRead 的多重采样：不存
      for (int i = 0; i < 40; i++) { id<MTLTexture> t = mk(MTLPixelFormatRGBA8Unorm, 256, 256, 3, 1, RT); fill(t, 100 + (uint32_t)i, i % 7 == 0); serial_put(ser++, t); }
      // 只读的私有普通贴图
      static const uint8_t bc0[8 * 8] = {0x1f, 0x00, 0xe0, 0x07, 0x1b, 0x1b, 0x1b, 0x1b, 9, 8, 7, 6, 5, 4, 3, 2}, bc1[2 * 8] = {0xff, 0xff, 0, 0, 0x55, 0xaa, 0x55, 0xaa};
      id<MTLTexture> b1 = mk(MTLPixelFormatBC1_RGBA, 16, 8, 2, 1, RD); blit_in(b1, bc0, sizeof bc0, 4 * 8, sizeof bc0, 16, 8, 0, MTLBlitOptionNone); blit_in(b1, bc1, sizeof bc1, 2 * 8, sizeof bc1, 8, 4, 1, MTLBlitOptionNone); serial_put(ser++, b1);
      for (int i = 0; i < 5; i++) { id<MTLTexture> t = mk(MTLPixelFormatRGBA8Unorm, 128, 128, 1, 1, RD); fill(t, 300 + (uint32_t)i, 0); serial_put(ser++, t); } }
    // 预排布贴图 300 张：第 7 张标成可清除（内容还在），第 9 张被清掉
    id<MTLTexture> pkVol = nil, pkGone = nil;
    for (int i = 0; i < 300; i++) { id<MTLTexture> t = mk(MTLPixelFormatRGBA8Unorm, 64, 64, 1, 1, RT); fill(t, 1000 + (uint32_t)i, i % 11 == 0);
        NvPkg *pk = [NvPkg new]; pk->tex = t; uint64_t k = ser++; pthread_mutex_lock(&g_smu); hm_put_id(&g_by_serial, &k, pk); pthread_mutex_unlock(&g_smu); [keep addObject:pk];
        if (i == 7) pkVol = t; if (i == 9) pkGone = t; }
    [pkVol setPurgeableState:MTLPurgeableStateVolatile]; [pkGone setPurgeableState:MTLPurgeableStateEmpty];
    // 共享存储表
    id<MTLTexture> a1 = nil;
    { pthread_mutex_lock(&g_smu);
      for (int i = 0; i < 9; i++) { alias_key ak; memset(&ak, 0, sizeof ak); ak.pool = 0x7000000000ull + (uint64_t)i * 0x100000; ak.off = i * 4096; ak.d.width = 256; ak.d.height = 256; ak.d.levels = 1;
          id o;
          if (i < 6) { id<MTLTexture> t = mk(MTLPixelFormatRGBA8Unorm, 256, 256, 1, 1, RT); pthread_mutex_unlock(&g_smu); fill(t, 500 + (uint32_t)i, i == 4); pthread_mutex_lock(&g_smu);
              if (i == 0) a1 = t; o = t; }
          else if (i == 6) { id<MTLTexture> base = mk(MTLPixelFormatRGBA8Unorm, 64, 64, 1, 1, RT | MTLTextureUsagePixelFormatView); o = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB]; REQUIRE(o); [keep addObject:base]; }   // 贴图视图：不存
          else if (i == 7) { id<MTLTexture> t = mk(MTLPixelFormatRGBA8Unorm, 32, 16, 1, 4, RT); o = t; }   // 多重采样：不存
          else o = [NSObject new];   // 不是贴图
          alias_put_locked(&ak, o); [keep addObject:o]; }
      pthread_mutex_unlock(&g_smu); }
    // 已销毁环（由旧到新）
    id<MTLTexture> ghVol = nil, ghGone = nil;
    { NSMutableArray *g = [NSMutableArray array];
      [g addObject:a1];                                                                                   // 指共享表
      { id<MTLTexture> t = mk(MTLPixelFormatRGBA8Unorm, 128, 128, 2, 1, RT); fill(t, 700, 0); [g addObject:t]; }   // 贴图
      { id<MTLTexture> base = mk(MTLPixelFormatRGBA8Unorm, 64, 64, 1, 1, RT | MTLTextureUsagePixelFormatView); id v = [base newTextureViewWithPixelFormat:MTLPixelFormatRGBA8Unorm_sRGB]; REQUIRE(v); [keep addObject:base]; [g addObject:v]; }   // 贴图视图：不存
      [g addObject:[NSObject new]];                                                                       // 不是贴图
      for (int i = 0; i < 203; i++) { id<MTLTexture> t = mk(MTLPixelFormatRGBA8Unorm, 64, 64, 1, 1, RT); fill(t, 2000 + (uint32_t)i, i % 13 == 0); NvPkg *pk = [NvPkg new]; pk->tex = t; [g addObject:pk];
          if (i == 1) ghVol = t; if (i == 2) ghGone = t; }
      pthread_mutex_lock(&g_smu);
      for (id o in g) { uint64_t k = ser++; g_ghost_ring[g_ghost_next++ % NGHOST] = k; hm_put_id(&g_ghost, &k, o); }
      pthread_mutex_unlock(&g_smu); [keep addObject:g]; }
    [ghVol setPurgeableState:MTLPurgeableStateVolatile]; [ghGone setPurgeableState:MTLPurgeableStateEmpty];

    // ② ③ ④
    g_fr_read_lost = 0; g_fr_read_stop = 1;
    res_t o = run_old("old"); int lost_old = g_fr_read_lost; unsigned long len[4];
    printf("  逐张存法：GPU 私有 %d 张 %.1f MB（不存 %d）、只读普通 %d 张（不存 %d）、预排布 %d 张（内容没了 %d）、共享存储 %s；没读成 %d 次\n", o.gpu_n, o.gpu_b / 1048576.0, o.gpu_sk, o.plain_n, o.plain_sk, o.pkg_n, o.pkg_gone, o.al ? "失败" : "成", lost_old);
    CHECK(o.gpu_n == 45 && o.gpu_sk == 1 && o.plain_n == 6 && o.plain_sk == 0 && o.pkg_n == 299 && o.pkg_gone == 1 && o.al == 0 && !lost_old,
          "② 对照（逐张存法）自己是对的：GPU 私有 %d 张不存 %d（期望 45、1）、只读普通 %d 张（期望 6）、预排布 %d 张内容没了 %d（期望 299、1）", o.gpu_n, o.gpu_sk, o.plain_n, o.pkg_n, o.pkg_gone);
    static const struct { const char *tag; uint64_t cap; } caps[] = {{"rbdef", FR_RB_CAP}, {"rb300k", 300 << 10}, {"rb1", 1}};
    res_t first = {0};
    for (unsigned q = 0; q < sizeof caps / sizeof *caps; q++) {
        g_rb_cap = caps[q].cap; g_fr_read_lost = 0; res_t r = run_rb(caps[q].tag); if (!q) first = r;
        int same = same4("old", caps[q].tag, len), rs = res_same(&o, &r);
        CHECK(same && rs && !g_fr_read_lost, "② 一批上限 %llu 字节：四份文件与逐张存法%s（%lu / %lu / %lu / %lu 字节），张数 / 字节数 / 不存张数%s，没读成 %d 次",
              (unsigned long long)caps[q].cap, same ? "逐字节相同" : "不同", len[0], len[1], len[2], len[3], rs ? "相同" : "不同", g_fr_read_lost);
        if (q == 0) CHECK(r.batches_pkg == 2, "③ 预排布 300 张、缺省上限：分 %d 批（期望 2：一批最多 256 张）", r.batches_pkg);
        if (q == 2) CHECK(r.batches_pkg >= 299, "③ 预排布 300 张、上限 1 字节：分 %d 批（期望 ≥ 299：每张一批）", r.batches_pkg);
        MTLPurgeableState s1 = [pkVol setPurgeableState:MTLPurgeableStateKeepCurrent], s2 = [pkGone setPurgeableState:MTLPurgeableStateKeepCurrent], s3 = [ghVol setPurgeableState:MTLPurgeableStateKeepCurrent], s4 = [ghGone setPurgeableState:MTLPurgeableStateKeepCurrent];
        CHECK(s1 == MTLPurgeableStateVolatile && s2 == MTLPurgeableStateEmpty && s3 == MTLPurgeableStateVolatile && s4 == MTLPurgeableStateEmpty,
              "④ 存完：预排布 可清除的 %s、被清掉的 %s；已销毁环里 可清除的 %s、被清掉的 %s（期望 可清除、已清、可清除、已清）", st(s1), st(s2), st(s3), st(s4));
    }
    g_rb_cap = FR_RB_CAP;
    printf("  读数（Mac，不判）：逐张存法 gpu %.3f / plain %.3f / pkg %.3f / alias %.3f 秒；成批 gpu %.3f / plain %.3f / pkg %.3f / alias %.3f 秒\n", o.t[0], o.t[1], o.t[2], o.t[3], first.t[0], first.t[1], first.t[2], first.t[3]);
    // ⑤ 读不成
    atomic_store(&g_gpu_halt, 1);
    g_fr_read_lost = 0; res_t ho = run_old("hold"); int lo = g_fr_read_lost; g_fr_read_lost = 0; res_t hr = run_rb("hrb"); int lr = g_fr_read_lost;
    int hs = same4("hold", "hrb", len);
    CHECK(lo >= 1 && lr >= 1 && hs && res_same(&ho, &hr) && hr.pkg_n == 0 && hr.plain_n == 0, "⑤ 安全停里存：逐张存法记没读成 %d 次、成批 %d 次（都应 ≥ 1），文件%s，预排布存下 %d 张（期望 0）", lo, lr, hs ? "相同" : "不同", hr.pkg_n);
    atomic_store(&g_gpu_halt, 0); g_fr_read_lost = 0;
    res_t ok2 = run_rb("again"); int s2 = same4("old", "again", len);
    CHECK(s2 && res_same(&o, &ok2) && !g_fr_read_lost, "⑤ 负对照：放开后成批照常，四份文件与逐张存法%s", s2 ? "逐字节相同" : "不同");
    g_fr_read_stop = 0;
    { NSString *d = @(g_dir); for (NSString *n in [NSFileManager.defaultManager contentsOfDirectoryAtPath:d error:nil]) unlink([d stringByAppendingPathComponent:n].fileSystemRepresentation); rmdir(g_dir); }
    printf("%s t_nvn_snap_rb：%u 项，%u 项不符\n", failures ? "✗" : "✓", checks, failures);
    return failures != 0;
} }
