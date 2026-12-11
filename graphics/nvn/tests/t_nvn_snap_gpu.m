// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档 gfx_gpu.bin 只存读档那头会写回的 GPU 私有贴图（nvn_snap_gpu.inc）。make native-test-nvn_snap_gpu。
// 12-11 iPad 一款 2D 动作游戏存 8031 张 7325 MB，读档只建 160 张：序号表里留着对象已收尾、只因贴图池登记还点着的序号，同一张宿主贴图还挂在多个序号下各存一遍。
// 走真的 NVN 接口（GPU 专用池、可压缩 RGBA8 64×64，宿主建成能当渲染目标的私有贴图），期望按读档的条件手写（不跑被测实现）：
//   A1 活着、地址表里有                                                    → 存
//   A2 活着、与 A1 同存储同描述（宿主经共享存储表拿到同一张贴图）              → 也存（各存一条：读档靠各自那条记录把序号绑回宿主贴图，只存一个的话另一个活序号读档后没绑上）
//   B  登记进贴图池编号 5 后收尾（对象已收尾，序号因池登记留在序号表）          → 不存（读档时地址表里没有它）
//   C  活着，但所在的内存池已收尾（池对象 magic 清 0）                          → 不存（读档判池不在，不建）
//   D  序号活着，对象那块内存已被别的东西占了（存档时清地址表那一步把它删了）   → 不存
//   E  序号 ≥ 2^62 的外部贴图（游戏不建，地址表里没有）                         → 不存
//   F  与 A1 同一张宿主贴图、但对象描述不同（共享存储键不同，读档会另建一张）    → 存
//   ① 即时存档挑选开着：fr_dump_gpu 写出的文件里正好是 A1、A2 和 F；每条记录都过读档那句判定
//   ② 账：候选 7、不同的宿主贴图 5、存 2、同贴图同键 1、池登记 1、地址表没有 1、外部 1、池已释放 1
//   ③ 帧录（挑选关着）：照旧 7 张全存；S2A_SNAP_GPU_ALL 那一档（只记账）：也是 7 张、账同 ②
//   ④ 读回：按读档那几步（按地址建 → fr_restore_gpu）在原进程里把共享贴图清零后写回，内容回到存档时
#include "../gfx/nvn/nvn_mtl.m"
#include "../gfx/nvn/nvn_protos.h"
#include <signal.h>
extern void *h_nvnBootstrapLoader(const char *name);
static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int ok_ = !!(c); failures += !ok_; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
#ifdef T_SNAP_GPU_PRE   // 只给「改之前会红」那一遍用：改之前没有挑选，存法照旧全存
static int g_snap_gpu_pick;
#define snap_gpu_addr_ok(t, s) ((t) && (t)->serial == (s) && snap_tex_live(t))
#endif
static void *api(const char *name) { void *p = h_nvnBootstrapLoader(name); REQUIRE(p); return p; }
#define API(name) ((NVNT_##name)api(#name))
enum { POOL_SIZE = 8 << 20, W = 64 };
static NVNdevice device; static NVNmemoryPool pool, pool2; static NVNtexturePool tpool; static uint8_t *memory, *memory2;
static const tex_t *T(const NVNtexture *t) { return (const tex_t *)t; }
static void init_tex(NVNtexture *t, NVNmemoryPool *p, size_t off, int fmt) {
    NVNtextureBuilder b; API(nvnTextureBuilderSetDefaults)(&b); API(nvnTextureBuilderSetDevice)(&b, &device);
    API(nvnTextureBuilderSetTarget)(&b, NVN_TEXTURE_TARGET_2D); API(nvnTextureBuilderSetSize2D)(&b, W, W);
    API(nvnTextureBuilderSetLevels)(&b, 1); API(nvnTextureBuilderSetFormat)(&b, fmt); API(nvnTextureBuilderSetFlags)(&b, NVN_TEXTURE_FLAGS_COMPRESSIBLE);
    API(nvnTextureBuilderSetStorage)(&b, p, (ptrdiff_t)off);
    memset(t, 0, sizeof *t); REQUIRE(API(nvnTextureInitialize)(t, &b));
}
static id<MTLTexture> made(const NVNtexture *t) { id<MTLTexture> m = tex_mtl(T(t)); REQUIRE(m && !m.buffer && !m.parentTexture && (m.usage & MTLTextureUsageRenderTarget) && m.storageMode == MTLStorageModePrivate); return m; }
static void fill(id<MTLTexture> t, uint8_t v) {
    uint8_t *p = malloc(W * W * 4); memset(p, v, W * W * 4);
    id<MTLBuffer> b = [g_dev newBufferWithBytes:p length:W * W * 4 options:MTLResourceStorageModeShared]; free(p);
    id<MTLCommandBuffer> cb = [g_q commandBuffer]; id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromBuffer:b sourceOffset:0 sourceBytesPerRow:W * 4 sourceBytesPerImage:W * W * 4 sourceSize:MTLSizeMake(W, W, 1) toTexture:t destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0, 0, 0)];
    [be endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(!cb.error);
}
static int all_eq(id<MTLTexture> t, uint8_t v) {
    id<MTLBuffer> b = [g_dev newBufferWithLength:W * W * 4 options:MTLResourceStorageModeShared];
    id<MTLCommandBuffer> cb = [g_q commandBuffer]; id<MTLBlitCommandEncoder> be = [cb blitCommandEncoder];
    [be copyFromTexture:t sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0, 0, 0) sourceSize:MTLSizeMake(W, W, 1) toBuffer:b destinationOffset:0 destinationBytesPerRow:W * 4 destinationBytesPerImage:W * W * 4];
    [be endEncoding]; [cb commit]; [cb waitUntilCompleted]; REQUIRE(!cb.error);
    const uint8_t *p = b.contents; for (int i = 0; i < W * W * 4; i++) if (p[i] != v) return 0; return 1;
}
// 一份 gpu.bin 里的序号（按文件顺序）
static int file_sers(const char *path, uint64_t *out, int cap) {
    FILE *f = fopen(path, "rb"); REQUIRE(f); uint32_t mg = 0; REQUIRE(fr_r(f, &mg, 4) && mg == FR_GPU_MAGIC); fr_tex_hd hd; int n = 0;
    while (fr_r(f, &hd, sizeof hd)) { if (n < cap) out[n] = hd.ser; n++; REQUIRE(fr_skip_tex(f, &hd)); }
    fclose(f); return n;
}
static int has(const uint64_t *v, int n, uint64_t s) { for (int i = 0; i < n; i++) if (v[i] == s) return 1; return 0; }
int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0); alarm(120);
    g_snap_on = 1;   // 存档模式：建贴图对象时登记进对象地址表 g_snap_texaddr（同 nvn_be_tex_init）
    NVNdeviceBuilder db; API(nvnDeviceBuilderSetDefaults)(&db); REQUIRE(API(nvnDeviceInitialize)(&device, &db));
    REQUIRE(!posix_memalign((void **)&memory, 65536, POOL_SIZE)); memset(memory, 0, POOL_SIZE);
    REQUIRE(!posix_memalign((void **)&memory2, 65536, POOL_SIZE)); memset(memory2, 0, POOL_SIZE);
    NVNmemoryPoolBuilder pb; API(nvnMemoryPoolBuilderSetDefaults)(&pb); API(nvnMemoryPoolBuilderSetDevice)(&pb, &device);
    API(nvnMemoryPoolBuilderSetFlags)(&pb, NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    API(nvnMemoryPoolBuilderSetStorage)(&pb, memory, POOL_SIZE); REQUIRE(API(nvnMemoryPoolInitialize)(&pool, &pb));
    API(nvnMemoryPoolBuilderSetStorage)(&pb, memory2, POOL_SIZE); REQUIRE(API(nvnMemoryPoolInitialize)(&pool2, &pb));
    REQUIRE(API(nvnTexturePoolInitialize)(&tpool, &pool, 6 << 20, 512));

    static NVNtexture a1, a2, b, c, d, f;
    init_tex(&a1, &pool, 0, NVN_FORMAT_RGBA8); id<MTLTexture> ma = made(&a1); fill(ma, 0xA1);
    init_tex(&a2, &pool, 0, NVN_FORMAT_RGBA8); id<MTLTexture> ma2 = made(&a2); REQUIRE(ma2 == ma);   // 同存储同描述：共享存储表给同一张
    init_tex(&b, &pool, 1 << 20, NVN_FORMAT_RGBA8); id<MTLTexture> mb = made(&b); fill(mb, 0xB0);
    API(nvnTexturePoolRegisterTexture)(&tpool, 5, &b, NULL); uint64_t sb = T(&b)->serial;
    API(nvnTextureFinalize)(&b);
    pthread_mutex_lock(&g_smu); int b_held = nvn_hm_get(&g_pool_held, &sb) && hm_get_id(&g_by_serial, &sb) == mb && !nvn_hm_get(&g_snap_texaddr, &sb); pthread_mutex_unlock(&g_smu);
    REQUIRE(b_held);   // 对象收尾、池登记还点着：序号留在序号表、地址表里删了
    init_tex(&c, &pool2, 0, NVN_FORMAT_RGBA8); id<MTLTexture> mc = made(&c); fill(mc, 0xC0);
    ((pool_t *)&pool2)->magic = 0;   // 游戏把这个内存池收尾了（nvnMemoryPoolFinalize 清 magic；贴图对象没收尾）
    init_tex(&d, &pool, 2 << 20, NVN_FORMAT_RGBA8); id<MTLTexture> md = made(&d); fill(md, 0xD0); uint64_t sd = T(&d)->serial;
    pthread_mutex_lock(&g_smu); nvn_hm_del(&g_snap_texaddr, &sd); pthread_mutex_unlock(&g_smu);   // 存档时清地址表那一步：对象内存已是别的东西，删（g_tex_live 里还在）
    uint64_t se = (1ull << 62) | 77; id<MTLTexture> me; { MTLTextureDescriptor *dd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:W height:W mipmapped:NO];
        dd.storageMode = MTLStorageModePrivate; dd.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget; me = [g_dev newTextureWithDescriptor:dd]; REQUIRE(me); fill(me, 0xE0); serial_put(se, me); }
    // F：同一张宿主贴图 ma 挂在另一个活着的对象序号下，对象描述不同（格式 R32F）——共享存储键不同，读档时 tex_mtl 会另建一张
    init_tex(&f, &pool, 3 << 20, NVN_FORMAT_R32F); uint64_t sf = T(&f)->serial; ((tex_t *)&f)->off = T(&a1)->off; serial_put(sf, ma);
    uint64_t sa1 = T(&a1)->serial, sa2 = T(&a2)->serial, sc = T(&c)->serial;
    { alias_key k1, k2; alias_key_of(&k1, T(&a1)); alias_key_of(&k2, T(&f)); REQUIRE(memcmp(&k1, &k2, sizeof k1)); alias_key_of(&k2, T(&a2)); REQUIRE(!memcmp(&k1, &k2, sizeof k1)); }

    char dir[] = "/tmp/t_nvn_snap_gpu.XXXXXX"; REQUIRE(mkdtemp(dir)); char p1[1200], p3[1200], p4[1200];
    snprintf(p1, sizeof p1, "%s/snap.bin", dir); snprintf(p3, sizeof p3, "%s/frec.bin", dir); snprintf(p4, sizeof p4, "%s/all.bin", dir);
    uint64_t by = 0, s[16]; int sk = 0;
    // ① 即时存档挑选开着
    g_snap_gpu_pick = 1; g_fr_read_stop = 1; g_fr_read_lost = 0;
    int n1 = fr_dump_gpu(p1, &by, &sk); uint64_t by1 = by;
#ifndef T_SNAP_GPU_PRE
    __typeof__(g_snap_gpu_stat) st = g_snap_gpu_stat;
#endif
    g_snap_gpu_pick = 0;
    int nf = file_sers(p1, s, 16);
    printf("  存下 %d 张 %llu 字节：", nf, (unsigned long long)by1); for (int i = 0; i < nf && i < 16; i++) printf(" %llu", (unsigned long long)s[i]);
    printf("（A1 %llu A2 %llu B %llu C %llu D %llu E %llu F %llu）\n", (unsigned long long)sa1, (unsigned long long)sa2, (unsigned long long)sb, (unsigned long long)sc, (unsigned long long)sd, (unsigned long long)se, (unsigned long long)sf);
    CHECK(nf == 3 && n1 == 3 && has(s, nf, sa1) && has(s, nf, sa2) && has(s, nf, sf), "① 存下的正好是 A1、A2、F（A1 / A2 同一张宿主贴图也各存一条：读档靠各自那条记录把序号绑回去）：%d 张（期望 3），A1 %s、A2 %s、F %s（期望都在）；B %s、C %s、D %s、E %s（期望都不在）", nf,
          has(s, nf, sa1) ? "在" : "不在", has(s, nf, sa2) ? "在" : "不在", has(s, nf, sf) ? "在" : "不在", has(s, nf, sb) ? "在" : "不在", has(s, nf, sc) ? "在" : "不在", has(s, nf, sd) ? "在" : "不在", has(s, nf, se) ? "在" : "不在");
    { nvn_hmap addr = {0}; nvn_hm_init(&addr, 8); pthread_mutex_lock(&g_smu);   // 读档那头的地址表 = 存档时写进 gfx_texaddr.bin 的那张
      for (uint32_t i = 0; i < g_snap_texaddr.cap; i++) if (nvn_hm_val_at(&g_snap_texaddr, i)) nvn_hm_put(&addr, nvn_hm_key_at_c(&g_snap_texaddr, i), nvn_hm_val_at(&g_snap_texaddr, i));
      pthread_mutex_unlock(&g_smu);
      int bad = 0; for (int i = 0; i < nf; i++) bad += !snap_gpu_addr_ok((const tex_t *)nvn_hm_get(&addr, &s[i]), s[i]);
      CHECK(!bad, "① 文件里每条记录都过读档那句判定（按地址表能建）：不过的 %d 条（期望 0）", bad);
      // ④ 读回：清零，按读档那几步（按地址建 → 写回）写回
      fill(ma, 0); g_snap_dead_tex = 0; int mk = 0; for (int i = 0; i < nf; i++) { const tex_t *t = nvn_hm_get(&addr, &s[i]); if (snap_gpu_addr_ok(t, s[i]) && tex_mtl(t)) mk++; }
      int put = 0, miss = 0; fr_restore_gpu(p1, &put, &miss);
      CHECK(mk == 3 && put == 3 && !miss && all_eq(ma, 0xA1), "④ 读回：按地址建 %d 张、写回 %d 张、没写回 %d 张（期望 3、3、0），A1 的贴图内容%s", mk, put, miss, all_eq(ma, 0xA1) ? "回到 0xA1" : "不对");
      nvn_hm_clear(&addr, NULL); }
#ifndef T_SNAP_GPU_PRE
    CHECK(st.all.n == 7 && st.uniq.n == 5 && st.keep.n == 3 && st.dup.n == 1 && st.held.n == 1 && st.noaddr.n == 1 && st.ext.n == 1 && st.pooldead.n == 1 && st.gone.n == 0,
          "② 账：候选 %u（7）、不同的宿主贴图 %u（5）、存 %u（3）；其中同贴图同键照存 %u（1）；不存：池登记 %u（1）、地址表没有 %u（1）、外部 %u（1）、池已释放 %u（1）、对象已收尾 %u（0）",
          st.all.n, st.uniq.n, st.keep.n, st.dup.n, st.held.n, st.noaddr.n, st.ext.n, st.pooldead.n, st.gone.n);
    CHECK(st.all.b == 7ull * W * W * 4 && st.keep.b == 3ull * W * W * 4 && st.shared.n == 3, "② 字节：候选 %llu（%d）、存 %llu（%d）；存的里面也在共享存储表 %u 张（3：A1、A2、F 都是那张共享贴图）",
          (unsigned long long)st.all.b, 7 * W * W * 4, (unsigned long long)st.keep.b, 3 * W * W * 4, st.shared.n);
#endif
    // ③ 帧录：挑选关着，照旧全存
    int n3 = fr_dump_gpu(p3, &by, &sk); nf = file_sers(p3, s, 16);
    CHECK(n3 == 7 && nf == 7 && has(s, nf, sb) && has(s, nf, se), "③ 帧录（挑选关着）照旧全存：%d 张（期望 7）", nf);
#ifndef T_SNAP_GPU_PRE
    g_snap_gpu_pick = 2; int n4 = fr_dump_gpu(p4, &by, &sk); st = g_snap_gpu_stat; g_snap_gpu_pick = 0;
    CHECK(n4 == 7 && st.keep.n == 3 && st.dup.n == 1 && st.held.n == 1, "③ S2A_SNAP_GPU_ALL 那一档（只记账）：存 %d 张（期望 7），账里读档能写回 %u 张（期望 3）", n4, st.keep.n);
#endif
    g_fr_read_stop = 0;
    unlink(p1); unlink(p3); unlink(p4); rmdir(dir);
    printf("%s t_nvn_snap_gpu：%u 项，%u 项不符\n", failures ? "✗" : "✓", checks, failures);
    return failures != 0;
} }
