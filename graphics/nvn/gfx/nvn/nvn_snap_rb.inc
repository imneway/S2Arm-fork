// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档图形层：显卡里的贴图成批读回、成批压缩（nvn_snap.inc 在 nvn_snap_save 之前包含）。
//   iPad Pro 11 M4 创の軌跡（12-07 / 12-08）：游戏停住的 2.4～6.0 秒里图形层占 1.5～2.1 秒，几乎全在三份贴图文件上——
//     gfx_gpu 35 张 264 MB 0.30～0.52 秒、gfx_pkg 415～514 张 85～103 MB 0.45～0.57 秒、gfx_alias 550 张（共享存储 38 + 已销毁环 512）323～369 MB 0.71～1.09 秒。
//   逐张的存法（fr_dump_gpu / snap_dump_plain / snap_dump_pkg / snap_alias_save）一张一张做：建读回缓冲 → 一条命令缓冲、提交、等 GPU 做完 → 压缩 → 写文件，
//     约 1000 张就是约 1000 次「提交再等」；压缩按 256 KiB 分块并行，小贴图（预排布的平均 200 KB）只有一块，等于单线程。
//     恢复那边早已是成批（snap_put_pkg：「621 张 0.44–0.57 s，几乎全是逐张等 GPU」），存这边没改。
//   这里的存法：贴图按原顺序分批（一批读回缓冲合计不超过 g_rb_cap = 64 MB、不超过 256 张），一批的拷贝编进同一条命令缓冲、等一次；
//     读回后这一批所有贴图的所有压缩块摊进同一次 dispatch_apply；再按原顺序写文件。写出的字节与逐张的存法逐字节相同（单测 t_nvn_snap_rb 比），恢复那边一行不改。
//   逐张的那四个函数原样留着：S2A_SNAP_RB=0 走它们（关掉这里）；单测拿它们当对照。改了它们的文件格式，单测变红，照着改这里。
//   读不成的处理同逐张：记 g_fr_read_lost（这份存档判没存成、上一份原样保留），之后不再读回。一批共用的那条命令缓冲没交 / 报错：这一批都算没读成。
//   会被系统清掉内容的贴图（预排布、已销毁环里的预排布）：问「内容还在不在」、钉住、读回、标回，这一批全程持 g_bg_purge_mu（逐张时是逐张持）；压缩、写文件在锁外。
enum { FR_RB_GPU = 0, FR_RB_TEX = 1, FR_RB_AL = 2 };   // 判定照哪个逐张函数：fr_dump_gpu（认多重采样）/ snap_dump_tex / snap_al_dump（不存缓冲视图、父贴图视图，记录里不带序号）
enum { FR_RB_MAX_N = 256 };
typedef struct { uint8_t *c; uint32_t *cl; uint32_t nc; int good; compression_algorithm algo; } fr_ctex;   // 一张贴图压好的分块体（good = 0：压不小，原样存）
typedef struct {
    __unsafe_unretained id<MTLTexture> t;   // 调用方持住；nil = 这一项没有贴图可存
    uint64_t ser; uint8_t mode, chk;        // 调用方填：序号、判定照哪种、要不要先问显卡内容还在不在（会被系统清掉的那类）
    uint8_t gone, pin, st;                  // gone：显卡内容已经没了；st：0 不存 / 2 待读 / 1 读回了
    fr_tex_hd hd; uint64_t tot; void *buf; fr_ctex c;   // buf：持着的读回缓冲（MTLBuffer）
} fr_rb;
static struct { int n, batches; uint64_t bytes; double alloc, gpu, pack, put; } g_rb_stat;   // 一份文件的账（日志）
#define FR_RB_CAP (64ull << 20)
static uint64_t g_rb_cap = FR_RB_CAP;   // 一批读回缓冲合计上限（单测改小）。64 MB：压缩缓冲按原长分、压不动的内容会写满，读回缓冲 + 压缩缓冲最坏同时 128 MB
//   （同恢复那边一批暂存的上限；单张超过的照旧单独一批，同逐张时）。压好的那些读回缓冲当场放（写文件只用压缩体）
static double rb_now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e9; }
static int snap_rb_on(void) { const char *e = getenv("S2A_SNAP_RB"); return !(e && *e == '0'); }

// 压（分三步，一批贴图的所有块摊在同一次 dispatch_apply 里）、写一张：合起来写出的字节 = nvn_frame_rec.inc fr_w_tex（分块、判据、顺序逐句相同；单测逐字节比）。
//   不能外层按张、内层再按块各起一次 dispatch_apply：嵌套的那一层是串行跑的，一张几十 MB 的渲染目标就成了单线程压
//   （Mac 12-08 创の軌跡 gfx_alias 151 MB：嵌套 0.21 秒，逐张按块并行整层才 0.06 秒）
static uint32_t fr_tex_pack_begin(fr_tex_hd *hd, uint64_t n, fr_ctex *o) {   // 分好压缩缓冲，回块数（0 = 不压：太小 / 太大 / 缓冲分不出）
    memset(o, 0, sizeof *o); hd->bytes = n; hd->pad = 0;
    uint32_t nc = n > 4096 && n < 0x7FFFFFFFull ? (uint32_t)((n + FR_CHUNK - 1) / FR_CHUNK) : 0;
    uint8_t *c = nc ? malloc(n) : NULL; uint32_t *cl = nc ? calloc(nc, 4) : NULL;
    if (!c || !cl) { free(c); free(cl); return 0; }
    o->c = c; o->cl = cl; o->nc = nc; o->good = 1; o->algo = fr_tex_algo(); return nc;   // 压法在这里（逐张、不并行）取好，各块照它压
}
static void fr_tex_pack_chunk(const void *p, uint64_t n, fr_ctex *o, uint32_t k) {   // 压第 k 块（各块互不相干，可并行）；压不小记 good = 0
    uint64_t o2 = (uint64_t)k * FR_CHUNK, m = n - o2 < FR_CHUNK ? n - o2 : FR_CHUNK;
    size_t r = compression_encode_buffer(o->c + o2, m, (const uint8_t *)p + o2, m, NULL, o->algo);   // 同 fr_w_tex，缺省 LZ4（nvn_frame_rec.inc fr_tex_algo）
    if (!r || r >= m) __atomic_store_n(&o->good, 0, __ATOMIC_RELAXED); else o->cl[k] = (uint32_t)r;
}
static void fr_tex_pack_end(fr_tex_hd *hd, uint64_t n, fr_ctex *o) {   // 定压不压：有一块压不小、或加上块表后不比原长小 → 原样存
    uint64_t tot = 0; for (uint32_t k = 0; k < o->nc; k++) tot += o->cl[k];
    if (!o->nc || !o->good || !(4 + 4ull * o->nc + tot < n)) { free(o->c); free(o->cl); memset(o, 0, sizeof *o); return; }
    hd->pad = (uint32_t)(4 + 4ull * o->nc + tot);
}
static void fr_tex_pack(fr_tex_hd *hd, const void *p, uint64_t n, fr_ctex *o) {   // 一张（单测用）
    uint32_t nc = fr_tex_pack_begin(hd, n, o); fr_ctex *oo = o;
    if (nc) dispatch_apply(nc, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t k) { fr_tex_pack_chunk(p, n, oo, (uint32_t)k); });
    fr_tex_pack_end(hd, n, o);
}
static int fr_tex_put(FILE *f, const fr_tex_hd *hd, const void *p, uint64_t n, fr_ctex *o) {
    int ok = fr_w(f, hd, sizeof *hd);
    if (ok && o->good) { ok = fr_w(f, &o->nc, 4) && fr_w(f, o->cl, 4ull * o->nc); for (uint32_t k = 0; ok && k < o->nc; k++) ok = fr_w(f, o->c + (uint64_t)k * FR_CHUNK, o->cl[k]); }
    else if (ok) ok = fr_w(f, p, n);
    free(o->c); free(o->cl); memset(o, 0, sizeof *o); return ok;
}
// 定这一张存不存、多大（不碰显卡，可重复调）：判定逐句照 r->mode 指的那个逐张函数开头
static void fr_rb_plan(fr_rb *r) {
    id<MTLTexture> t = r->t; r->st = 0; r->tot = 0; if (!t) return;
    fr_tex_hd hd = {r->mode == FR_RB_AL ? 0 : r->ser, (uint32_t)t.textureType, (uint32_t)t.pixelFormat, (uint32_t)t.width, (uint32_t)t.height, (uint32_t)t.depth, (uint32_t)fr_slices(t), (uint32_t)t.mipmapLevelCount,
                    FR_TK_PLAIN, (uint32_t)t.sampleCount};
    uint64_t tot = 0;
    if (r->mode == FR_RB_AL && (t.buffer || t.parentTexture)) return;
    if (t.sampleCount > 1) {
        if (r->mode != FR_RB_GPU || !fr_ms_ok(t)) return;
        hd.kind = FR_TK_MS; tot = fr_ms_bytes(t);
    } else {
        hd.nplane = (uint32_t)fr_planes(t.pixelFormat, hd.pl); if (!hd.nplane) return;
        for (uint32_t q = 0; q < hd.nplane; q++) for (NSUInteger l = 0; l < t.mipmapLevelCount; l++) tot += fr_plane_bytes(&hd.pl[q], MAX(1, t.width >> l), MAX(1, t.height >> l), MAX(1, t.depth >> l)) * hd.layers;
    }
    if (tot > (256ull << 20) || (!tot && r->mode != FR_RB_GPU)) return;
    r->hd = hd; r->tot = tot; r->st = 2;
}
static void fr_rb_drop(fr_rb *r) { if (r->buf) { CFRelease(r->buf); r->buf = NULL; } free(r->c.c); free(r->c.cl); memset(&r->c, 0, sizeof r->c); if (r->st) r->st = 0; }
// 读回一批（待读的那些）：各建一块读回缓冲；单采样的拷贝编进同一条命令缓冲、等一次；多重采样的照旧各走各的着色器读回（fr_ms_read）
static void fr_rb_read(fr_rb *v, int n) {
    double t0 = rb_now();
    for (int i = 0; i < n; i++) { fr_rb *r = &v[i]; if (r->st != 2) continue;
        if (FR_READ_STOPPED) { r->st = 0; continue; }
        id<MTLBuffer> b = [g_dev newBufferWithLength:r->tot options:MTLResourceStorageModeShared];
        if (!b) { fr_read_lost("读回缓冲建不出来"); r->st = 0; continue; }
        r->buf = (void *)CFBridgingRetain(b); }
    double t1 = rb_now(); g_rb_stat.alloc += t1 - t0;
    id<MTLCommandBuffer> cb = nil; id<MTLBlitCommandEncoder> be = nil;
    for (int i = 0; i < n; i++) { fr_rb *r = &v[i]; if (r->st != 2) continue;
        if (FR_READ_STOPPED) { fr_rb_drop(r); continue; }
        id<MTLBuffer> b = (__bridge id<MTLBuffer>)r->buf;
        if (r->hd.kind == FR_TK_MS) { if (fr_ms_read(r->t, b)) r->st = 1; else fr_rb_drop(r); continue; }
        if (!cb) { cb = [g_q commandBuffer]; be = [cb blitCommandEncoder]; }
        fr_blit_planes_enc(be, r->t, &r->hd, b, 1); }
    int ok = 0;
    if (cb) { [be endEncoding]; ok = !FR_READ_STOPPED && fr_cb_read(cb); }   // 这一批里已有读不成的（多重采样那条路）：不交了，同逐张时「第一次没读成后不再读回」
    for (int i = 0; i < n; i++) { fr_rb *r = &v[i]; if (r->st != 2) continue; if (ok) r->st = 1; else fr_rb_drop(r); }
    g_rb_stat.gpu += rb_now() - t1;
}
// 写一张读回了的（记录头 + 内容；调用方先写自己那几个字节）
static int fr_rb_put(FILE *f, fr_rb *r) {
    double t0 = rb_now(); int ok = fr_tex_put(f, &r->hd, r->buf ? [(__bridge id<MTLBuffer>)r->buf contents] : NULL, r->tot, &r->c);   // 压好的不读原内容（读回缓冲已放）
    g_rb_stat.put += rb_now() - t0; g_rb_stat.n++; g_rb_stat.bytes += r->tot; return ok;
}
// 按原顺序分批：定哪些存 → 读回 → 并行压缩 → 逐项交给 emit（它按文件格式写这一项：r->st == 1 的调 fr_rb_put，别的写「没存」）。
//   lock = 1：这一批从问内容在不在到标回持 g_bg_purge_mu。emit 回 0 = 写失败，之后的不再写。回 1 = 全部写成
static int fr_rb_batches(fr_rb *v, int n, int lock, int (^emit)(int i, fr_rb *r)) {
    int ok = 1;
    for (int i0 = 0; ok && i0 < n;) { @autoreleasepool {   // 一批一个自动释放池：读回缓冲、命令缓冲当批放（同逐张时每张一个池的用意）
        int i1 = i0; uint64_t sum = 0;
        if (lock) pthread_mutex_lock(&g_bg_purge_mu);
        for (; i1 < n && i1 - i0 < FR_RB_MAX_N; i1++) { fr_rb *r = &v[i1];
            fr_rb_plan(r);
            if (r->st == 2 && sum && sum + r->tot > g_rb_cap) { r->st = 0; break; }   // 放不进这一批：留给下一批（那时重新定）
            if (r->t && r->chk) { int pin = 0; r->gone = (uint8_t)snap_tex_gone(r->t, &pin); r->pin = (uint8_t)pin; if (r->gone) r->st = 0; }
            if (r->st == 2) sum += r->tot; }
        fr_rb_read(v + i0, i1 - i0);
        for (int i = i0; i < i1; i++) if (v[i].pin) { [v[i].t setPurgeableState:MTLPurgeableStateVolatile]; v[i].pin = 0; }   // 读完标回可清除（瘦身不因存快照失效）
        if (lock) pthread_mutex_unlock(&g_bg_purge_mu);
        if (s2a_snap_progress) s2a_snap_progress(NULL);   // 看门狗心跳 + 逐层实占采样
        double t0 = rb_now(); fr_rb *b0 = v + i0;
        int bn = i1 - i0; uint32_t *first = calloc((size_t)bn + 1, sizeof *first); const void **src = calloc((size_t)bn + 1, sizeof *src);   // first[k]：第 k 张的第一块在整批里排第几
        if (first && src) {
            for (int k = 0; k < bn; k++) { fr_rb *r = &b0[k]; uint32_t nc = 0;
                if (r->st == 1) { src[k] = [(__bridge id<MTLBuffer>)r->buf contents]; nc = fr_tex_pack_begin(&r->hd, r->tot, &r->c); }
                first[k + 1] = first[k] + nc; }
            if (first[bn]) dispatch_apply(first[bn], dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t j) {
                int lo = 0, hi = bn - 1; while (lo < hi) { int mid = (lo + hi + 1) / 2; if (first[mid] <= j) lo = mid; else hi = mid - 1; }   // 第 j 块属于哪一张：满足 first[lo] ≤ j 的最大 lo（块数为 0 的张 first 与下一张相同，取最大的正好跳过它们）
                fr_tex_pack_chunk(src[lo], b0[lo].tot, &b0[lo].c, (uint32_t)(j - first[lo])); });
            for (int k = 0; k < bn; k++) if (b0[k].st == 1) { fr_tex_pack_end(&b0[k].hd, b0[k].tot, &b0[k].c); if (b0[k].c.good && b0[k].buf) { CFRelease(b0[k].buf); b0[k].buf = NULL; } }   // 压好了：读回缓冲不再用
        } else for (int k = 0; k < bn; k++) if (b0[k].st == 1) { b0[k].hd.bytes = b0[k].tot; b0[k].hd.pad = 0; }   // 表分不出：这一批原样存
        free(first); free(src);
        g_rb_stat.pack += rb_now() - t0;
        if (s2a_snap_progress) s2a_snap_progress(NULL);
        for (int i = i0; i < i1; i++) { if (ok) ok = emit(i, &v[i]) != 0; fr_rb_drop(&v[i]); }
        g_rb_stat.batches++; i0 = i1;
        if (s2a_snap_progress) s2a_snap_progress(NULL);
    } }
    return ok;
}
static void fr_rb_begin(void) { memset(&g_rb_stat, 0, sizeof g_rb_stat); }
static void fr_rb_log(const char *what) {
    MLOG("即时存档拆账（图形 %s）：成批读回 %d 张 %.0f MB、分 %d 批；建读回缓冲 %.2f、等显卡 %.2f、压缩 %.2f、写文件 %.2f 秒", what, g_rb_stat.n, g_rb_stat.bytes / 1048576.0, g_rb_stat.batches,
         g_rb_stat.alloc, g_rb_stat.gpu, g_rb_stat.pack, g_rb_stat.put);
}

// ---- 四份文件：格式、判定、统计逐项照同名的逐张函数（去掉 _rb），只把「逐张读回」换成上面的分批 ----
// = nvn_frame_rec.inc fr_dump_gpu
static int fr_dump_gpu_rb(const char *path, uint64_t *bytes, int *skipped) {
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    uint32_t mg = FR_GPU_MAGIC; if (!fr_w(f, &mg, 4)) { fclose(f); return -1; }
    __attribute__((objc_precise_lifetime)) NSMutableArray *objs = [NSMutableArray array]; NSMutableArray<NSNumber *> *sers = [NSMutableArray array];   // objs 持住贴图到函数末尾：v[].t 不持有（不加这句，优化后可能在分批之前就放掉）
    pthread_mutex_lock(&g_smu);
    for (uint32_t i = 0; i < g_by_serial.cap; i++) if (nvn_hm_val_at(&g_by_serial, i)) { uint64_t s; memcpy(&s, nvn_hm_key_at_c(&g_by_serial, i), 8); [sers addObject:@(s)]; [objs addObject:(__bridge id)nvn_hm_val_at(&g_by_serial, i)]; }
    pthread_mutex_unlock(&g_smu);
    size_t n = objs.count; fr_rb *v = calloc(n + 1, sizeof *v); int m = 0; *bytes = 0; *skipped = 0;
    if (!v) { fclose(f); return -1; }
    for (size_t k = 0; k < n; k++) {
        id o = objs[k]; if (![o conformsToProtocol:@protocol(MTLTexture)]) continue;
        id<MTLTexture> t = o;
        if (!(t.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) || t.buffer || t.parentTexture) continue;
        v[m].t = t; v[m].ser = sers[k].unsignedLongLongValue; v[m].mode = FR_RB_GPU; m++;
    }
    __block int saved = 0, sk = 0; __block uint64_t by = 0; fr_rb_begin();
    int ok = fr_rb_batches(v, m, 0, ^int(int i, fr_rb *r) { (void)i; if (r->st != 1) { sk++; return 1; } if (!fr_rb_put(f, r)) return 0; by += r->tot; saved++; return 1; });
    free(v); *bytes = by; *skipped = sk; fr_rb_log("gfx_gpu");
    if (!ok) { fclose(f); return -1; }
    return fclose(f) == 0 ? saved : -1;
}
// = nvn_snap.inc snap_dump_plain
static int snap_dump_plain_rb(const char *path, uint64_t *bytes, int *skipped) {
    FILE *f = fopen(path, "wb"); if (!f) return -1; *bytes = 0; *skipped = 0;
    __attribute__((objc_precise_lifetime)) NSMutableArray *objs = [NSMutableArray array]; NSMutableArray<NSNumber *> *sers = [NSMutableArray array];   // objs 持住贴图到函数末尾：v[].t 不持有（不加这句，优化后可能在分批之前就放掉）
    pthread_mutex_lock(&g_smu);
    for (uint32_t i = 0; i < g_by_serial.cap; i++) if (nvn_hm_val_at(&g_by_serial, i)) { id o = (__bridge id)nvn_hm_val_at(&g_by_serial, i);
        if (![o conformsToProtocol:@protocol(MTLTexture)]) continue; id<MTLTexture> t = o;
        if ((t.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) || t.buffer || t.parentTexture || t.storageMode != MTLStorageModePrivate) continue;
        uint64_t sr; memcpy(&sr, nvn_hm_key_at_c(&g_by_serial, i), 8); [sers addObject:@(sr)]; [objs addObject:o]; }
    pthread_mutex_unlock(&g_smu);
    int m = (int)objs.count; fr_rb *v = calloc((size_t)m + 1, sizeof *v); if (!v) { fclose(f); return -1; }
    for (int k = 0; k < m; k++) { v[k].t = objs[(NSUInteger)k]; v[k].ser = sers[(NSUInteger)k].unsignedLongLongValue; v[k].mode = FR_RB_TEX; }
    __block int saved = 0, sk = 0; __block uint64_t by = 0; fr_rb_begin();
    int ok = fr_rb_batches(v, m, 0, ^int(int i, fr_rb *r) { (void)i; if (r->st != 1) { sk++; return 1; } if (!fr_rb_put(f, r)) return 0; by += r->tot; saved++; return 1; });
    free(v); *bytes = by; *skipped = sk; if (m) fr_rb_log("gfx_plain");
    if (!ok) { fclose(f); return -1; }
    return fclose(f) == 0 ? saved : -1;
}
// = nvn_snap.inc snap_dump_pkg
static int snap_dump_pkg_rb(const char *path, uint64_t *bytes) {
    FILE *f = fopen(path, "wb"); if (!f) return -1; *bytes = 0; g_snap_pkg_gone = 0;
    __attribute__((objc_precise_lifetime)) NSMutableArray *objs = [NSMutableArray array]; NSMutableArray<NSNumber *> *sers = [NSMutableArray array];   // objs 持住贴图到函数末尾：v[].t 不持有（不加这句，优化后可能在分批之前就放掉）
    pthread_mutex_lock(&g_smu);
    { uint64_t c[3] = {0}, b[3] = {0};   // 统计：预排布贴图 全部 / 稀疏池 / GPU 写过（张数、显存字节）
      for (uint32_t i = 0; i < g_by_serial.cap; i++) if (nvn_hm_val_at(&g_by_serial, i)) { id o = (__bridge id)nvn_hm_val_at(&g_by_serial, i); if (![o isKindOfClass:[NvPkg class]] || !((NvPkg *)o)->tex) continue;
          NvPkg *pk = o; uint64_t sz = pk->tex.allocatedSize; c[0]++; b[0] += sz; if (pk->sparse) { c[1]++; b[1] += sz; } if (pk->pgpu) { c[2]++; b[2] += sz; } }
      MLOG("即时存档统计：预排布贴图 %llu 张 %.0f MB；其中稀疏池 %llu 张 %.0f MB、GPU 写过 %llu 张 %.0f MB", (unsigned long long)c[0], b[0] / 1048576.0, (unsigned long long)c[1], b[1] / 1048576.0, (unsigned long long)c[2], b[2] / 1048576.0); }
    for (uint32_t i = 0; i < g_by_serial.cap; i++) if (nvn_hm_val_at(&g_by_serial, i)) { id o = (__bridge id)nvn_hm_val_at(&g_by_serial, i);
        if ([o isKindOfClass:[NvPkg class]] && ((NvPkg *)o)->tex) { uint64_t sr; memcpy(&sr, nvn_hm_key_at_c(&g_by_serial, i), 8); [sers addObject:@(sr)]; [objs addObject:o]; } }
    pthread_mutex_unlock(&g_smu);
    int m = (int)objs.count; fr_rb *v = calloc((size_t)m + 1, sizeof *v); if (!v) { fclose(f); return -1; }
    for (int k = 0; k < m; k++) { v[k].t = ((NvPkg *)objs[(NSUInteger)k])->tex; v[k].ser = sers[(NSUInteger)k].unsignedLongLongValue; v[k].mode = FR_RB_TEX; v[k].chk = 1; }
    __block int saved = 0, gone = 0; __block uint64_t by = 0; fr_rb_begin();
    int ok = fr_rb_batches(v, m, 1, ^int(int i, fr_rb *r) { (void)i; if (r->gone) { gone++; return 1; } if (r->st != 1) return 1; if (!fr_rb_put(f, r)) return 0; by += r->tot; saved++; return 1; });
    free(v); *bytes = by; g_snap_pkg_gone = gone; fr_rb_log("gfx_pkg");
    if (!ok) { fclose(f); return -1; }
    return fclose(f) == 0 ? saved : -1;
}
// = nvn_snap.inc snap_alias_save（逐张时先写「有内容」再按读回结果回头改写那一个字节；这里读回在前，那个字节一次写对，落盘的字节相同）
static int snap_alias_save_rb(const char *path) {
    FILE *f = fopen(path, "wb"); if (!f) return -1;
    __attribute__((objc_precise_lifetime)) NSMutableArray *objs = [NSMutableArray array]; NSMutableData *keys = [NSMutableData data]; __attribute__((objc_precise_lifetime)) NSMutableArray *gobj = [NSMutableArray array]; NSMutableData *gser = [NSMutableData data];
    pthread_mutex_lock(&g_smu);
    for (uint32_t i = 0; i < g_alias.cap; i++) if (nvn_hm_val_at(&g_alias, i)) { [keys appendBytes:nvn_hm_key_at_c(&g_alias, i) length:sizeof(alias_key)]; [objs addObject:(__bridge id)nvn_hm_val_at(&g_alias, i)]; }
    for (unsigned r = 0; r < NGHOST; r++) { uint64_t k = g_ghost_ring[(g_ghost_next + r) % NGHOST]; id o = k ? hm_get_id(&g_ghost, &k) : nil; if (o) { [gser appendBytes:&k length:8]; [gobj addObject:o]; } }   // 由旧到新
    pthread_mutex_unlock(&g_smu);
    uint32_t n = (uint32_t)objs.count, ng = (uint32_t)gobj.count; __block uint32_t sv = 0, sk = 0, gs = 0, ga = 0, gk = 0; __block uint64_t bytes = 0;
    fr_rb *v = calloc((size_t)n + ng + 1, sizeof *v); uint32_t *ai = malloc(((size_t)ng + 1) * sizeof *ai); uint8_t *pkg = calloc((size_t)ng + 1, 1);
    if (!v || !ai || !pkg) { free(v); free(ai); free(pkg); fclose(f); return -1; }
    for (uint32_t i = 0; i < n; i++) { id o = objs[i]; if ([o conformsToProtocol:@protocol(MTLTexture)]) { v[i].t = o; v[i].mode = FR_RB_AL; } }
    for (uint32_t i = 0; i < ng; i++) {
        id o = gobj[i]; ai[i] = UINT32_MAX;
        for (uint32_t j = 0; j < n; j++) if (objs[j] == o) { ai[i] = j; break; }
        if (ai[i] != UINT32_MAX) continue;                                                   // 指共享表：只记第几项
        if ([o conformsToProtocol:@protocol(MTLTexture)]) { v[n + i].t = o; v[n + i].mode = FR_RB_AL; continue; }
        id<MTLTexture> po = [o isKindOfClass:[NvPkg class]] ? ((NvPkg *)o)->tex : nil;         // 预排布贴图（已销毁）：存它的显卡内容；内容已经没了的不存
        if (po) { v[n + i].t = po; v[n + i].mode = FR_RB_AL; v[n + i].chk = 1; pkg[i] = 1; }
    }
    const uint8_t *kb = keys.bytes, *gb = gser.bytes; fr_rb_begin();
    int ok = fr_w(f, &n, 4);
    ok = ok && fr_rb_batches(v, (int)n, 0, ^int(int i, fr_rb *r) {
        id o = objs[(NSUInteger)i]; uint8_t has = r->st == 1; const alias_key *kk = (const alias_key *)(kb + (size_t)i * sizeof(alias_key));
        int w = fr_w(f, kk, sizeof(alias_key)) && fr_w(f, &has, 1);
        if (w && has) { id<MTLTexture> t = r->t; snap_al_x x = {t.usage, t.storageMode, 0}; MTLTextureSwizzleChannels sw = t.swizzle; memcpy(&x.swz, &sw, sizeof sw); w = fr_w(f, &x, sizeof x) && fr_rb_put(f, r); }
        if (!w) return 0;
        if (has) { sv++; bytes += r->tot; }
        else { sk++; id<MTLTexture> mt = [o conformsToProtocol:@protocol(MTLTexture)] ? o : nil;
            MLOG("即时存档诊断：共享贴图不存 池 %#llx+%#llx NVN 格式 %#x %ux%u 级 %u；Metal 格式 %d 采样 %d 类型 %d 用途 %#lx%s", (unsigned long long)kk->pool, (unsigned long long)kk->off, kk->d.format, kk->d.width, kk->d.height, kk->d.levels,
                 mt ? (int)mt.pixelFormat : -1, mt ? (int)mt.sampleCount : -1, mt ? (int)mt.textureType : -1, mt ? (unsigned long)mt.usage : 0ul, mt ? "" : "（不是贴图）"); }
        return 1; });
    ok = ok && fr_w(f, &ng, 4);
    fr_rb *gv = v + n;
    ok = ok && fr_rb_batches(gv, (int)ng, 1, ^int(int i, fr_rb *r) {
        uint64_t ser; memcpy(&ser, gb + (size_t)i * 8, 8);
        uint8_t kind = ai[i] != UINT32_MAX ? 1 : r->st == 1 ? (pkg[i] ? 3 : 2) : 0;
        int w = fr_w(f, &ser, 8) && fr_w(f, &kind, 1);
        if (w && kind == 1) { w = fr_w(f, &ai[i], 4); ga++; }
        else if (w && kind) { id<MTLTexture> t = r->t; snap_al_x x = {t.usage, t.storageMode, 0}; MTLTextureSwizzleChannels sw = t.swizzle; memcpy(&x.swz, &sw, sizeof sw);
            w = fr_w(f, &x, sizeof x) && fr_rb_put(f, r); if (w) { gs++; bytes += r->tot; } }
        else if (w) gk++;
        return w; });
    free(v); free(ai); free(pkg); fr_rb_log("gfx_alias");
    ok = fclose(f) == 0 && ok;
    MLOG("%s即时存档：共享存储贴图 %u 张（存内容 %u、不存 %u），已销毁贴图环 %u 个（指共享表 %u、单存 %u、不存 %u），共 %.0f MB", ok ? "" : "【红】", n, sv, sk, ng, ga, gs, gk, bytes / 1048576.0);
    return ok ? 0 : -1;
}
