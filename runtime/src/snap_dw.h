// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档「游戏内存」一层的两处提速（纯 C、头文件即实现；runtime/src/snapshot.c dump_mem 用，runtime/tests/t_snap_dw.c 测）：
//   一、写游戏内存文件（mem2.bin）直写、不经文件缓存（snap_dw_*）；
//   二、扫描前多核先取回被系统压缩 / 换出的页（snap_pretouch*、snap_win_want）；
//   三、扫描前多核先判零、先算哈希（snap_prescan）。
#ifndef S2A_SNAP_DW_H
#define S2A_SNAP_DW_H
#include <dispatch/dispatch.h>
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include "snapalias.h"

// ---- 直写 ----
//   iPad Pro 11 M4（8 GB）：约 1 GB 压好的游戏内存经 stdio 写进系统文件缓存，同一份数据量用 0.38～4.10 秒，随后落盘（fsync）只要 0.00～0.02 秒。
//   开始写时全机空闲只有 56～171 MB，内核要边写边压缩别的内存腾页给文件缓存，写多快取决于腾得多快。
//   直写：攒满一块对齐的缓冲（8 MB）就不经文件缓存直接写到盘（F_NOCACHE），尾巴不足一页的部分关掉 F_NOCACHE 再写。
//   写出的字节与 fwrite 完全相同（单测逐字节比）。直写开不了（缓冲分不出 / fcntl 失败）自动退回经文件缓存（fwrite）。
#define SNAP_DW_CAP (8u << 20)   // 一块缓冲：页大小（16 KiB）的整数倍
#define SNAP_DW_PAGE 16384u
typedef struct { FILE *f; int fd, direct, err; uint8_t *buf; size_t n; uint64_t w_ns, w_max; uint32_t w_n, w_slow; } snap_dw;   // err：写失败过 / 调用方作废（之后的 put 都回 -1、不再写，end 丢掉缓冲里剩的）；w_*（诊断）：直写的 write 调用合计 / 最长一次（纳秒）、次数、超过 100 ms 的次数
static inline int snap_dw_write_all(int fd, const uint8_t *p, size_t n) {
    while (n) { ssize_t w = write(fd, p, n); if (w <= 0) { if (w < 0 && errno == EINTR) continue; return -1; } p += w; n -= (size_t)w; }   // 写 0 字节也算败（不空转）
    return 0;
}
// 诊断：同上，记这一次写用了多久（iPad 上放开游戏后写盘偶尔掉到约 20 MB/s，要分清是 write 本身慢还是写盘线程没在写）
static inline int snap_dw_write_timed(snap_dw *w, const uint8_t *p, size_t n) {
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); int e = snap_dw_write_all(w->fd, p, n); uint64_t d = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t0;
    w->w_ns += d; w->w_n++; if (d > w->w_max) w->w_max = d; if (d > 100000000ull) w->w_slow++;
    return e;
}
// 开始：f 是刚打开、还没写过的文件。want_direct 且条件齐才直写，实际用的写法记在 w->direct
static inline void snap_dw_begin(snap_dw *w, FILE *f, int want_direct) {
    memset(w, 0, sizeof *w); w->f = f; w->fd = -1;
    if (!want_direct || !f) return;
    void *b = NULL; if (posix_memalign(&b, SNAP_DW_PAGE, SNAP_DW_CAP)) return;
    if (fflush(f) || fcntl(fileno(f), F_NOCACHE, 1) == -1) { free(b); return; }
    w->fd = fileno(f); w->buf = b; w->direct = 1;
}
// 追加 n 字节：0 成、-1 败
static inline int snap_dw_put(snap_dw *w, const void *p, size_t n) {
    if (w->err) return -1;
    if (!w->direct) { if (fwrite(p, 1, n, w->f) != n) { w->err = 1; return -1; } return 0; }
    const uint8_t *s = p;
    while (n) {
        size_t k = SNAP_DW_CAP - w->n; if (k > n) k = n;
        memcpy(w->buf + w->n, s, k); w->n += k; s += k; n -= k;
        if (w->n == SNAP_DW_CAP) { w->n = 0; if (snap_dw_write_timed(w, w->buf, SNAP_DW_CAP)) { w->err = 1; return -1; } }
    }
    return 0;
}
// 作废：调用方不要这份文件了（出错 / 存档被放弃）。之后的 put 不写，end 只还原 F_NOCACHE、放缓冲
static inline void snap_dw_cancel(snap_dw *w) { w->err = 1; }
// 收尾：把缓冲里剩的写完（整页的部分直写，不足一页的尾巴经缓存写），还原 F_NOCACHE。之后照常 fsync / fclose。0 成、-1 败（含写失败过 / 已作废：剩的不写）
static inline int snap_dw_end(snap_dw *w) {
    if (!w->direct) return w->err ? -1 : 0;
    size_t whole = w->n - w->n % SNAP_DW_PAGE; int e = w->err;
    if (!e && whole) e |= snap_dw_write_all(w->fd, w->buf, whole) != 0;
    e |= fcntl(w->fd, F_NOCACHE, 0) == -1;
    if (!e && w->n > whole) e |= snap_dw_write_all(w->fd, w->buf + whole, w->n - whole) != 0;
    free(w->buf); w->buf = NULL; w->n = 0; w->direct = 0; w->err = e;
    return e ? -1 : 0;
}

// ---- 多核先取回 ----
//   dump_mem 的逐页循环是单线程的，被系统压缩 / 换出到盘上的页在那里一页一页取回，一次缺页等一次解压或读盘。
//   做法：逐页循环每到一个窗口（64 MB，和看门狗报进度同一个节拍）的开头，先用多个线程把这个窗口里「报换出、不报驻留」的页各读一个字节（并行缺页），
//   随后的单线程扫描就不用等了。只读、不改任何数据。
//   读用 vm_read_overwrite（内核替我们读一个字节，页照样取回）而不是直接解引用：存档被看门狗放弃时游戏已经在跑，可能刚好把某页收回 / 改成不可访问，
//   直接读会让整个进程崩；经内核读只是这一页回失败。stop 非空且变成非零（存档被放弃）后不再读（逐页看）。
//   回读成功的页数；tried 非空时写回试着读的页数（不到门槛不起并行 = 0）
#define SNAP_PRE_WIN 4096u    // 一个窗口的页数（16 KiB 页 = 64 MB）：同 dump_mem 逐页循环里看门狗报进度的间隔
#define SNAP_PRE_CHUNK 256u   // 一个线程一次领的页数（4 MB）
#define SNAP_PRE_MIN 256u     // 窗口里要取回的不到这么多页就不起并行（不值）
static inline int snap_pre_out(char v) { return (v & (MINCORE_INCORE | MINCORE_PAGED_OUT)) == MINCORE_PAGED_OUT; }
static inline size_t snap_pretouch(uint64_t lo, uint64_t pg, const char *vec, size_t i0, size_t i1, _Atomic int *stop, size_t *tried) {
    size_t n = 0; for (size_t i = i0; i < i1; i++) n += (size_t)snap_pre_out(vec[i]);
    if (tried) *tried = 0;
    if (n < SNAP_PRE_MIN) return 0;
    size_t nchunk = (i1 - i0 + SNAP_PRE_CHUNK - 1) / SNAP_PRE_CHUNK; __block _Atomic size_t ok = 0, att = 0;
    dispatch_apply(nchunk, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
        size_t a = i0 + c * SNAP_PRE_CHUNK, b = a + SNAP_PRE_CHUNK < i1 ? a + SNAP_PRE_CHUNK : i1, good = 0, t = 0;
        for (size_t i = a; i < b; i++) {
            if (!snap_pre_out(vec[i])) continue;
            if (stop && atomic_load_explicit(stop, memory_order_relaxed)) break;
            uint8_t one = 0; vm_size_t got = 0; t++;
            if (vm_read_overwrite(mach_task_self(), (vm_address_t)(lo + i * pg), 1, (vm_address_t)&one, &got) == KERN_SUCCESS && got == 1) good++;
        }
        atomic_fetch_add(&ok, good); atomic_fetch_add(&att, t);
    });
    if (tried) *tried = atomic_load(&att);
    return atomic_load(&ok);
}
// 不可读段（noread）：存档读游戏内存一律经只读别名、不给原页临时加读（snapalias.h），照原地址 vm_read_overwrite 回错、取不回
//   （Mac 实测：PROT_NONE 页 kr = 1；同一页的只读别名 kr = 0、读到原值）。这类段先给窗口建只读别名、经别名读同一物理页，原页权限不动。
//   别名建不出：照原地址试（读不到不崩，逐页循环时照旧经别名取）。可读段直接读原地址。窗口里要取回的不到门槛就不建别名
static inline size_t snap_pretouch_seg(uint64_t lo, uint64_t pg, const char *vec, size_t i0, size_t i1, int noread, _Atomic int *stop, size_t *tried) {
    if (!noread) return snap_pretouch(lo, pg, vec, i0, i1, stop, tried);
    size_t n = 0; for (size_t i = i0; i < i1; i++) n += (size_t)snap_pre_out(vec[i]);
    if (n < SNAP_PRE_MIN) { if (tried) *tried = 0; return 0; }
    snap_alias al; const uint8_t *q = snap_alias_map(&al, lo + i0 * pg, (uint64_t)(i1 - i0) * pg);
    if (!q) return snap_pretouch(lo, pg, vec, i0, i1, stop, tried);
    size_t r = snap_pretouch((uint64_t)(uintptr_t)q - i0 * pg, pg, vec, i0, i1, stop, tried);   // 别名里第 i 页 = 原地址第 i 页
    snap_alias_unmap(&al); return r;
}
// 窗口里逐页循环真会看的页：照 vec（mincore 结果，文件后备开着时含 snap_file_mark 补标的页），剔掉逐页循环本来就跳过的两类——
//   不可读段里游戏已释放、待清零的页（released，内容作废）和服务层共享内存等不存的范围（sb / sn）。先取回只碰这些页，文件后备开不开都照它做。
//   wv[k] = 第 i0 + k 页要看时的 vec 值，不看记 0；回要看的页数
static inline size_t snap_win_want(char *wv, const char *vec, size_t i0, size_t i1, uint64_t lo, uint64_t pg, int noread, int (*released)(uint64_t),
                                   const uint64_t *sb, const uint64_t *sn, int ns) {
    size_t n = 0;
    for (size_t i = i0; i < i1; i++) {
        char v = vec[i]; uint64_t pa = lo + i * pg;
        if (v & (MINCORE_INCORE | MINCORE_PAGED_OUT)) {
            if (noread && released && released(pa)) v = 0;
            else for (int r = 0; r < ns; r++) if (pa >= sb[r] && pa < sb[r] + sn[r]) { v = 0; break; }
        } else v = 0;
        wv[i - i0] = v; n += v != 0;
    }
    return n;
}

// ---- 多核先判零、先算哈希 ----
//   dump_mem 的逐页循环单线程：每页经新建的只读别名读一遍判零（每页第一次读都要进一次内核挂页），非零的再算哈希（按内容去重）。
//   iPad Pro 11 M4 上这部分占游戏停住的 0.24～0.34 秒（扫描期间缺页 21～36 万次，与要看的页数同量级）。
//   做法：每到一个窗口（同先取回的 64 MB 窗口），调用方先把整个窗口建一份只读别名，这里多核把窗口里要看的页判零、非零的算好哈希，记进 cls / hs；
//   逐页循环照旧单线程、顺序不变（去重表先到先得、段的拼法都不变），只是判零和哈希改成查表——写出的快照与不做时相同。
//   vec：要看的页（snap_win_want 的结果，按 i0 起的绝对下标读）；cls[k]（第 i0 + k 页）：0 没算（不用看的页 / 被叫停）→ 逐页循环自己算；1 全零；
//   2 非零，hs[k] 是它的哈希（want_hash = 0 时不算）。al：第 i0 页在别名里的指针。窗口里要看的页不到门槛不起并行，回 0（cls 全 0）；起了回要看的页数
static inline size_t snap_prescan(const uint8_t *al, uint64_t pg, const char *vec, size_t i0, size_t i1, int want_hash, int (*zero)(const uint8_t *), uint64_t (*hash)(const uint8_t *),
                                  uint8_t *cls, uint64_t *hs, _Atomic int *stop) {
    size_t n = i1 - i0, cand = 0; memset(cls, 0, n);
    for (size_t i = i0; i < i1; i++) cand += (vec[i] & (MINCORE_INCORE | MINCORE_PAGED_OUT)) != 0;
    if (cand < SNAP_PRE_MIN) return 0;
    dispatch_apply((n + SNAP_PRE_CHUNK - 1) / SNAP_PRE_CHUNK, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^(size_t c) {
        size_t a = c * SNAP_PRE_CHUNK, b = a + SNAP_PRE_CHUNK < n ? a + SNAP_PRE_CHUNK : n;
        for (size_t k = a; k < b; k++) {
            if (!(vec[i0 + k] & (MINCORE_INCORE | MINCORE_PAGED_OUT))) continue;
            if (stop && atomic_load_explicit(stop, memory_order_relaxed)) break;
            const uint8_t *p = al + k * pg;
            if (zero(p)) cls[k] = 1; else { if (want_hash) hs[k] = hash(p); cls[k] = 2; }
        }
    });
    return cand;
}
#endif
