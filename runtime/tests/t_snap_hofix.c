// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档恢复时换算宿主指针不误改游戏数据（runtime/src/snap_hofix.h）与 snapshot.c 的接线。
//   gmake native-test-snap_hofix（要在仓库根目录跑：⑧ 读源码）。期望手写，不跑被测实现推算。
//   对照表：NVN 桩 4 个（成片类）旧 0x105158e40 起每 0x18 一个 → 新 0x10aa00000 起每 0x18 一个；ro 一个（非成片）旧 0x104a00010 → 新 0x109b00010；
//   宿主数据段一段 旧 [0x10bc79380, +0x1800) → 新 0x1074e9380 起；游戏地址范围 [0x7300000000, 0x7c00000000)。
//   ① NVN 函数表：数据 0x41、桩 0～3、数据 0x42 → 四个都换成新值（两头的靠另一边的桩地址是指针），换了 4 处、没换的 0 处
//   ② 着色器包目录项（12-09 创之轨迹的实际形状）：键的十六进制字符、{解出长, 压缩长}、{偏移, 1} 恰等于桩 1 的旧地址、下一条的键 → 一处都不换，
//      没换的记 1 处、地址是那个字的游戏地址、值是旧地址；负对照：同一块内容、不分类（hd = NULL，即改动前的做法）→ 被换成新值
//   ③ 单独一个桩地址：前一个字是游戏地址 0x7b00001000 → 换；前后都是 0 → 换（12-09 Mac 真局里游戏对象里的拷贝就是这个形状）；前 0 后数据、前数据后 0 → 换；
//      前后都是非零的非指针（0x1234 / 0x5678）→ 不换；后一个字是 ro 的旧地址（交出过的宿主地址）→ 换；后一个字落在宿主数据段里 → 换（那个字自己按段换）
//   ④ 4 KB 块边界：块尾（地址低 12 位 0xFF8）放桩 0、下一块块首放桩 1，两边别的字都是非零的非指针 → 两个都不换（邻字不跨块，缺的那个按数据算）；
//      同一块 4 KB 内容放在两个不同的游戏地址各换算一遍 → 结果逐字节相同（按内容去重的页靠这一条）
//   ⑤ 非成片类（ro）：前后都不是指针 → 照换
//   ⑥ 宿主数据段：段内的值不看邻字，换成「新起点 + 段内偏移」；段尾外一个字节的值不换
//   ⑦ snap_hofix_range_used：6144 字节全零 0；只有最后一个字节非零 1；8 字节全零 1（静态句柄，看内容分不出）；不设 S2A_SNAP_HOFIX 时 snap_hofix_on = 1
//   ⑧ 接线（读源码）：snapshot.c 里存档只写用过的段、恢复时登记成片类并经 snap_hofix_words 换算、没换的报黄、游戏地址范围并上整个窗口与别名区
//   负对照（改 snap_hofix.h，各自应红）：ok 恒为 1 → ②③④；邻字不限同一 4 KB 块 → ④ 两条；snap_hofix_ptrlike 不认游戏地址 → ④ 块内 x[101]；
//     不认交出过的地址 → ① 与 ④ 块内 x[7] / x[8]；0 也算数据 → ③ 第二、三条；snap_hofix_class_dense 恒 0 → ⑧ 不红但 ② 在真局里失效（单测里的表是手建的，见 ⑧ 的源码检查）
#include "../src/snap_hofix.h"
#include <stdio.h>
#include <stdlib.h>
static int g_fail, g_ok;
#define CK(c, ...) do { if (c) g_ok++; else { g_fail++; printf("  不符（第 %d 行）：", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static char *slurp(const char *p) { FILE *f = fopen(p, "rb"); if (!f) return NULL; fseek(f, 0, SEEK_END); long n = ftell(f); rewind(f); char *b = malloc((size_t)n + 1); if (fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; } b[n] = 0; fclose(f); return b; }

enum { HCAP = 64 };
static uint64_t g_hk[HCAP], g_hv[HCAP]; static uint8_t g_hd[HCAP];
static const uint64_t g_rg[2] = {0x10bc79380ull, 0x1800}, g_rgto[1] = {0x1074e9380ull};
static void put(uint64_t from, uint64_t to, int dense) { size_t j = snap_hofix_slot(from, HCAP); while (g_hk[j]) j = (j + 1) & (HCAP - 1); g_hk[j] = from; g_hv[j] = to; g_hd[j] = (uint8_t)dense; }
#define T_OLD(i) (0x105158e40ull + 0x18ull * (i))
#define T_NEW(i) (0x10aa00000ull + 0x18ull * (i))
#define RO_OLD 0x104a00010ull
#define RO_NEW 0x109b00010ull

int main(void) {
    for (int i = 0; i < 4; i++) put(T_OLD(i), T_NEW(i), 1);
    put(RO_OLD, RO_NEW, 0);
    const snap_hofix t = {g_hk, g_hv, g_hd, HCAP, g_rg, g_rgto, 1, RO_OLD, T_OLD(3), 0x7300000000ull, 0x7c00000000ull};
    snap_hofix_skip sk;

    printf("① NVN 函数表\n");
    { uint64_t m[6] = {0x41, T_OLD(0), T_OLD(1), T_OLD(2), T_OLD(3), 0x42}; memset(&sk, 0, sizeof sk);
      uint64_t k = snap_hofix_words(&t, m, 6, 0x7b04fca150ull, &sk);
      CK(k == 4, "换了 %llu 处，应 4", (unsigned long long)k);
      CK(m[1] == T_NEW(0) && m[2] == T_NEW(1) && m[3] == T_NEW(2) && m[4] == T_NEW(3), "四个桩没全换成新值");
      CK(m[0] == 0x41 && m[5] == 0x42, "两头的数据被动了");
      CK(atomic_load(&sk.n) == 0, "没换的 %llu 处，应 0", (unsigned long long)atomic_load(&sk.n)); }

    printf("② 着色器包目录项\n");
    { uint64_t e[8]; memcpy(&e[0], "b95554fd41c33a0e", 16); memcpy(&e[2], "77d1c0aa5be91f02", 16); e[4] = 0x0000000062643438ull;   // 键 40 个十六进制字符的前 36 个，后面补零
      e[5] = 0x00000e9700003238ull;   // {解出长 0x3238, 压缩长 3735}
      e[6] = T_OLD(1);                // {偏移 0x5158e58, 1}
      memcpy(&e[7], "b9560a11c2d47e90", 8);
      uint64_t c[8], d[8]; memcpy(c, e, sizeof e); memcpy(d, e, sizeof e); memset(&sk, 0, sizeof sk);
      uint64_t k = snap_hofix_words(&t, c, 8, 0x741faa2260ull, &sk);
      CK(k == 0 && !memcmp(c, e, sizeof e), "目录项被改了（换了 %llu 处，偏移那个字现在 %#llx）", (unsigned long long)k, (unsigned long long)c[6]);
      CK(atomic_load(&sk.n) == 1 && sk.a[0] == 0x741faa2260ull + 6 * 8 && sk.v[0] == T_OLD(1), "没换的记账不对：%llu 处、地址 %#llx、值 %#llx", (unsigned long long)atomic_load(&sk.n), (unsigned long long)sk.a[0], (unsigned long long)sk.v[0]);
      snap_hofix old = t; old.hd = NULL;   // 负对照：改动前不分类，等于就换
      k = snap_hofix_words(&old, d, 8, 0x741faa2260ull, NULL);
      CK(k == 1 && d[6] == T_NEW(1), "负对照：不分类时应把偏移那个字换成新桩地址（换了 %llu 处，现在 %#llx）", (unsigned long long)k, (unsigned long long)d[6]); }

    printf("③ 单独一个桩地址\n");
    { uint64_t a[3] = {0x7b00001000ull, T_OLD(2), 0x1234}; CK(snap_hofix_words(&t, a, 3, 0x7400000100ull, NULL) == 1 && a[1] == T_NEW(2), "前一个字是游戏地址：应换");
      uint64_t b[3] = {0, T_OLD(2), 0}; memset(&sk, 0, sizeof sk); CK(snap_hofix_words(&t, b, 3, 0x7400000100ull, &sk) == 1 && b[1] == T_NEW(2) && atomic_load(&sk.n) == 0, "前后都是 0：应换");
      uint64_t b2[3] = {0, T_OLD(2), 0x5678}, b3[3] = {0x1234, T_OLD(2), 0}; CK(snap_hofix_words(&t, b2, 3, 0x7400000100ull, NULL) == 1 && snap_hofix_words(&t, b3, 3, 0x7400000100ull, NULL) == 1, "一边是 0：应换");
      uint64_t b4[3] = {0x1234, T_OLD(2), 0x5678}; memset(&sk, 0, sizeof sk); CK(snap_hofix_words(&t, b4, 3, 0x7400000100ull, &sk) == 0 && b4[1] == T_OLD(2) && atomic_load(&sk.n) == 1, "前后都是非零的非指针：不应换");
      uint64_t c[3] = {0x1234, T_OLD(2), RO_OLD}; CK(snap_hofix_words(&t, c, 3, 0x7400000100ull, NULL) == 2 && c[1] == T_NEW(2) && c[2] == RO_NEW, "后一个字是交出过的宿主地址：两个都应换");
      uint64_t d[3] = {0x1234, T_OLD(2), 0x10bc79390ull}; CK(snap_hofix_words(&t, d, 3, 0x7400000100ull, NULL) == 2 && d[1] == T_NEW(2) && d[2] == 0x1074e9390ull, "后一个字在宿主数据段里：两个都应换（%#llx / %#llx）", (unsigned long long)d[1], (unsigned long long)d[2]); }

    printf("④ 4 KB 块边界\n");
    { uint64_t m[4] = {0x1234, T_OLD(0), T_OLD(1), 0x5678}; memset(&sk, 0, sizeof sk);   // m[1] 在 …FF8、m[2] 在下一块 …000
      uint64_t k = snap_hofix_words(&t, m, 4, 0x7400000ff0ull, &sk);
      CK(k == 0 && m[1] == T_OLD(0) && m[2] == T_OLD(1) && atomic_load(&sk.n) == 2, "跨块的两个桩被换了（换了 %llu 处）", (unsigned long long)k);
      enum { NW = 4096 / 8 }; uint64_t *x = calloc(NW, 8), *y = calloc(NW, 8);
      x[0] = T_OLD(1); x[1] = 0x99; x[6] = 0x41; x[7] = T_OLD(0); x[8] = T_OLD(1); x[9] = 0x42; x[100] = 0x7b00000000ull; x[101] = T_OLD(3); x[102] = 0x43; x[NW - 1] = T_OLD(2); x[NW - 2] = 0x41;
      memcpy(y, x, NW * 8);
      uint64_t kx = snap_hofix_words(&t, x, NW, 0x7400010000ull, NULL), ky = snap_hofix_words(&t, y, NW, 0x7b05c03000ull, NULL);
      CK(kx == 3 && ky == 3 && !memcmp(x, y, NW * 8), "同一块内容在两个地址换算结果不同（%llu / %llu 处）", (unsigned long long)kx, (unsigned long long)ky);
      CK(x[0] == T_OLD(1) && x[7] == T_NEW(0) && x[8] == T_NEW(1) && x[101] == T_NEW(3) && x[NW - 1] == T_OLD(2), "块内各处换没换不对");
      free(x); free(y); }

    printf("⑤ 非成片类\n");
    { uint64_t a[3] = {0x1234, RO_OLD, 0x1400000001ull}; CK(snap_hofix_words(&t, a, 3, 0x7b070ffe30ull, NULL) == 1 && a[1] == RO_NEW, "ro 的地址应照换"); }

    printf("⑥ 宿主数据段\n");
    { uint64_t a[3] = {0x41, 0x10bc79380ull + 0x17ff, 0x10bc79380ull + 0x1800}; uint64_t k = snap_hofix_words(&t, a, 3, 0x7400000100ull, NULL);
      CK(k == 1 && a[1] == 0x1074e9380ull + 0x17ff && a[2] == 0x10bc79380ull + 0x1800, "段内 / 段外的值换得不对（%llu 处，%#llx / %#llx）", (unsigned long long)k, (unsigned long long)a[1], (unsigned long long)a[2]); }

    printf("⑦ 段用过没有\n");
    { static uint8_t z[6144]; CK(!snap_hofix_range_used((uint64_t)(uintptr_t)z, sizeof z), "全零应算没用过");
      z[sizeof z - 1] = 1; CK(snap_hofix_range_used((uint64_t)(uintptr_t)z, sizeof z), "最后一个字节非零应算用过"); }
    { static uint64_t h8; CK(snap_hofix_range_used((uint64_t)(uintptr_t)&h8, sizeof h8), "8 字节全零的段应算用过"); }
    { unsetenv("S2A_SNAP_HOFIX"); CK(snap_hofix_on() == 1, "不设 S2A_SNAP_HOFIX 时应是开"); }

    printf("⑧ 接线（读源码）\n");
    { char *s = slurp("runtime/src/snapshot.c"); CK(s != NULL, "读不到 runtime/src/snapshot.c（要在仓库根目录跑）");
      if (s) {
          CK(strstr(s, "#include \"snap_hofix.h\"") != NULL, "snapshot.c 没包含 snap_hofix.h");
          CK(strstr(s, "if (hoall || snap_hofix_range_used(g_hor[i].lo, g_hor[i].n)) e |= fwrite(&g_hor[i]") != NULL, "存档没有只写用过的段");
          CK(strstr(s, "fwrite(g_hor, sizeof g_hor[0], (size_t)g_nhor, f)") == NULL, "存档还在整表写宿主数据段");
          CK(strstr(s, "fden[k2] = (uint8_t)snap_hofix_class_dense(he.id)") != NULL && strstr(s, "hd[j] = fden[i]") != NULL, "恢复没登记成片类");
          CK(strstr(s, "return snap_hofix_words(&hofix, p, nw, ga, hoskip);") != NULL && strstr(s, "snap_hofix_on() ? hd : NULL") != NULL, "恢复的换算没走 snap_hofix_words / 没带成片类");
          CK(strstr(s, "ptrfix((uint64_t *)rv[i].a, rv[i].n / 8, rv[i].a)") != NULL && strstr(s, "ptrfix((uint64_t *)buf, rv[i].n / 8, rv[i].a)") != NULL, "两处换算没带游戏地址");
          CK(strstr(s, "当游戏数据没有换算") != NULL, "没换的没报黄");
          CK(strstr(s, "s2a_window_get(&wb, &ws); const s2a_layout *ly = s2a_layout_get();") != NULL, "游戏地址范围没并上整个窗口 / 别名区");
          free(s); } }
    { char id1[] = "nvn:nvnDeviceInitialize:f", id2[] = "slot:7b00d03628", id3[] = "ro:auto", id4[] = "blob:64:00";
      CK(snap_hofix_class_dense(id1) && !snap_hofix_class_dense(id2) && !snap_hofix_class_dense(id3) && !snap_hofix_class_dense(id4), "成片类的身份判错"); }

    printf("%s t_snap_hofix：%d 项对、%d 项不符\n", g_fail ? "✗" : "✓", g_ok, g_fail);
    return g_fail != 0;
}
