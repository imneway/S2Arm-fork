// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档 gfx_gpu.bin 只存读档那头会写回的 GPU 私有贴图（nvn_snap.inc 在 snap_tex_live 之后收进来）。
//
// 原来的存法（nvn_frame_rec.inc fr_dump_gpu，原是帧录的函数）：序号表 g_by_serial 里所有能当渲染目标 / 能被着色器写的宿主贴图全存，
//   不看这个序号读档时还建不建得出来。读档那头（nvn_snap_restore_body）只给「对象地址表 gfx_texaddr 里有、对象里的序号还是它、内存池还在」的序号建贴图，
//   再按序号取宿主贴图写回；别的记录读一遍、跳过。12-11 iPad Pro 11 M4 一款 2D 动作游戏：存 8031 张 7325 MB（写文件 4.65 秒），读档只建 160 张、写回 142 张。
//   序号表里多出来的：对象已收尾、但贴图池登记还点着它的序号（g_pool_held，留在序号表里给池里的旧编号取用）；同一张宿主贴图挂在多个序号下
//   （共享存储表 g_alias：同存储、同描述的贴图对象共用一张宿主贴图），每个序号各存一遍。
// 这里：存 gfx_gpu 时先按读档的条件（snap_gpu_addr_ok，两头共用）挑，只丢读档建不出来的——读档那头对文件里剩下的每条记录做的事和不挑时一模一样。
//   同一张宿主贴图挂在几个活序号下的（同存储同描述，共享存储表给的同一张）照旧每个序号各存一条、只记账不丢：读档是靠每条记录把那个序号绑回宿主贴图的（tex_mtl），
//   只存第一个的话别的活序号读档后没绑上，第一个对象一收尾，共享表清理（alias_orphan_pass）就可能把这张当没人用的放掉（12-11 评审指出；Mac 同款游戏这类只有 23 张 25 MB，候选共 24546 MB）。
//   文件格式不变，读档那头只是把判定换成这里共用的同一句（意思不变）；旧版读新快照、新版读旧快照都照常。
// 只在即时存档时挑（nvn_snap_save_body 置 g_snap_gpu_pick）；帧录、恢复后的诊断重存（nvn_snap_redump）照旧全存。S2A_SNAP_GPU_ALL=1：只记账、不挑（对照用）。

// 读档时这个序号能不能按地址把贴图建出来（nvn_snap_restore_body 的判定，存档时同一句挑）：地址表里有对象、对象里的序号还是它、内存池还在
static int snap_gpu_addr_ok(const tex_t *t, uint64_t ser) { return t && t->serial == ser && snap_tex_live(t); }
// 一张贴图读回多少字节（同 fr_dump_gpu 的算法，只记账用）
static uint64_t snap_gpu_bytes(id<MTLTexture> t) {
    if (t.sampleCount > 1) return fr_ms_class(t.pixelFormat) >= 0 ? fr_ms_bytes(t) : 0;
    fr_plane pl[2]; uint32_t np = (uint32_t)fr_planes(t.pixelFormat, pl); uint64_t tot = 0;
    for (uint32_t q = 0; q < np; q++) for (NSUInteger l = 0; l < t.mipmapLevelCount; l++) tot += fr_plane_bytes(&pl[q], MAX(1, t.width >> l), MAX(1, t.height >> l), MAX(1, t.depth >> l)) * fr_slices(t);
    return tot;
}
typedef struct { uint32_t n; uint64_t b; } snap_gpu_cnt;
// 最近一次挑的账（日志、单测）：候选 / 其中不同的宿主贴图 / 存 / 存的里面也在共享存储表的 / 存的里面与前面某条同宿主贴图同键的（dup，照存）/ 不存的五类
static struct { snap_gpu_cnt all, uniq, keep, shared, dup, held, noaddr, ext, gone, pooldead; } g_snap_gpu_stat;
static void snap_gpu_add(snap_gpu_cnt *c, uint64_t b) { c->n++; c->b += b; }
// objs / sers：fr_dump_gpu 刚从序号表拷出的（宿主对象, 序号），按原顺序；drop = 1 时把读档建不出来的从两张表里删掉（不是候选的——不是贴图、没有渲染目标 / 着色器写用途、缓冲 / 父贴图视图——不动，存法自己跳过）
static void snap_gpu_pick(NSMutableArray *objs, NSMutableArray<NSNumber *> *sers, int drop) {
    memset(&g_snap_gpu_stat, 0, sizeof g_snap_gpu_stat);
    NSUInteger n = objs.count; const tex_t **ta = calloc(n + 1, sizeof *ta); uint8_t *fl = calloc(n + 1, 1);
    if (!ta || !fl) { free(ta); free(fl); MLOG("【红】 即时存档：GPU 私有贴图挑选的表分不出，这次照旧全存"); return; }
    pthread_mutex_lock(&g_smu);   // 只查表；读对象、判池在锁外（游戏线程已冻结）
    for (NSUInteger k = 0; k < n; k++) { uint64_t s = sers[k].unsignedLongLongValue;
        ta[k] = g_snap_texaddr.klen ? nvn_hm_get(&g_snap_texaddr, &s) : NULL;
        fl[k] = (uint8_t)((nvn_hm_get(&g_tex_live, &s) ? 1 : 0) | (nvn_hm_get(&g_pool_held, &s) ? 2 : 0) | (alias_has(objs[k]) ? 4 : 0)); }
    pthread_mutex_unlock(&g_smu);
    CFMutableSetRef seen = CFSetCreateMutable(NULL, 0, NULL); CFMutableDictionaryRef first = CFDictionaryCreateMutable(NULL, 0, NULL, NULL);   // 宿主贴图 → 存它的第一个候选（下标 + 1）
    NSMutableIndexSet *out = [NSMutableIndexSet indexSet];
    for (NSUInteger k = 0; k < n; k++) {
        id o = objs[k]; if (![o conformsToProtocol:@protocol(MTLTexture)]) continue;
        id<MTLTexture> t = o;
        if (!(t.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) || t.buffer || t.parentTexture) continue;   // 同 fr_dump_gpu：不是候选
        uint64_t s = sers[k].unsignedLongLongValue, b = snap_gpu_bytes(t);
        snap_gpu_add(&g_snap_gpu_stat.all, b);
        if (!CFSetContainsValue(seen, (__bridge const void *)o)) { CFSetAddValue(seen, (__bridge const void *)o); snap_gpu_add(&g_snap_gpu_stat.uniq, b); }
        if (!snap_gpu_addr_ok(ta[k], s)) {   // 读档时建不出来：按为什么记账
            snap_gpu_add(ta[k] ? &g_snap_gpu_stat.pooldead : fl[k] & 2 ? &g_snap_gpu_stat.held : fl[k] & 1 ? &g_snap_gpu_stat.noaddr : s >= (1ull << 62) ? &g_snap_gpu_stat.ext : &g_snap_gpu_stat.gone, b);
            [out addIndex:k]; continue; }
        NSUInteger f = (NSUInteger)(uintptr_t)CFDictionaryGetValue(first, (__bridge const void *)o);
        if (f) { alias_key a, c; alias_key_of(&a, ta[k]); alias_key_of(&c, ta[f - 1]);
            if (!memcmp(&a, &c, sizeof a)) snap_gpu_add(&g_snap_gpu_stat.dup, b); }   // 同一张宿主贴图、同一个共享存储键：只记账，照存（读档靠这条记录把这个序号绑回去，见文件头）
        else CFDictionarySetValue(first, (__bridge const void *)o, (const void *)(uintptr_t)(k + 1));
        snap_gpu_add(&g_snap_gpu_stat.keep, b); if (fl[k] & 4) snap_gpu_add(&g_snap_gpu_stat.shared, b);
    }
    CFRelease(seen); CFRelease(first); free(ta); free(fl);
    if (drop) { [objs removeObjectsAtIndexes:out]; [sers removeObjectsAtIndexes:out]; }
    #define SGMB(c) g_snap_gpu_stat.c.n, g_snap_gpu_stat.c.b / 1048576.0
    MLOG("即时存档：GPU 私有贴图候选 %u 张 %.0f MB（不同的宿主贴图 %u 张 %.0f MB），%s %u 张 %.0f MB（其中也在共享存储表 %u 张 %.0f MB、与前面某条同宿主贴图同存储同描述 %u 张 %.0f MB）；读档用不上%s："
         "对象已收尾仍被贴图池登记 %u 张 %.0f MB、序号活着但地址表里没有 %u 张 %.0f MB、外部贴图 %u 张 %.0f MB、对象已收尾 %u 张 %.0f MB、内存池已释放 %u 张 %.0f MB",
         SGMB(all), SGMB(uniq), drop ? "存" : "读档能写回", SGMB(keep), SGMB(shared), SGMB(dup), drop ? "、不存" : "（S2A_SNAP_GPU_ALL=1，照旧全存）", SGMB(held), SGMB(noaddr), SGMB(ext), SGMB(gone), SGMB(pooldead));
    #undef SGMB
}
