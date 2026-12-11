// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档「游戏内存」一层：写 mem2.bin 直写（runtime/src/snap_dw.h snap_dw_*）、扫描前多核先取回（snap_pretouch / snap_pretouch_seg / snap_win_want）、
//   多核先判零 / 先算哈希（snap_prescan）与 snapshot.c 的接线。
//   gmake native-test-snap_dw（要在仓库根目录跑：③ ⑦ ⑪ 读源码）。期望手写：
//   ① 同一串追加（长度 8、8、8、N 的记录若干条，N 取 0、1、16383、16384、16385、8 MB − 24、8 MB、8 MB + 5、20 MB + 123，末尾再追加 8 字节），
//      期望文件 = 这些字节按序首尾相接（测试里另用一块内存自己拼，不经被测代码），经缓存、直写两种写法各写一份，都与期望逐字节相同、长度相同；
//      直写那份 begin 之后 direct = 1（Mac / iPhone 的普通文件都支持 F_NOCACHE）
//   ② 空文件：begin → end 不追加，两种写法文件长度都是 0；只追加 5 字节：长度 5、内容对
//   ③ 接线：snapshot.c dump_mem 里记录头、数据、结束标记都经 snap_dw_put（不再直接 fwrite 到 f），写完调 snap_dw_end；出错 / 放弃后作废
//   ④ 写失败之后不再写、⑤ 作废之后不再写：见各自那段的说明
//   ⑥ 多核先取回 snap_pretouch：1024 页匿名内存，第 i 页 i%3==0 标「换出、不驻留」且可读，其余页一律不可访问（PROT_NONE）并分别标驻留 / 没碰过 / 驻留+换出。
//      期望（手算）：[0,1024) 里 3 的倍数 342 个 → 读成 342、试读 342（多试 = 碰了不该碰的页），这 342 页读过之后 mincore 都报驻留（读之前都不报）；
//      [100,1000) 里 3 的倍数 300 个（102…999）→ 300 / 300；只标 255 页（不到 256 的门槛）→ 0 / 0；stop 已置位 → 0 / 0；
//      1024 页全标换出但整块不可访问（模拟放弃后游戏把页收回）→ 读成 0、试读 1024、进程不崩
//   ⑦ 接线：dump_mem 的逐页循环里每个窗口先 snap_win_want、再 snap_pretouch_seg（带这段可不可读），不看开没开文件后备；写法直写
//   ⑧ 不可读段经只读别名先取回（见那段说明）
//   ⑨ 窗口里真正要看的页 snap_win_want（见那段说明）
//   ⑩ 多核先判零、先算哈希 snap_prescan（见那段说明）
//   ⑪ 接线：dump_mem 每个窗口先算完、逐页循环查表（判零、哈希），没算的页照旧当场算
//   负对照（改实现，各自应红）：snap_pre_out 改成「报换出就算」→ ⑥ 试读数；不读 → ⑥ 读成数与「读过之后驻留」；门槛去掉 → ⑥ 255 页那条；不看 stop → ⑥ stop 那条；
//     改回直接解引用 → ⑥ 最后一条崩（Bus error）；snap_pretouch_seg 不看 noread → ⑧ 第二条；snap_win_want 不剔已释放 → ⑨ noread=1、不剔共享范围 → ⑨ 两条、
//     可读段也剔已释放 → ⑨ noread=0、下标不减窗口开头 → ⑨ [300,700)；去掉 put 开头的 if (w->err) → ④；end 不看 err → ④ ⑤；
//     snap_prescan 不看 vec（每页都算）→ ⑩ 第一条；vec 按相对下标读 → ⑩ [101,900)；全零也标非零 → ⑩ 第一条；不看 stop → ⑩ stop 那条；门槛去掉 → ⑩ 255 页那条；
//     end 不写不足一页的尾巴 → ① 长度不是页整数倍的各条、②「5 字节」；put 满一块不清 n → 写到 256 MB 上限后红；end 不写整页部分 → ①；snapshot.c 的数据仍 fwrite → ③
#include "../src/snap_dw.h"
#include <signal.h>
#include <sys/resource.h>
#include <sys/stat.h>
static int g_fail, g_ok;
static int t_released(uint64_t pa) { return (pa - 0x7300000000ull) / 16384 % 5 == 0; }   // ⑨ 用
static int t_zero(const uint8_t *p) { for (size_t i = 0; i < 16384; i++) if (p[i]) return 0; return 1; }   // ⑩ 用的判零 / 哈希（FNV-1a；与 snapshot.c 的无关，snap_prescan 只管调）
static uint64_t t_hash(const uint8_t *p) { uint64_t h = 1469598103934665603ull; for (size_t i = 0; i < 16384; i++) { h ^= p[i]; h *= 1099511628211ull; } return h; }
#define CK(c, ...) do { if (c) g_ok++; else { g_fail++; printf("  不符（第 %d 行）：", __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)
static uint8_t *g_exp; static size_t g_en, g_ecap;
static void exp_put(const void *p, size_t n) { if (g_en + n > g_ecap) { g_ecap = (g_en + n) * 2 + 64; g_exp = realloc(g_exp, g_ecap); } memcpy(g_exp + g_en, p, n); g_en += n; }
static uint8_t *slurp(const char *p, size_t *n) { FILE *f = fopen(p, "rb"); if (!f) { *n = 0; return NULL; } fseeko(f, 0, SEEK_END); *n = (size_t)ftello(f); rewind(f); uint8_t *b = malloc(*n + 1); if (fread(b, 1, *n, f) != *n) *n = (size_t)-1; fclose(f); return b; }
static int run(const char *path, int direct, const size_t *sizes, int ns, int tail8, int *was_direct) {
    FILE *f = fopen(path, "wb"); if (!f) return -1; snap_dw w; snap_dw_begin(&w, f, direct); *was_direct = w.direct; int e = 0; uint64_t x = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < ns; i++) {
        uint64_t a = 0x7240000000ull + (uint64_t)i * 0x4000, n = sizes[i], cl = sizes[i]; uint8_t *d = malloc(sizes[i] + 1);
        for (size_t k = 0; k < sizes[i]; k++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; d[k] = (uint8_t)x; }
        e |= snap_dw_put(&w, &a, 8) || snap_dw_put(&w, &n, 8) || snap_dw_put(&w, &cl, 8) || snap_dw_put(&w, d, sizes[i]);
        if (!direct) { exp_put(&a, 8); exp_put(&n, 8); exp_put(&cl, 8); exp_put(d, sizes[i]); }   // 期望只拼一次（两种写法喂的字节相同：同一个种子）
        free(d);
    }
    if (tail8) { uint64_t z = 0; e |= snap_dw_put(&w, &z, 8); if (!direct) exp_put(&z, 8); }
    e |= snap_dw_end(&w); e |= fflush(f) || fsync(fileno(f)); e |= fclose(f);
    return e;
}
static void both(const char *dir, const char *what, const size_t *sizes, int ns, int tail8) {
    char pa[1200], pb[1200]; snprintf(pa, sizeof pa, "%s/a.bin", dir); snprintf(pb, sizeof pb, "%s/b.bin", dir); g_en = 0; int d0, d1;
    CK(run(pa, 0, sizes, ns, tail8, &d0) == 0, "%s：经缓存写失败", what); CK(run(pb, 1, sizes, ns, tail8, &d1) == 0, "%s：直写失败", what);
    CK(d0 == 0 && d1 == 1, "%s：写法 期望 0 / 1 → 实 %d / %d", what, d0, d1);
    size_t na, nb; uint8_t *a = slurp(pa, &na), *b = slurp(pb, &nb);
    CK(na == g_en, "%s：经缓存长度 期望 %zu → 实 %zu", what, g_en, na); CK(nb == g_en, "%s：直写长度 期望 %zu → 实 %zu", what, g_en, nb);
    CK(a && na == g_en && !memcmp(a, g_exp, g_en), "%s：经缓存内容与期望不同", what); CK(b && nb == g_en && !memcmp(b, g_exp, g_en), "%s：直写内容与期望不同", what);
    free(a); free(b);
}
static int has(const char *hay, const char *needle) { return strstr(hay, needle) != NULL; }
int main(void) {
    // 单个文件最多写 256 MB（本测试最大的一份约 45 MB）：改坏实现（如「满一块不清计数」）时跑飞的写在 256 MB 处回 EFBIG、测试当场红，不会无限写盘
    { struct rlimit rl = {256u << 20, 256u << 20}; setrlimit(RLIMIT_FSIZE, &rl); signal(SIGXFSZ, SIG_IGN); }
    char dir[1024]; snprintf(dir, sizeof dir, "%s/s2a_snap_dw_XXXXXX", getenv("TMPDIR") ? getenv("TMPDIR") : "/tmp"); if (!mkdtemp(dir)) { perror("mkdtemp"); return 1; }
    // ①
    const size_t each[] = {0, 1, 16383, 16384, 16385, (8u << 20) - 24, 8u << 20, (8u << 20) + 5, (20u << 20) + 123};
    for (int i = 0; i < (int)(sizeof each / sizeof *each); i++) { char w[64]; snprintf(w, sizeof w, "① 单条 %zu 字节", each[i]); both(dir, w, &each[i], 1, 1); }
    both(dir, "① 九条连着写", each, (int)(sizeof each / sizeof *each), 1);
    // ②
    both(dir, "② 空文件", NULL, 0, 0);
    { char p[1200]; snprintf(p, sizeof p, "%s/c.bin", dir); FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); int e = snap_dw_put(&w, "hello", 5) || snap_dw_end(&w); e |= fclose(f);
      size_t n; uint8_t *b = slurp(p, &n); CK(!e && n == 5 && b && !memcmp(b, "hello", 5), "② 只追加 5 字节：长度 期望 5 → 实 %zu", n); free(b); }
    // ④ 写失败之后不再写（直写：把描述符换成只读的，write 回 EBADF）：满一块那次 put 回 -1；之后的 put 都回 -1；end 回 -1；文件长度还是 0（没有重试、没有乱序补写）
    { char p[1200]; snprintf(p, sizeof p, "%s/d.bin", dir); FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); int good = w.fd, ro = open(p, O_RDONLY); w.fd = ro;
      uint8_t *blk = calloc(1, SNAP_DW_CAP); int r1 = snap_dw_put(&w, blk, 100), r2 = snap_dw_put(&w, blk, SNAP_DW_CAP), r3 = snap_dw_put(&w, blk, 8);
      w.fd = good; int r4 = snap_dw_put(&w, blk, SNAP_DW_CAP), r5 = snap_dw_end(&w); fclose(f); close(ro); free(blk);
      struct stat st; stat(p, &st);
      CK(r1 == 0 && r2 == -1 && r3 == -1 && r4 == -1 && r5 == -1, "④ 写失败后：期望 0 / -1 / -1 / -1 / -1 → 实 %d / %d / %d / %d / %d", r1, r2, r3, r4, r5);
      CK(st.st_size == 0, "④ 写失败后文件长度 期望 0 → 实 %lld", (long long)st.st_size); }
    // ⑤ 作废（调用方出错 / 存档被放弃）：缓冲里攒着 10 字节时 cancel，end 回 -1、文件长度 0；经缓存写法 cancel 后 put 回 -1、end 回 -1
    { char p[1200]; snprintf(p, sizeof p, "%s/e.bin", dir); FILE *f = fopen(p, "wb"); snap_dw w; snap_dw_begin(&w, f, 1); int r1 = snap_dw_put(&w, "0123456789", 10); snap_dw_cancel(&w);
      int r2 = snap_dw_put(&w, "x", 1), r3 = snap_dw_end(&w); fclose(f); struct stat st; stat(p, &st);
      CK(r1 == 0 && r2 == -1 && r3 == -1 && st.st_size == 0, "⑤ 直写作废：期望 0 / -1 / -1 / 长 0 → 实 %d / %d / %d / 长 %lld", r1, r2, r3, (long long)st.st_size);
      f = fopen(p, "wb"); snap_dw_begin(&w, f, 0); snap_dw_cancel(&w); r2 = snap_dw_put(&w, "x", 1); r3 = snap_dw_end(&w); fclose(f); stat(p, &st);
      CK(r2 == -1 && r3 == -1 && st.st_size == 0, "⑤ 经缓存作废：期望 -1 / -1 / 长 0 → 实 %d / %d / 长 %lld", r2, r3, (long long)st.st_size); }
    // ⑥ 多核先取回
    { const size_t NP = 1024, PG = 16384; uint8_t *m = mmap(NULL, NP * PG, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0); char *vec = malloc(NP), *real = malloc(NP); size_t tried = 99;
      for (size_t i = 0; i < NP; i++) { vec[i] = i % 3 == 0 ? MINCORE_PAGED_OUT : i % 3 == 1 ? MINCORE_INCORE : i % 2 ? 0 : (MINCORE_INCORE | MINCORE_PAGED_OUT); if (i % 3) mprotect(m + i * PG, PG, PROT_NONE); }
      mincore(m, NP * PG, real); size_t before = 0; for (size_t i = 0; i < NP; i += 3) before += (real[i] & MINCORE_INCORE) != 0;
      size_t r = snap_pretouch((uint64_t)(uintptr_t)m, PG, vec, 0, NP, NULL, &tried);
      mincore(m, NP * PG, real); size_t after = 0; for (size_t i = 0; i < NP; i += 3) after += (real[i] & MINCORE_INCORE) != 0;
      CK(r == 342 && tried == 342, "⑥ [0,1024) 读成 / 试读 期望 342 / 342 → 实 %zu / %zu", r, tried); CK(before == 0 && after == 342, "⑥ 该读的页驻留数 期望 读前 0、读后 342 → 实 %zu、%zu", before, after);
      r = snap_pretouch((uint64_t)(uintptr_t)m, PG, vec, 100, 1000, NULL, &tried); CK(r == 300 && tried == 300, "⑥ [100,1000) 读成 / 试读 期望 300 / 300 → 实 %zu / %zu", r, tried);
      mprotect(m, NP * PG, PROT_NONE);   // 下面三条：整块不可访问
      for (size_t i = 0; i < NP; i++) vec[i] = i < 255 ? MINCORE_PAGED_OUT : 0;
      r = snap_pretouch((uint64_t)(uintptr_t)m, PG, vec, 0, NP, NULL, &tried); CK(r == 0 && tried == 0, "⑥ 只有 255 页要取回 读成 / 试读 期望 0 / 0 → 实 %zu / %zu", r, tried);
      for (size_t i = 0; i < NP; i++) vec[i] = MINCORE_PAGED_OUT; _Atomic int stop = 1;
      r = snap_pretouch((uint64_t)(uintptr_t)m, PG, vec, 0, NP, &stop, &tried); CK(r == 0 && tried == 0, "⑥ stop 已置位 读成 / 试读 期望 0 / 0 → 实 %zu / %zu", r, tried);
      r = snap_pretouch((uint64_t)(uintptr_t)m, PG, vec, 0, NP, NULL, &tried); CK(r == 0 && tried == 1024, "⑥ 页都不可访问 读成 / 试读 期望 0 / 1024（不崩）→ 实 %zu / %zu", r, tried);
      munmap(m, NP * PG); free(vec); free(real); }
    // ⑧ 不可读段的多核先取回（snap_pretouch_seg）：存档不给原页临时加读，原地址读不到；不可读段经只读别名读同一物理页。
    //   1024 页没碰过的匿名内存整块 PROT_NONE、全标「换出」。期望（手算）：noread = 0（照原地址读）→ 读成 0、试读 1024，读后原地址驻留 0；
    //   noread = 1 → 读成 1024、试读 1024，读后原地址 mincore 报驻留 1024（读前 0）；原页仍不可访问（vm_region 报 protection 0，别名不改原页权限）；只标 255 页 → 0 / 0
    { const size_t NP = 1024, PG = 16384; uint8_t *m = mmap(NULL, NP * PG, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0); char *vec = malloc(NP), *real = malloc(NP); size_t tried = 99, in0 = 0, in1 = 0, in2 = 0;
      for (size_t i = 0; i < NP; i++) vec[i] = MINCORE_PAGED_OUT;
      mincore(m, NP * PG, real); for (size_t i = 0; i < NP; i++) in0 += (real[i] & MINCORE_INCORE) != 0;
      size_t r = snap_pretouch_seg((uint64_t)(uintptr_t)m, PG, vec, 0, NP, 0, NULL, &tried);
      mincore(m, NP * PG, real); for (size_t i = 0; i < NP; i++) in1 += (real[i] & MINCORE_INCORE) != 0;
      CK(r == 0 && tried == 1024 && in1 == 0, "⑧ 不可读段照原地址读 读成 / 试读 / 读后驻留 期望 0 / 1024 / 0 → 实 %zu / %zu / %zu", r, tried, in1);
      r = snap_pretouch_seg((uint64_t)(uintptr_t)m, PG, vec, 0, NP, 1, NULL, &tried);
      mincore(m, NP * PG, real); for (size_t i = 0; i < NP; i++) in2 += (real[i] & MINCORE_INCORE) != 0;
      CK(in0 == 0 && r == 1024 && tried == 1024 && in2 == 1024, "⑧ 不可读段经别名 读前驻留 / 读成 / 试读 / 读后驻留 期望 0 / 1024 / 1024 / 1024 → 实 %zu / %zu / %zu / %zu", in0, r, tried, in2);
      vm_address_t ra = (vm_address_t)m; vm_size_t rs = 0; natural_t dp = 0; vm_region_submap_info_data_64_t bi; mach_msg_type_number_t cnt = VM_REGION_SUBMAP_INFO_COUNT_64;
      int pr = vm_region_recurse_64(mach_task_self(), &ra, &rs, &dp, (vm_region_recurse_info_t)&bi, &cnt) == KERN_SUCCESS && ra == (vm_address_t)m ? (int)bi.protection : -1;
      CK(pr == 0, "⑧ 原页权限 期望 0（仍不可访问）→ 实 %d", pr);
      for (size_t i = 0; i < NP; i++) vec[i] = i < 255 ? MINCORE_PAGED_OUT : 0;
      r = snap_pretouch_seg((uint64_t)(uintptr_t)m, PG, vec, 0, NP, 1, NULL, &tried); CK(r == 0 && tried == 0, "⑧ 不可读段只有 255 页要取回 期望 0 / 0 → 实 %zu / %zu", r, tried);
      munmap(m, NP * PG); free(vec); free(real); }
    // ⑨ 窗口里真正要看的页（snap_win_want）：1000 页，vec 第 i 页 i%3==0 不驻留不换出、==1 驻留、==2 换出；「已释放」= 页号 % 5 == 0；共享范围 = 第 [100,200) 页和第 [900,950) 页。
    //   期望（这里按定义逐页算）：noread = 1 时 vec 有标记、没释放、不在共享范围 → 留原值，其余 0；noread = 0 时不看「已释放」（可读段的页不是待清零的页）
    { const uint64_t PG = 16384, LO = 0x7300000000ull; char vec[1000], wv[1000]; for (int i = 0; i < 1000; i++) vec[i] = i % 3 == 0 ? 0 : i % 3 == 1 ? MINCORE_INCORE : MINCORE_PAGED_OUT;
      uint64_t sb[2] = {LO + 100 * PG, LO + 900 * PG}, sn[2] = {100 * PG, 50 * PG};
      for (int nr = 0; nr < 2; nr++) { size_t bad = 0, want = 0; memset(wv, 9, sizeof wv);
          size_t r = snap_win_want(wv, vec, 0, 1000, LO, PG, nr, t_released, sb, sn, 2);
          for (int i = 0; i < 1000; i++) { int keep = vec[i] && !(nr && i % 5 == 0) && !((i >= 100 && i < 200) || (i >= 900 && i < 950)); want += (size_t)keep; bad += wv[i] != (keep ? vec[i] : 0); }
          CK(r == want && bad == 0 && want == (nr ? 452u : 566u), "⑨ noread=%d 回要看的页数 / 与逐页算的不同 期望 %u / 0 → 实 %zu / %zu", nr, nr ? 452u : 566u, r, bad); }
      memset(wv, 9, sizeof wv); size_t r = snap_win_want(wv, vec, 300, 700, LO, PG, 1, t_released, sb, sn, 2); size_t bad = 0, want = 0;
      for (int i = 300; i < 700; i++) { int keep = vec[i] && i % 5 != 0; want += (size_t)keep; bad += wv[i - 300] != (keep ? vec[i] : 0); }
      CK(r == want && bad == 0 && wv[400] == 9, "⑨ [300,700) 下标相对窗口开头、不写窗口外 期望 %zu / 0 → 实 %zu / %zu", want, r, bad);
      r = snap_win_want(wv, vec, 0, 1000, LO, PG, 1, NULL, sb, sn, 0); CK(r == 666, "⑨ 没有「已释放」查询、没有共享范围 期望 666（1000 页里 vec 有标记的）→ 实 %zu", r); }
    // ⑩ 多核先判零、先算哈希（snap_prescan）。1024 页匿名内存：第 i 页 i%4==0 全零、==1 各不相同的内容、==2 同一份内容（重复页）、==3 只有最后一个字节非零；
    //   i%5==0 的页标「不用看」，其余标驻留（i%7==0 的改标换出）。填好后留一份拷贝，原内存整块 PROT_NONE（不可读段），经只读别名调。
    //   期望由这里逐页对拷贝单线程算（不经被测函数）：不用看的页 cls = 0；全零 1；非零 2 且 hs = 哈希
    { const size_t NP = 1024, PG = 16384; uint8_t *m = mmap(NULL, NP * PG, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0), *cp = malloc(NP * PG); char *vec = malloc(NP);
      uint8_t *cls = malloc(NP); uint64_t *hs = malloc(NP * 8); uint64_t x = 88172645463325252ull;
      for (size_t i = 0; i < NP; i++) { uint8_t *p = m + i * PG;
          if (i % 4 == 1) for (size_t k = 0; k < PG; k += 8) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; memcpy(p + k, &x, 8); }
          else if (i % 4 == 2) memset(p, 0x5A, PG);
          else if (i % 4 == 3) p[PG - 1] = 1;
          vec[i] = i % 5 == 0 ? 0 : i % 7 == 0 ? MINCORE_PAGED_OUT : MINCORE_INCORE; }
      memcpy(cp, m, NP * PG); mprotect(m, NP * PG, PROT_NONE);
      snap_alias al; const uint8_t *q = snap_alias_map(&al, (uint64_t)(uintptr_t)m, NP * PG); CK(q != NULL, "⑩ 别名建不出");
      if (q) {
        size_t want = 0, bad = 0, nz = 0; for (size_t i = 0; i < NP; i++) { want += vec[i] != 0; hs[i] = 0xDEADull; }
        size_t r = snap_prescan(q, PG, vec, 0, NP, 1, t_zero, t_hash, cls, hs, NULL);
        for (size_t i = 0; i < NP; i++) { const uint8_t *p = cp + i * PG; int z = t_zero(p);
            if (!vec[i]) bad += cls[i] != 0 || hs[i] != 0xDEADull; else if (z) bad += cls[i] != 1 || hs[i] != 0xDEADull; else { nz++; bad += cls[i] != 2 || hs[i] != t_hash(p); } }
        CK(r == want && want == 819 && nz == 615 && bad == 0, "⑩ 整段 回要看的页数 / 非零页 / 与单线程算的不同 期望 819 / 615 / 0 → 实 %zu / %zu / %zu", r, nz, bad);
        size_t dup = 0; for (size_t i = 6; i < NP; i += 4) dup += vec[i] && vec[2] && hs[i] == hs[2] && cls[i] == 2; CK(dup > 150, "⑩ 重复页的哈希彼此相同 期望 > 150 页 → 实 %zu", dup);
        // 窗口不从 0 起：[101, 900) —— vec 按绝对页号读、cls / hs 的下标相对窗口开头（101 不是 5 的倍数：下标错开后「不用看」的页对不上）
        bad = 0; r = snap_prescan(q + 101 * PG, PG, vec, 101, 900, 1, t_zero, t_hash, cls, hs, NULL);
        for (size_t i = 101; i < 900; i++) { const uint8_t *p = cp + i * PG; int z = t_zero(p); size_t k = i - 101; bad += !vec[i] ? cls[k] != 0 : z ? cls[k] != 1 : cls[k] != 2 || hs[k] != t_hash(p); }
        CK(r == 640 && bad == 0, "⑩ [101,900) 回要看的页数 / 不同 期望 640 / 0 → 实 %zu / %zu", r, bad);
        // 不算哈希
        for (size_t i = 0; i < NP; i++) hs[i] = 0xDEADull; bad = 0; r = snap_prescan(q, PG, vec, 0, NP, 0, t_zero, t_hash, cls, hs, NULL);
        for (size_t i = 0; i < NP; i++) bad += hs[i] != 0xDEADull || (vec[i] && cls[i] != (t_zero(cp + i * PG) ? 1 : 2));
        CK(r == want && bad == 0, "⑩ 不算哈希 hs 被动过 / cls 不对的页 期望 0 → 实 %zu", bad);
        // 被叫停：不算（cls 全 0，逐页循环自己算）
        _Atomic int stop = 1; bad = 0; r = snap_prescan(q, PG, vec, 0, NP, 1, t_zero, t_hash, cls, hs, &stop); for (size_t i = 0; i < NP; i++) bad += cls[i] != 0;
        CK(bad == 0, "⑩ stop 已置位 cls 非 0 的页 期望 0 → 实 %zu", bad);
        // 要看的页不到门槛（255 页）：不起并行，回 0、cls 全 0
        char *v2 = calloc(NP, 1); for (size_t i = 0; i < 255; i++) v2[i * 4 + 1] = MINCORE_INCORE; memset(cls, 9, NP); bad = 0;
        r = snap_prescan(q, PG, v2, 0, NP, 1, t_zero, t_hash, cls, hs, NULL); for (size_t i = 0; i < NP; i++) bad += cls[i] != 0;
        CK(r == 0 && bad == 0, "⑩ 只有 255 页要看 回 / cls 非 0 的页 期望 0 / 0 → 实 %zu / %zu", r, bad);
        v2[255 * 4 + 1] = MINCORE_INCORE; r = snap_prescan(q, PG, v2, 0, NP, 1, t_zero, t_hash, cls, hs, NULL); CK(r == 256 && cls[1] == 2 && cls[0] == 0, "⑩ 256 页要看 回 期望 256 → 实 %zu", r);
        free(v2); snap_alias_unmap(&al); }
      munmap(m, NP * PG); free(cp); free(vec); free(cls); free(hs); }
    // ③ ⑦ ⑪ 接线
    { size_t n; uint8_t *src = slurp("runtime/src/snapshot.c", &n); CK(src && n != (size_t)-1, "③ 读不到 runtime/src/snapshot.c（要在仓库根目录跑）");
      if (src) { src[n] = 0; const char *s = (const char *)src; const char *dm = strstr(s, "static int dump_mem("); const char *end = dm ? strstr(dm, "\n}\n") : NULL;
        CK(dm && end, "③ 找不到 dump_mem");
        if (dm && end) { size_t len = (size_t)(end - dm); char *body = malloc(len + 1); memcpy(body, dm, len); body[len] = 0;
          CK(has(body, "snap_dw_begin(&dw, f, !atomic_load(&g_snap_abandoned) && !afail)"), "③ / ⑦ dump_mem 没按直写调 snap_dw_begin（已放弃 / 别名建不出的这次不分缓冲）");
          CK(has(body, "if (!(i % SNAP_PRE_WIN)) {") && has(body, "snap_win_want(pre_wv, vec, i, i + wn, lo, pg, noread, s2a_snap_page_released, sb, sn, ns);") &&
             has(body, "snap_pretouch_seg(lo + i * pg, pg, pre_wv, 0, wn, noread, &g_snap_abandoned, &tried);") && !has(body, "gfd < 0 &&"), "⑦ 逐页循环里没接多核先取回（或又限定了没开文件后备）");
          CK(has(body, "snap_alias_map(&blk, lo + i * pg, (uint64_t)wn * pg)") &&
             has(body, "snap_prescan(wq, pg, pre_wv, 0, wn, hk && hv, page_zero, page_hash, ps_cls, ps_h, &g_snap_abandoned)") &&
             has(body, "if (pc == 1 || (!pc && page_zero(pp))) continue;") && has(body, "pc == 2 ? ps_h[i - ps_i0] : page_hash(pp)") && has(body, "uint8_t pc = i - ps_i0 < ps_n ? ps_cls[i - ps_i0] : 0;"),
             "⑪ 逐页循环里没接多核先判零（或没查表）");
          CK(has(body, "snap_dw_put(&dw, &s.a, 8)") && has(body, "snap_dw_put(&dw, &s.n, 8)") && has(body, "snap_dw_put(&dw, &cl, 8)"), "③ 记录头没经 snap_dw_put");
          CK(has(body, "snap_dw_put(&dw, out[k], cl)") && !has(body, "(const uint8_t *)s.a"), "③ 数据没经 snap_dw_put，或又直接读游戏内存写（压缩时每段经只读别名拷进 out[k]，压不了的也是）");
          CK(has(body, "snap_dw_put(&dw, &z, 8)") && has(body, "snap_dw_end(&dw)"), "③ 结束标记 / 收尾没经 snap_dw");
          CK(has(body, "if (atomic_load(&g_snap_abandoned)) { e = 1; break; }") && has(body, "if (e) snap_dw_cancel(&dw);"), "③ 出错 / 放弃后没作废写入");
          CK(!has(body, ", f) != 1") && !has(body, ", f) != cl"), "③ dump_mem 里还有直接 fwrite 到 f 的写");
          free(body); }
        CK(has(s, "#include \"snap_dw.h\""), "③ snapshot.c 没包含 snap_dw.h"); }
      free(src); }
    char cmd[1200]; snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir); if (system(cmd)) {}
    printf("%s t_snap_dw: %d checks, %d failed\n", g_fail ? "✗" : "✓", g_ok + g_fail, g_fail);
    return g_fail ? 1 : 0;
}
