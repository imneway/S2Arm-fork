// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档：预排布贴图恢复时内容从哪来（nvn_snap_src.inc）。
// 12-09 iPad 创之轨迹：游戏改了文字贴图、还没再画到它就存档，存下的显卡内容是旧字；读档把旧字盖回去并标成「GPU 写过」，那一行一直显示旧字。
// 期望按语义手写：预排布贴图的内容在游戏内存里，显卡写过的部分才以显卡为准。四张 256×256 RGBA8 贴图走真的建贴图 / 上传 / 显卡拷贝 / 脏页跟踪：
//   T1 显卡没写过：游戏内存 0x11 传上去之后，游戏整张改成 0x22、没再取用 → 存 → 读：期望整张 0x22（修前：0x11），读完仍是「显卡没写过」
//   T2 显卡整张写成 0x77（游戏内存仍是 0x11），游戏之后没动 → 期望整张 0x77，读完标着「GPU 写过」
//   T3 显卡整张写成 0x77，之后游戏把存储的第一页（16 KB）改成 0xC3、没再取用 → 期望正好 16384 字节是 0xC3、其余 0x77、没有 0x11（修前：0xC3 一个都没有）
//   T4 显卡整张写成 0x77，之后游戏只写了同一宿主页里不属于它的字节 → 期望整张 0x77（邻居的写不能把它那一页换成游戏内存里的 0x11）
//   ① 来源表记的张数：以游戏内存为准 1 张（T1）、按页补传 1 张（T3）
//   ② 读档后四张的内容与标记如上
//   ③ 读档后照常用：T1 游戏再整张改成 0x44 → 0x44；T2 游戏改第一页成 0x55 → 16384 字节 0x55、其余 0x77
//   ④ 对照（没有来源表 = 加这张表之前存的快照）：同 T1 的情形照旧写回，读出来是旧的 0x11、标着「GPU 写过」——说明 ② 的 T1 是来源表起的作用
#include "../gfx/nvn/nvn_mtl.m"
#include "../gfx/nvn/nvn_protos.h"
#include <signal.h>
extern void *h_nvnBootstrapLoader(const char *name);
int s2a_direct_fault(void *addr, int is_write, void *uctx);
static unsigned checks, failures;
#define REQUIRE(c) do { if (!(c)) { fprintf(stderr, "SETUP FAIL %s:%d %s\n", __FILE__, __LINE__, #c); exit(2); } } while (0)
#define CHECK(c, ...) do { checks++; int ok_ = !!(c); failures += !ok_; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)
static void *api(const char *name) { void *p = h_nvnBootstrapLoader(name); REQUIRE(p); return p; }
#define API(name) ((NVNT_##name)api(#name))
enum { POOL_SIZE = 32 << 20, W = 256, TB = W * W * 4, SRC_OFF = 20 << 20, RD_OFF = 24 << 20 };
static NVNdevice device; static NVNqueue queue; static NVNmemoryPool pool; static NVNcommandBuffer commands; static uint8_t *memory; static NVNbufferAddress base;
static void fault(int s, siginfo_t *si, void *uc) { if (s2a_direct_fault(si->si_addr, 1, uc)) return; signal(s, SIG_DFL); }
static void begin_cmd(void) { API(nvnCommandBufferAddCommandMemory)(&commands, &pool, 0, 1 << 20); API(nvnCommandBufferBeginRecording)(&commands); }
static void submit_cmd(void) {
    NVNcommandHandle h = API(nvnCommandBufferEndRecording)(&commands); REQUIRE(h != 0);
    API(nvnQueueSubmitCommands)(&queue, 1, &h); API(nvnQueueFinish)(&queue); REQUIRE(!mtl_last_commit_error());
}
static const tex_t *T(NVNtexture *t) { return (const tex_t *)t; }
static NvPkg *PK(NVNtexture *t) { id o = tex_get(T(t)->serial); REQUIRE([o isKindOfClass:[NvPkg class]]); return o; }
// 建一张：存储在池的 off 处，先填 fill，取用一次（上传 + 等页哈希落地）
static void mk(NVNtexture *t, size_t off, uint8_t fill) {
    NVNtextureBuilder b; API(nvnTextureBuilderSetDefaults)(&b); API(nvnTextureBuilderSetDevice)(&b, &device);
    API(nvnTextureBuilderSetTarget)(&b, NVN_TEXTURE_TARGET_2D); API(nvnTextureBuilderSetSize2D)(&b, W, W);
    API(nvnTextureBuilderSetLevels)(&b, 1); API(nvnTextureBuilderSetFormat)(&b, NVN_FORMAT_RGBA8);
    size_t sz = API(nvnTextureBuilderGetStorageSize)(&b); REQUIRE(sz == TB);
    memset(memory + off, fill, sz); API(nvnTextureBuilderSetStorage)(&b, &pool, (ptrdiff_t)off);
    memset(t, 0, sizeof *t); REQUIRE(API(nvnTextureInitialize)(t, &b));
    API(nvnMemoryPoolFlushMappedRange)(&pool, (ptrdiff_t)off, (ptrdiff_t)sz);
    nvn_be_sub_begin(); id<MTLTexture> m = tex_mtl(T(t)); uint64_t f = nvn_be_sub_commit(); REQUIRE(nvn_be_wait(f, 10000000000ull)); REQUIRE(m != nil);
    NvPkg *pk = PK(t); for (int i = 0; i < 500 && pk->ph && !ph_usable(pk->ph, pk->nph); i++) usleep(1000);
    REQUIRE(pk->ph && ph_usable(pk->ph, pk->nph) && pk->span && !pk->pgpu);
    if (!g_snap_texaddr.klen) nvn_hm_init(&g_snap_texaddr, 8);
    nvn_hm_put(&g_snap_texaddr, &T(t)->serial, (void *)t);   // 存档模式下建贴图时登记的那张表（单测里存档开关没开，手动登记）
}
static void gpu_fill(NVNtexture *t, uint8_t v) {   // 显卡把整张写成 v（游戏内存不动）
    memset(memory + SRC_OFF, v, TB); NVNcopyRegion whole = {0, 0, 0, W, W, 1};
    begin_cmd(); API(nvnCommandBufferCopyBufferToTexture)(&commands, base + SRC_OFF, t, NULL, &whole, 0); submit_cmd();
    REQUIRE(PK(t)->pgpu);
}
static size_t g_cnt[256];
static void rd(NVNtexture *t) {   // 把贴图读回池里，数各字节值的个数
    memset(memory + RD_OFF, 0, TB); NVNcopyRegion whole = {0, 0, 0, W, W, 1};
    begin_cmd(); API(nvnCommandBufferCopyTextureToBuffer)(&commands, t, NULL, &whole, base + RD_OFF, 0); submit_cmd();
    memset(g_cnt, 0, sizeof g_cnt); for (size_t i = 0; i < TB; i++) g_cnt[memory[RD_OFF + i]]++;
}
static void save(const char *dir, int *ng, int *npg) {
    char p[1200]; uint64_t by = 0; snprintf(p, sizeof p, "%s/gfx_pkg.bin", dir);
    REQUIRE(snap_dump_pkg(p, &by) >= 0); REQUIRE(!snap_src_save(dir, ng, npg));
}
static void restore(const char *dir, NVNtexture **tv, int n, int *put) {   // 同 nvn_snap_restore_body 里那三步
    nvn_hmap addr = {0}; nvn_hm_init(&addr, 8); for (int i = 0; i < n; i++) nvn_hm_put(&addr, &T(tv[i])->serial, (void *)tv[i]);
    char p[1200]; int miss = 0; snprintf(p, sizeof p, "%s/gfx_pkg.bin", dir);
    snap_src_load(dir); snap_put_pkg(p, &addr, put, &miss); REQUIRE(!miss);
    printf("  来源表 %s；以游戏内存为准 %d 张、按页补传 %d 张、补传没成 %d 张；写回 %d 张\n", g_snap_src_has ? "有" : "没有", g_snap_src_guest, g_snap_src_pages, g_snap_src_bad, *put);
    snap_src_done(); nvn_hm_clear(&addr, NULL);
}
int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0); alarm(120);
    struct sigaction sa = {0}; sa.sa_sigaction = fault; sa.sa_flags = SA_SIGINFO; sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
    NVNdeviceBuilder db; API(nvnDeviceBuilderSetDefaults)(&db); REQUIRE(API(nvnDeviceInitialize)(&device, &db));
    NVNqueueBuilder qb; API(nvnQueueBuilderSetDefaults)(&qb); API(nvnQueueBuilderSetDevice)(&qb, &device); REQUIRE(API(nvnQueueInitialize)(&queue, &qb));
    REQUIRE(!posix_memalign((void **)&memory, 65536, POOL_SIZE)); memset(memory, 0, POOL_SIZE);
    NVNmemoryPoolBuilder pb; API(nvnMemoryPoolBuilderSetDefaults)(&pb); API(nvnMemoryPoolBuilderSetDevice)(&pb, &device);
    API(nvnMemoryPoolBuilderSetStorage)(&pb, memory, POOL_SIZE);
    API(nvnMemoryPoolBuilderSetFlags)(&pb, NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED | NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(API(nvnMemoryPoolInitialize)(&pool, &pb));
    REQUIRE(API(nvnCommandBufferInitialize)(&commands, &device));
    static uint8_t control[16384]; API(nvnCommandBufferAddControlMemory)(&commands, control, sizeof control);
    base = API(nvnMemoryPoolGetBufferAddress)(&pool);
    size_t pg = nvn_dirty_page_size(); REQUIRE(pg == 16384);
    char dir[] = "/tmp/t_nvn_snap_src.XXXXXX"; REQUIRE(mkdtemp(dir));

    static NVNtexture t1, t2, t3, t4, t5;
    size_t o1 = 4 << 20, o2 = 6 << 20, o3 = 8 << 20, o4 = (10 << 20) + 0x2000, o5 = 12 << 20;
    mk(&t1, o1, 0x11); mk(&t2, o2, 0x11); mk(&t3, o3, 0x11); mk(&t4, o4, 0x11);
    gpu_fill(&t2, 0x77); gpu_fill(&t3, 0x77); gpu_fill(&t4, 0x77);
    memset(memory + o1, 0x22, TB);            // T1：游戏整张改了，没再取用
    memset(memory + o3, 0xC3, pg);            // T3：游戏改了第一页，没再取用
    memory[o4 - 0x2000 + 0x100] = 0xBB;       // T4：同一宿主页里、不属于它的字节
    int ng = 0, npg = 0; save(dir, &ng, &npg);
    CHECK(ng == 1 && npg == 1, "① 来源表：以游戏内存为准 %d 张（期望 1：T1）、按页补传 %d 张（期望 1：T3）", ng, npg);

    NVNtexture *tv[] = {&t1, &t2, &t3, &t4}; int put = 0; restore(dir, tv, 4, &put);
    rd(&t1); CHECK(g_cnt[0x22] == TB && !PK(&t1)->pgpu, "② T1 游戏改过没传的：0x22 %zu 字节（期望 %d）、旧的 0x11 %zu 字节（期望 0）、「GPU 写过」标记 %s（期望 没有）", g_cnt[0x22], TB, g_cnt[0x11], PK(&t1)->pgpu ? "有" : "没有");
    rd(&t2); CHECK(g_cnt[0x77] == TB && PK(&t2)->pgpu, "② T2 显卡写过、游戏没动：0x77 %zu 字节（期望 %d）、标记 %s（期望 有）", g_cnt[0x77], TB, PK(&t2)->pgpu ? "有" : "没有");
    rd(&t3); CHECK(g_cnt[0xC3] == pg && g_cnt[0x77] == TB - pg && !g_cnt[0x11], "② T3 显卡写过、游戏后改一页：0xC3 %zu 字节（期望 %zu）、0x77 %zu 字节（期望 %zu）、0x11 %zu 字节（期望 0）", g_cnt[0xC3], pg, g_cnt[0x77], TB - pg, g_cnt[0x11]);
    rd(&t4); CHECK(g_cnt[0x77] == TB, "② T4 显卡写过、同页邻居被写：0x77 %zu 字节（期望 %d）、0x11 %zu 字节（期望 0）", g_cnt[0x77], TB, g_cnt[0x11]);
    CHECK(put == 3, "② 写回 %d 张（期望 3：T2、T3、T4；T1 不写回）", put);

    memset(memory + o1, 0x44, TB); rd(&t1); CHECK(g_cnt[0x44] == TB, "③ 读档后 T1 游戏再整张改：0x44 %zu 字节（期望 %d）", g_cnt[0x44], TB);
    memset(memory + o2, 0x55, pg); rd(&t2); CHECK(g_cnt[0x55] == pg && g_cnt[0x77] == TB - pg, "③ 读档后 T2 游戏改第一页：0x55 %zu 字节（期望 %zu）、0x77 %zu 字节（期望 %zu）", g_cnt[0x55], pg, g_cnt[0x77], TB - pg);

    char dir2[] = "/tmp/t_nvn_snap_src.XXXXXX"; REQUIRE(mkdtemp(dir2));
    mk(&t5, o5, 0x11); memset(memory + o5, 0x22, TB); save(dir2, &ng, &npg);
    char q[1200]; snprintf(q, sizeof q, "%s/gfx_pkgsrc.bin", dir2); REQUIRE(!unlink(q));
    NVNtexture *tw[] = {&t1, &t2, &t3, &t4, &t5}; restore(dir2, tw, 5, &put);   // 文件里五张都有
    rd(&t5); CHECK(g_cnt[0x11] == TB && PK(&t5)->pgpu && put >= 1, "④ 对照（没有来源表）：照旧写回，读出旧的 0x11 %zu 字节（期望 %d）、新的 0x22 %zu 字节（期望 0）、标记 %s（期望 有）", g_cnt[0x11], TB, g_cnt[0x22], PK(&t5)->pgpu ? "有" : "没有");

    printf("%s t_nvn_snap_src: %u checks, %u failures\n", failures ? "✗" : "✓", checks, failures);
    return failures ? 1 : 0;
}}
