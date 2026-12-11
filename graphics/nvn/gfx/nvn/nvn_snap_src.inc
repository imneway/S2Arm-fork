// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档：预排布贴图恢复时内容从哪来（gfx_pkgsrc.bin）。由 nvn_snap.inc 收进来（在 snap_put_pkg 之前）。
//
// 原先的存法：所有预排布贴图的显卡内容都存进 gfx_pkg.bin，恢复时先从游戏内存建出来，再把存的显卡内容盖回去，并整张标成「GPU 刚写过」。
// 问题：预排布贴图的内容本来就在游戏内存里，显卡上那份只在「下次取用」时才按脏页补上。游戏改了内容、还没再画到它就存档（菜单里排在屏幕外的行、
//   文字缓存里刚换了字的槽），存下的显卡内容是旧的；恢复时旧内容盖掉了刚从游戏内存建好的新内容，又被标成「GPU 写过」，之后只有游戏再改那几页才补得回来。
//   12-09 iPad 创之轨迹战斗里存的快照：735 张里 7 张文字贴图（1024×64）存的是旧字，其中一张游戏内存里是「白色點綴」、存的是
//   「以勾爪拉近敵人後…」；同一份快照清空 gfx_pkg.bin 再读，那一行显示正确。全新一局 592 张里真被显卡写过的只有 3 张，读一次档之后 592 张全被标成写过。
// 改法：存档时给每张记下来源（只记不是「照旧」的）：
//   · 以游戏内存为准（SNAP_SRC_GUEST）：显卡没写过的（pgpu 为空）；显卡写过、但平时这种情况会整张重传的（页哈希不可用、脏页表问不出来）。恢复时不写回、不标记。
//   · 按页补传（SNAP_SRC_PAGES）：显卡写过、之后游戏又改了其中几页还没传（同平时取用时的判法：上次核对之后写过 + 页哈希变了 + 写在显卡之后）。
//     恢复时照旧写回、标记，再把这几页从游戏内存按矩形补传。
//   · 照旧（不记）：稀疏池 / 放置式稀疏 / 没有脏页跟踪的、显卡写过且游戏之后没改的。
// 没有这个文件的快照（加这张表之前存的）全部照旧，里面已经存成旧内容的贴图读出来仍是旧的，等游戏改到那几页才更新。
// 文件格式：4 字节 "PSRC"，之后每条 { u64 序号; u32 种类; u32 页数 n; u64 页位图[(n + 63) / 64] }，只有按页补传的 n 非 0。
#define SNAP_SRC_MAGIC 0x43525350u   // "PSRC"
enum { SNAP_SRC_SAVED = 0, SNAP_SRC_GUEST = 1, SNAP_SRC_PAGES = 2 };
typedef struct { uint32_t kind, nbits, use; uint64_t *bits; } snap_src_e;

// 存档那一刻这一张该记成哪种（游戏线程已冻结）。bits：至少 (pk->nph + 63) / 64 个字，返回 SNAP_SRC_PAGES 时是要补传的页。t 可以是空（对象地址查不到）
static int snap_src_kind(NvPkg *pk, const tex_t *t, uint64_t *bits) {
    if (pk->sparse || pk->stex || !pk->span || !pk->nph) return SNAP_SRC_SAVED;
    if (!pk->pgpu) return SNAP_SRC_GUEST;
    if (!t) return SNAP_SRC_SAVED;
    uint32_t n = pk->nph; uint64_t rd = tex_rd_size(t);
    if (!nvn_dirty_since_span(pk->span, t->mem, rd, pk->stamp)) return SNAP_SRC_SAVED;   // 上次核对之后游戏没写过它的页
    if (!ph_usable(pk->ph, n) || nvn_dirty_written_pages(pk->span, t->mem, rd, pk->stamp, bits, n) != (long)n) return SNAP_SRC_GUEST;
    uint64_t *gens = calloc(n, sizeof *gens);
    if (!gens || nvn_dirty_page_gens(pk->span, t->mem, t->L.size, gens, n) != (long)n) { free(gens); return SNAP_SRC_GUEST; }
    int any = 0;
    for (uint32_t k = 0; k < n; k++) if (bits[k >> 6] >> (k & 63) & 1) {
        const uint8_t *lo; size_t m; page_span(t, k, &lo, &m);
        uint64_t h = span_readable(host_rd(lo), m) ? span_hash(host_rd(lo), m) : ~pk->ph[k];
        if (h != pk->ph[k] && gens[k] > pk->pgpu[k]) any = 1; else bits[k >> 6] &= ~(1ull << (k & 63));   // 这张自己的字节没变（同页邻居写的），或显卡写在后面：留给存下的显卡内容
    }
    free(gens); return any ? SNAP_SRC_PAGES : SNAP_SRC_SAVED;
}
// 存：0 成。*nguest / *npages = 记成两种的张数
static int snap_src_save(const char *dir, int *nguest, int *npages) {
    *nguest = *npages = 0;
    char p[1200]; snprintf(p, sizeof p, "%s/gfx_pkgsrc.bin", dir); FILE *f = fopen(p, "wb"); if (!f) return -1;
    uint32_t mg = SNAP_SRC_MAGIC; int ok = fwrite(&mg, 4, 1, f) == 1;
    __attribute__((objc_precise_lifetime)) NSMutableArray *objs = [NSMutableArray array]; uint64_t *sr = NULL; const tex_t **tv = NULL; size_t n = 0, cap = 0;
    pthread_mutex_lock(&g_smu);   // 锁里只拷出（序号, 对象, 对象地址），读游戏内存、算哈希、写文件都在锁外
    for (uint32_t i = 0; i < g_by_serial.cap; i++) if (nvn_hm_val_at(&g_by_serial, i)) { id o = (__bridge id)nvn_hm_val_at(&g_by_serial, i);
        if (![o isKindOfClass:[NvPkg class]] || !((NvPkg *)o)->tex) continue;
        if (n == cap) { size_t c = cap ? cap * 2 : 1024; uint64_t *a = realloc(sr, c * sizeof *a); if (a) sr = a; const tex_t **b = a ? realloc(tv, c * sizeof *b) : NULL; if (b) tv = b; if (!a || !b) { ok = 0; break; } cap = c; }
        memcpy(&sr[n], nvn_hm_key_at_c(&g_by_serial, i), 8); tv[n] = g_snap_texaddr.klen ? nvn_hm_get(&g_snap_texaddr, &sr[n]) : NULL; [objs addObject:o]; n++; }
    pthread_mutex_unlock(&g_smu);
    for (size_t k = 0; k < n && ok; k++) {
        NvPkg *pk = objs[k]; const tex_t *t = tv[k];
        // 对象还活着才读它（同 gfx_texaddr 那一步和恢复时 snap_tex_live 的判法）：对象可读、序号还是它、它的内存池还在
        if (t && !(span_readable(t, sizeof *t) && t->serial == sr[k] && (!t->pool || (span_readable(t->pool, sizeof *t->pool) && t->pool->magic == MAGIC('P', 'O', 'O', 'L'))))) t = NULL;
        size_t nw = ((size_t)pk->nph + 63) / 64; uint64_t *bits = calloc(nw + 1, sizeof *bits);
        int kind = bits ? snap_src_kind(pk, t, bits) : SNAP_SRC_SAVED;
        if (kind != SNAP_SRC_SAVED) { uint32_t hd[2] = {(uint32_t)kind, kind == SNAP_SRC_PAGES ? pk->nph : 0};
            ok = fwrite(&sr[k], 8, 1, f) == 1 && fwrite(hd, sizeof hd, 1, f) == 1 && (!hd[1] || fwrite(bits, sizeof *bits, nw, f) == nw);
            if (kind == SNAP_SRC_GUEST) (*nguest)++; else (*npages)++; }
        free(bits);
    }
    free(sr); free(tv);
    return fclose(f) == 0 && ok ? 0 : -1;
}

// 恢复：序号 → 记录。只在一次恢复里用（snap_src_load … snap_src_done），都在恢复那条线程上
static nvn_hmap g_snap_src = {.klen = 8};
static int g_snap_src_has, g_snap_src_guest, g_snap_src_pages, g_snap_src_bad;   // 有没有来源表、按游戏内存为准没写回的张数、按页补传的张数、补传没成的张数（日志）
static void snap_src_rel(void *v) { snap_src_e *e = v; free(e->bits); free(e); }
static void snap_src_done(void) { nvn_hm_clear(&g_snap_src, snap_src_rel); g_snap_src.klen = 8; }
static void snap_src_load(const char *dir) {
    snap_src_done(); g_snap_src_has = g_snap_src_guest = g_snap_src_pages = g_snap_src_bad = 0;
    char p[1200]; snprintf(p, sizeof p, "%s/gfx_pkgsrc.bin", dir); FILE *f = fopen(p, "rb"); if (!f) return;   // 加这张表之前存的快照：全部照旧
    uint32_t mg = 0, hd[2]; uint64_t ser;
    if (fread(&mg, 4, 1, f) == 1 && mg == SNAP_SRC_MAGIC) { g_snap_src_has = 1;
        while (fread(&ser, 8, 1, f) == 1 && fread(hd, sizeof hd, 1, f) == 1) {
            snap_src_e *e = calloc(1, sizeof *e); size_t nw = ((size_t)hd[1] + 63) / 64; if (!e) break;
            e->kind = hd[0]; e->nbits = hd[1];
            if (nw && (hd[1] > (1u << 24) || !(e->bits = calloc(nw, sizeof *e->bits)) || fread(e->bits, sizeof *e->bits, nw, f) != nw)) { snap_src_rel(e); MLOG("【红】 即时存档恢复：预排布贴图来源表读到一半断了，后面的照旧写回"); break; }
            nvn_hm_put(&g_snap_src, &ser, e); } }
    fclose(f);
}
// 这一张恢复时怎么办：SNAP_SRC_GUEST = 不写回（调用方跳过这条记录）；SNAP_SRC_PAGES = 照旧写回，写回做完后 snap_src_rects 补传；SNAP_SRC_SAVED = 照旧。
//   按页补传走平时那条矩形重传（pkg_upload_rects），它不能用的情况（存成了别的格式、放大 / 缩小过的存储）平时是整张重传，这里同样改成以游戏内存为准
static int snap_src_take(uint64_t ser, const tex_t *t, NvPkg *pk) {
    snap_src_e *e = g_snap_src.n ? nvn_hm_get(&g_snap_src, &ser) : NULL; if (!e) return SNAP_SRC_SAVED;
    if (e->kind == SNAP_SRC_GUEST) { g_snap_src_guest++; return SNAP_SRC_GUEST; }
    if (e->kind != SNAP_SRC_PAGES) return SNAP_SRC_SAVED;
    int bw, bh, ubpp; uint32_t upf;
    if (e->nbits != pk->nph || (rs_up_on() && rs_state(pk->tex) == RS_SCALED) || pk->tex.width < t->d.width || pk->tex.height < t->d.height
        || !nvn_fmt_bpb(t->d.format, &bw, &bh) || fmt_unpack(t->d.format, &upf, &ubpp)) { g_snap_src_guest++; return SNAP_SRC_GUEST; }
    e->use = 1; return SNAP_SRC_PAGES;
}
// 写回全部做完之后：记成按页补传的，把那几页从游戏内存按矩形传进贴图；有这种贴图或有没写回的贴图都要等上传做完
//   （后面几步恢复还会写别的贴图，顺序不能乱；没写回的那些在 tex_mtl 里从游戏内存传的那一批原先靠写回前那一次 snap_up_sync 带上，
//   一份快照里全是这种贴图时没人交批次，紧接着再存档会读到还没传完的贴图）
static void snap_src_rects(nvn_hmap *addr) {
    int did = 0;
    for (uint32_t i = 0; i < g_snap_src.cap; i++) { snap_src_e *e = nvn_hm_val_at(&g_snap_src, i); if (!e || !e->use) continue;
        uint64_t ser; memcpy(&ser, nvn_hm_key_at_c(&g_snap_src, i), 8); e->use = 0;
        const tex_t *t = nvn_hm_get(addr, &ser); __unsafe_unretained id o = tex_get(ser); NvPkg *pk = [o isKindOfClass:[NvPkg class]] ? (NvPkg *)o : nil;
        if (!t || !pk || !pk->tex) { g_snap_src_bad++; continue; }
        rect_list L = {0};
        for (uint32_t k = 0; k < e->nbits; k++) if (e->bits[k >> 6] >> (k & 63) & 1) { const uint8_t *lo; size_t m; page_span(t, k, &lo, &m);
            if (m) tex_bytes_rects(t, (uint64_t)(lo - t->mem), (uint64_t)(lo - t->mem) + m, rect_add, &L); }
        if (L.n && pkg_upload_rects(t, pk->tex, &L)) g_snap_src_bad++; else g_snap_src_pages++;
        free(L.r); did = 1; }
    if (did || g_snap_src_guest) snap_up_sync();
}
