// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档恢复时「游戏内存里的宿主指针换算」不再把游戏数据当宿主指针改。
//   换算的做法是把恢复的游戏内存逐个 8 字节看一遍：等于存档进程交出过的某个宿主地址、或落在交出过的宿主数据段里，就换成本进程的值。
//   它认不出「碰巧同值的游戏数据」。12-09 创の軌跡（iPad Pro 11 M4，读档后过场动画崩在 nn::util::RelocationTable::Relocate）：
//   游戏开机读进内存的着色器包目录每条末尾是 {u32 数据偏移, u32 1}，合成 8 字节 = 0x1_0xxxxxxx，正落在宿主主程序的地址段里。
//   Mac 上读这份存档一次：换算 541 处，其中 524 处在游戏模块里（NVN 函数表 519、ro 4、装载槽 1），17 处在着色器包目录里（9 处等于某个 NVN 桩地址、
//   8 处落在 nvn2_codec.sync_slots 段里），目录项的偏移被改 → 游戏按错的偏移解压出垃圾、拿去当着色器用 → 崩。每读一次档多改几条（三份先后的存档 10 → 13 → 14 条），
//   改过的还跟着每次的地址随机化再挪，存进下一份存档。
//   两处收紧：
//   ① 成片的函数桩（身份 nvn:，一款 519 个、每 24 字节一个、挤在 12.9 KB 里，是「碰巧同值」的主体）：真落点是游戏的 NVN 函数表（相邻的槽也都是桩地址）
//      和游戏对象里的拷贝（Mac 从头开局 38 秒：堆里 3 处，邻字是游戏指针 / 别的桩；读档后再存的一份多出一处前后都是 0 的）。
//      误改的那些夹在排得密的数据中间：前一个字是 {解出长, 压缩长}、后一个字是下一条的键，都是非零的非指针。
//      所以这一类只在「同一个 4 KB 块里前、后两个 8 字节都是非零、又都不是指针」时不换（指针 = 游戏地址范围里的值 / 交出过的宿主地址 / 交出过的段里的值；
//      块头 / 块尾缺的那个邻字按「是数据」算），当游戏数据留着，记数、记前几处（调用方报黄）。上面那局：519 处真落点全换，9 处目录项全不换。
//      判据只看块内的内容、不看地址：按内容去重的页（memdup.bin）拷过去的结果与各自换算的结果相同。
//      其余身份（slot: / ro: / blob: / gl: / vk:，个数少、落点不成片）照旧：等于就换。
//   ② 宿主数据段：比一个指针大的段（缓冲，现在只有 nvn2_codec.sync_slots 0x1800 字节），存档时内容全零就不写进存档（snap_hofix_range_used）——
//      全零 = 这一局没用过它（视频同步点槽没分配过），没有指向它里面的指针交给过游戏，恢复时也就不该有东西被当成它来换。
//      不超过 8 字节的段（vk.pdev / vk.device / vk.queue：静态句柄，地址就是句柄，内容一直是 0）看内容分不出用没用过，照存。写进存档的段照旧按段换算。
//   仍然认不出的：旧存档里已写进去的段（恢复它时照旧按段换，换一次）；有一个邻字是 0 或指针的同值数据（照换）；夹在两个非零非指针之间的 NVN 桩地址拷贝（不换，报黄）；
//   正好在 4 KB 块头 / 块尾、另一边邻字是非零非指针的真桩地址（不换，报黄。块边的同值数据与它内容上分不开，取「不改游戏数据」这一边）。
//   宿主与单测（runtime/tests/t_snap_hofix.c）同一份
#ifndef S2A_SNAP_HOFIX_H
#define S2A_SNAP_HOFIX_H
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>

typedef struct {
    const uint64_t *hk, *hv; const uint8_t *hd; size_t hcap;   // 开放寻址表（同 snapshot.c 原表的哈希）：旧值 → 新值；hd[j] = 这一项是成片函数桩（夹在两个非零非指针之间的不换）。hk 为空 = 没有
    const uint64_t *rg, *rgto; int nr;                         // 宿主数据段：[rg[2q], rg[2q] + rg[2q+1]) → rgto[q] 起
    uint64_t lo, hi;                                           // 表里旧值的最小 / 最大（不在这之间的不用查表）
    uint64_t glo, ghi;                                         // 游戏地址范围 [glo, ghi)：落在里面的值算指针
} snap_hofix;
enum { SNAP_HOFIX_SKIP_KEEP = 6 };
typedef struct { _Atomic uint64_t n; uint64_t a[SNAP_HOFIX_SKIP_KEEP], v[SNAP_HOFIX_SKIP_KEEP]; } snap_hofix_skip;   // 没换的：个数、前几处的游戏地址与值

static int snap_hofix_class_dense(const char *id) { return !strncmp(id, "nvn:", 4); }
static size_t snap_hofix_slot(uint64_t x, size_t hcap) { return (x * 0x9E3779B97F4A7C15ull) >> 40 & (hcap - 1); }
// x 在表里的位置（没有回 -1）
static long snap_hofix_find(const snap_hofix *t, uint64_t x) {
    if (!t->hk || !x || x < t->lo || x > t->hi) return -1;
    for (size_t j = snap_hofix_slot(x, t->hcap); t->hk[j]; j = (j + 1) & (t->hcap - 1)) if (t->hk[j] == x) return (long)j;
    return -1;
}
static int snap_hofix_in_range(const snap_hofix *t, uint64_t x) { for (int q = 0; q < t->nr; q++) if (x >= t->rg[2 * q] && x < t->rg[2 * q] + t->rg[2 * q + 1]) return q; return -1; }
static int snap_hofix_ptrlike(const snap_hofix *t, uint64_t x) { return (x >= t->glo && x < t->ghi) || snap_hofix_in_range(t, x) >= 0 || snap_hofix_find(t, x) >= 0; }
static int snap_hofix_isdata(const snap_hofix *t, uint64_t x) { return x && !snap_hofix_ptrlike(t, x); }   // 非零、又不是指针
// p[0..nw) 是游戏地址 ga 起的内容（ga 按 8 对齐）：换算，回换了几处
static uint64_t snap_hofix_words(const snap_hofix *t, uint64_t *p, size_t nw, uint64_t ga, snap_hofix_skip *sk) {
    uint64_t k = 0, prev = 0;   // prev：前一个字换算前的值
    for (size_t w = 0; w < nw; w++) {
        uint64_t x = p[w], a = ga + 8 * (uint64_t)w; int q = snap_hofix_in_range(t, x); long j;
        if (q >= 0) { p[w] = t->rgto[q] + (x - t->rg[2 * q]); k++; }
        else if ((j = snap_hofix_find(t, x)) >= 0) {
            int ok = !t->hd || !t->hd[j]
                  || !(((a & 0xFFF) == 0 || w == 0 || snap_hofix_isdata(t, prev))
                    && ((a & 0xFFF) == 0xFF8 || w + 1 >= nw || snap_hofix_isdata(t, p[w + 1])));
            if (ok) { p[w] = t->hv[j]; k++; }
            else if (sk) { uint64_t i = atomic_fetch_add(&sk->n, 1); if (i < SNAP_HOFIX_SKIP_KEEP) { sk->a[i] = a; sk->v[i] = x; } }
        }
        prev = x;
    }
    return k;
}
// S2A_SNAP_HOFIX=0（只作对照）：两处收紧都关，回到改动前（等于就换、段整表存）
static int snap_hofix_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("S2A_SNAP_HOFIX"); v = !(e && *e == '0'); } return v; }
// 宿主数据段 [lo, lo + n) 这一局用过没有（不超过 8 字节的看不出，算用过）：内容有一个字节非零 = 用过
static int snap_hofix_range_used(uint64_t lo, uint64_t n) { if (n <= 8) return 1; const uint8_t *b = (const uint8_t *)(uintptr_t)lo; for (uint64_t i = 0; i < n; i++) if (b[i]) return 1; return 0; }
#endif
