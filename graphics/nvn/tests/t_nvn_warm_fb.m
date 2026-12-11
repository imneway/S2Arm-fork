// 本机现编过的着色器（兜底目录 DM_MSL_FALLBACK 里同链同翻译器指纹的 <键>_b.metal + .json）要进预热和预取，不能当「别的游戏版本」丢掉。
//   11-06 七龙珠 电光炸裂 ZERO 测试设备1：一局里从兜底目录载入的 25 个库全不在包映射表（2105 键）里；预热清单 pso_user.tsv 里用到它们的行被 warm_stale 判过期
//   （「not in the shader map 429」），ProgramSetShaders 时的预取只查包映射表、取不到阶段也不载，于是每局第一次画到都在提交线程现编 MSL。
// 期望（按规则手写，与被测实现无关）：包映射表只有键 K（vertex）；兜底目录有 F（本机指纹）、O（旧翻译器指纹）；Z 哪里都没有
//   ① warm_stale：K_b / F_b 不算过期，O_b（本机旧翻译器译过）也不算（D-NJC8：预热里按单支重译），Z_b 算过期（期望 0 / 0 / 0 / 1）
//   ② warm_parse 一份清单 R(F_b 顶点、无片元) + S F_b 0 + S O_b 0 + S Z_b 0 → 任务 3 个（渲染 1 个、顶点键 F_b；着色器 2 个：F_b、O_b），计入 3 行
//   ③ 预取：F 按 ProgramSetShaders 时 dm_shader_miss 的做法登记进运行时映射（mtl_shmap_rt_add F vertex）后 nvn_be_shader_prefetch(F)
//      → 预取通道真载出 F_b（真 Metal 从 MSL 编库，入口 plain），交接表里有 kind 3 的 F_b、预取计数 +1
//   ④ 边界：G 在兜底目录、但运行时映射没登记（游戏这局没建用它的程序）→ 预取不载（计数不变、交接表没有 G_b）
//   ⑤ 11-06 预热收尾单核（异度3 一对着色器 73 行串行）：同一对着色器 2 行（渲染状态不同）→ 2 个任务、各 1 行（修前按对合成 1 个任务 2 行）
//   ⑥–⑧ D-NJC8（#2158，S2Arm 更新后首局 616 支全在提交线程现编）：兜底目录里旧翻译器指纹的 <键>_b + 补料（shader_miss/<键>.ctl / .code）→ 预热 warm_shader
//      用补料按本机翻译器重译（dsh_miss.inc dm_shader_refresh）再载：⑥ 重译出同样源码 → 载出、json 指纹换成本机的、计「源码没变」1；
//      ⑦ 重译出不同源码 → 载出、计「变了」1；⑧ 没有补料 → 不载、翻译器不被调、计「做不了·没有客体输入」1
//   ⑫ D-PTC8：多条线程同时解析含兜底键的清单不崩、任务数与集合键数都对（详见 ⑫ 处）
//   ⑬ 解析清单前多核先过一遍兜底目录（warm_fb_prefill）：判定与逐个读相同、读兜底文件次数降下来；⑬b「见过」解析完就清；⑬c 与另一条线程的解析同时跑（详见 ⑬ 处）
//   ⑨–⑪ #2158 B（真机那 1 支）：只写层的几何着色器设计上只有 <键>_b.json（带 gs_slice）、没有 .metal：⑨ 旧指纹的 gs json + 几何补料 → 重译成功、计「没变」1
//      （按 gs_slice 前后比）、之后 dm_shader_reuse 认得它（跨局复用不重编）；⑩ 重译出不同的 gs_slice → 计「变了」1；
//      ⑪ 做不了按原因分开计：补料是顶点的、json 说几何 → 计「补料核不过」1、不计「没有客体输入」
//   反证（#2158 B 修前，dsh_have 要 .metal）：⑨ 计成「做不了」、reuse 不认，⑩ 同样计成「做不了」
// 反证（修前）：同一单测编改前的 nvn_mtl.m（-DNVN_WARM_FB_SOURCE=...）→ ① F_b 算过期、② 只剩 0 个任务、③ 交接表没有 F_b
//   （D-NJC8 修前）：① O_b 算过期、⑥ ⑦ 载不出（旧翻译器译过的整批作废）
#ifndef NVN_WARM_FB_SOURCE
#define NVN_WARM_FB_SOURCE "../gfx/nvn/nvn_mtl.m"
#endif
#include NVN_WARM_FB_SOURCE

static unsigned checks, fails;
#define REQUIRE(x) do { if (!(x)) { fprintf(stderr, "FAIL setup %s:%d %s\n", __FILE__, __LINE__, #x); exit(2); } } while (0)
#define VERIFY(c, ...) do { checks++; int ok_ = !!(c); if (!ok_) fails++; printf("%s ", ok_ ? "PASS" : "FAIL"); printf(__VA_ARGS__); putchar('\n'); fflush(stdout); } while (0)

// 本测扮演链了 S2A.Aot 的 App：兜底目录 json 的翻译器指纹与它相同才算本机现编的（nvn_mtl.m fb_json_current，dlsym 在主程序里找到它）
const char *s2a_dsh_xfp(void) { return "0123456789abcdef"; }
static NSString *fallback;
static NSString *const vertex_source = @"#include <metal_stdlib>\nusing namespace metal;\n"
    "struct V { float4 p [[position]]; float value; };\n"
    "float4 pos(uint i) { const float2 p[3] = {float2(-1,-1), float2(3,-1), float2(-1,3)}; return float4(p[i], 0, 1); }\n"
    "vertex V plain(uint i [[vertex_id]]) { return {pos(i), 0.25}; }\n"
    "vertex V zero(uint i [[vertex_id]]) { return {pos(i), 0.5}; }\n";
static void fixture(NSString *key, NSString *xfp) {
    NSError *e = nil;
    REQUIRE([vertex_source writeToFile:[fallback stringByAppendingPathComponent:[key stringByAppendingString:@".metal"]] atomically:YES encoding:NSUTF8StringEncoding error:&e]);
    NSDictionary *j = @{@"chain": @DMSH_CHAIN, @"xfp": xfp, @"route": @"B", @"stage": @"vs", @"bindings": @[], @"entry": @"plain", @"entry_z": @"zero"};
    NSData *d = [NSJSONSerialization dataWithJSONObject:j options:0 error:nil]; REQUIRE(d);
    REQUIRE([d writeToFile:[fallback stringByAppendingPathComponent:[key stringByAppendingString:@".json"]] atomically:YES]);
}
static WarmItem *handed(NSString *key) {
    WarmItem *found = nil;
    os_unfair_lock_lock(&g_warm_lock);
    for (WarmItem *it in g_warm_items) if (it->kind == 3 && [it->key isEqual:key]) { found = it; break; }
    os_unfair_lock_unlock(&g_warm_lock);
    return found;
}
// 本测扮演 S2A.Dsh 现编入口（dsh_miss.inc dlsym s2a_dsh_compile）：把 retrans_src 写成 <键>_b.metal，json 记本机指纹；
//   几何（阶段 3）照 S2A.Dsh 只写层的那一支：只写 json（gs_slice 的 comp 取 gs_comp），不写 .metal
static NSString *retrans_src; static int retrans_calls; static NSString *gs_comp = @"x";
static NSDictionary *gs_json(NSString *xfp, NSString *comp) { return @{@"chain": @DMSH_CHAIN, @"xfp": xfp, @"route": @"B", @"stage": @"gs", @"gs_slice": @{@"loc": @0, @"comp": comp}, @"bindings": @[]}; }
int s2a_dsh_compile(const char *key, int stage, const void *code, size_t nc, const void *ctl, size_t nt, const char *out) {
    (void)code; (void)nc; (void)ctl; (void)nt; retrans_calls++;
    NSString *k = [@(key) stringByAppendingString:@"_b"], *o = @(out);
    if (stage == 3) return [[NSJSONSerialization dataWithJSONObject:gs_json(@"0123456789abcdef", gs_comp) options:NSJSONWritingSortedKeys error:nil] writeToFile:[o stringByAppendingPathComponent:[k stringByAppendingString:@".json"]] atomically:YES] ? 0 : 1;
    if (![retrans_src writeToFile:[o stringByAppendingPathComponent:[k stringByAppendingString:@".metal"]] atomically:YES encoding:NSUTF8StringEncoding error:nil]) return 1;
    NSDictionary *j = @{@"chain": @DMSH_CHAIN, @"xfp": @"0123456789abcdef", @"route": @"B", @"stage": @"vs", @"bindings": @[], @"entry": @"plain", @"entry_z": @"zero"};
    return [[NSJSONSerialization dataWithJSONObject:j options:0 error:nil] writeToFile:[o stringByAppendingPathComponent:[k stringByAppendingString:@".json"]] atomically:YES] ? 0 : 1;
}
// 补料：一支 Switch 1 着色器的控制段（0x710 字节，+0x20 自报长度、+0x704 代码长）+ 代码区（NVN 头魔数、SPH 字 0 阶段字段 t：1 = 顶点、4 = 几何）
static void salvage_t(NSString *dir, NSString *key, uint32_t t) {
    uint8_t ctl[0x710] = {0}, code[0x80] = {0}; uint32_t nctl = sizeof ctl, ncode = sizeof code, w = (t << 10) | 1;
    memcpy(ctl + 0x20, &nctl, 4); memcpy(ctl + 0x704, &ncode, 4); memcpy(code, "\x78\x56\x34\x12", 4); memcpy(code + 0x30, &w, 4);
    REQUIRE([[NSData dataWithBytes:ctl length:sizeof ctl] writeToFile:[dir stringByAppendingPathComponent:[key stringByAppendingString:@".ctl"]] atomically:YES]);
    REQUIRE([[NSData dataWithBytes:code length:sizeof code] writeToFile:[dir stringByAppendingPathComponent:[key stringByAppendingString:@".code"]] atomically:YES]);
}
static void salvage(NSString *dir, NSString *key) { salvage_t(dir, key, 1); }
static void gs_fixture(NSString *key, NSString *xfp, NSString *comp) {
    REQUIRE([[NSJSONSerialization dataWithJSONObject:gs_json(xfp, comp) options:NSJSONWritingSortedKeys error:nil] writeToFile:[fallback stringByAppendingPathComponent:[key stringByAppendingString:@"_b.json"]] atomically:YES]);
}
static void key_md(NSString *k, uint8_t md[8]) { for (int i = 0; i < 8; i++) { unsigned v; REQUIRE(sscanf(k.UTF8String + 2 * i, "%2x", &v) == 1); md[i] = (uint8_t)v; } }

int main(void) { @autoreleasepool {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char tmp[] = "/tmp/t_nvn_warm_fb_XXXXXX"; REQUIRE(mkdtemp(tmp)); NSString *root = @(tmp);
    fallback = [root stringByAppendingPathComponent:@"fallback"];
    NSString *miss = [root stringByAppendingPathComponent:@"shader_miss"];
    REQUIRE([NSFileManager.defaultManager createDirectoryAtPath:miss withIntermediateDirectories:YES attributes:nil error:nil]);
    setenv("S2A_SHADER_SALVAGE", miss.fileSystemRepresentation, 1);
    REQUIRE([NSFileManager.defaultManager createDirectoryAtPath:fallback withIntermediateDirectories:YES attributes:nil error:nil]);
    NSString *K = @"1111111111111111", *F = @"f0f0f0f0f0f0f0f0", *O = @"0e0e0e0e0e0e0e0e", *Z = @"0123456789abcdef", *G = @"9a9a9a9a9a9a9a9a";
    NSString *map = [root stringByAppendingPathComponent:@"shader_map.tsv"];
    NSString *mapline = [NSString stringWithFormat:@"original\t0\tvertex\t%@\n", K];
    REQUIRE([mapline writeToFile:map atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    REQUIRE([NSFileManager.defaultManager createDirectoryAtPath:[root stringByAppendingPathComponent:@"b-" DMSH_CHAIN] withIntermediateDirectories:YES attributes:nil error:nil]);
    setenv("DM_NVN_SHMAP", map.fileSystemRepresentation, 1); setenv("DM_MSL_DIR", root.fileSystemRepresentation, 1);
    setenv("DM_MSL_FALLBACK", fallback.fileSystemRepresentation, 1); setenv("DM_PSO_MANIFEST", "off", 1);
    setenv("DM_PSO_ARCHIVE", "0", 1); setenv("DM_PSO_USER", [root stringByAppendingPathComponent:@"user.tsv"].fileSystemRepresentation, 1);
    mtl_init(); shmap_load();
    REQUIRE(g_shmap[K] && !g_shmap[F]);
    fixture([F stringByAppendingString:@"_b"], @"0123456789abcdef"); fixture([O stringByAppendingString:@"_b"], @"fedcba9876543210"); fixture([G stringByAppendingString:@"_b"], @"0123456789abcdef");

    NSMutableSet<NSString *> *st = [NSMutableSet set];
    int k = warm_stale([K stringByAppendingString:@"_b"], st), f = warm_stale([F stringByAppendingString:@"_b"], st);
    int o = warm_stale([O stringByAppendingString:@"_b"], st), z = warm_stale([Z stringByAppendingString:@"_b"], st);
    VERIFY(!k && !f && !o && z, "① K_b / F_b / O_b / Z_b 过期判定 得 %d / %d / %d / %d，期望 0 / 0 / 0 / 1", k, f, o, z);

    pso_skey sk; memset(&sk, 0, sizeof sk); snprintf(sk.vs, sizeof sk.vs, "%s_b", F.UTF8String);
    char hx[sizeof sk * 2 + 1]; pso_skey_hex(&sk, hx);
    NSString *list = [NSString stringWithFormat:@"# user\nR\t%s\nS\t%@_b\t0\nS\t%@_b\t0\nS\t%@_b\t0\n", hx, F, O, Z];
    NSString *path = [root stringByAppendingPathComponent:@"pso_user_list.tsv"];
    REQUIRE([list writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil]);
    long lines = 0; NSArray<WarmTask *> *tasks = warm_parse(@[path], &lines);
    int nr = 0, ns = 0; NSString *vk = @"";
    for (WarmTask *t in tasks) { if (t->kind == 1) { nr++; vk = t->vkey; } else if (t->kind == 0) ns++; }
    VERIFY(tasks.count == 3 && nr == 1 && ns == 2 && [vk isEqualToString:[F stringByAppendingString:@"_b"]] && lines == 3,
           "② 清单 4 行 → 任务 %lu 个（渲染 %d、着色器 %d，渲染任务顶点键 %s，计入 %ld 行；期望 3 / 1 / 2 / F_b / 3）", (unsigned long)tasks.count, nr, ns, vk.UTF8String, lines);

    // ⑫ D-PTC8（0.6.13 起局即 abort）：两份清单同时解析（云端种子在另一条队列上 warm_parse，本机清单同时在预热路径上），兜底目录那支同时往集合里加键。
    //   期望（按规则手写）：4 条线程 × 30 轮同时解析同一份 300 个兜底键的清单（每轮开始前清空集合，各线程等齐再开跑）→ 不崩，每条线程每轮都得 300 个任务，
    //   每轮结束集合里正好 300 个键。反证：warm_fb_ok_has / warm_fb_ok_add 去掉锁 → 进程在 CoreFoundation 里 abort（概率性，见提交说明里的次数）
    { enum { NK = 300, NT = 4, NR = 30 }; NSMutableString *ml = [NSMutableString string];
      for (int i = 0; i < NK; i++) { NSString *kk = [NSString stringWithFormat:@"c%015x", i]; fixture([kk stringByAppendingString:@"_b"], @"0123456789abcdef"); [ml appendFormat:@"S\t%@_b\t0\n", kk]; }
      NSString *pm = [root stringByAppendingPathComponent:@"pso_race_list.tsv"]; REQUIRE([ml writeToFile:pm atomically:YES encoding:NSUTF8StringEncoding error:nil]);
      __block _Atomic int bad = 0; int setbad = 0;
      for (int r = 0; r < NR; r++) {
          os_unfair_lock_lock(&g_warm_fb_lk); g_warm_fb_ok = nil; os_unfair_lock_unlock(&g_warm_fb_lk);
          __block _Atomic int ready = 0; dispatch_group_t g = dispatch_group_create();
          for (int th = 0; th < NT; th++) dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ @autoreleasepool {
              atomic_fetch_add(&ready, 1); while (atomic_load(&ready) < NT) ;
              long ln = 0; NSArray<WarmTask *> *ts = warm_parse(@[pm], &ln); if (ts.count != NK || ln != NK) atomic_fetch_add(&bad, 1); } });
          dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
          os_unfair_lock_lock(&g_warm_fb_lk); setbad += g_warm_fb_ok.count != NK; os_unfair_lock_unlock(&g_warm_fb_lk);
      }
      VERIFY(atomic_load(&bad) == 0 && setbad == 0, "⑫ %d 条线程 × %d 轮同时解析 %d 个兜底键的清单：任务数不对 %d 次、集合键数不对 %d 轮（期望 0 / 0，且不崩）", NT, NR, NK, atomic_load(&bad), setbad); }

    { pso_skey s2 = sk; s2.merged = 1; char h2[sizeof s2 * 2 + 1]; pso_skey_hex(&s2, h2);   // ⑤ 同一对着色器两行渲染状态不同
      NSString *l2 = [NSString stringWithFormat:@"R\t%s\nR\t%s\n", hx, h2], *p2 = [root stringByAppendingPathComponent:@"pso_pair_list.tsv"];
      REQUIRE([l2 writeToFile:p2 atomically:YES encoding:NSUTF8StringEncoding error:nil]);
      long n2 = 0; NSArray<WarmTask *> *t2 = warm_parse(@[p2], &n2); int r1 = 0; for (WarmTask *t in t2) r1 += t->kind == 1 && t->rs.count == 1;
      VERIFY(t2.count == 2 && r1 == 2 && n2 == 2, "⑤ 同一对着色器 2 行 → 任务 %lu 个（每个 1 行的渲染任务 %d 个，计入 %ld 行；期望 2 / 2 / 2：一行一个任务，收尾能分到各核）", (unsigned long)t2.count, r1, n2); }

    uint8_t md[8]; uint64_t n0 = g_shpre_n;
    mtl_shmap_rt_add(F.UTF8String, "vertex");   // ProgramSetShaders 时 dm_shader_miss 见兜底目录已有（dsh_have）就这样登记
    key_md(F, md); nvn_be_shader_prefetch(md); shpre_sync();
    WarmItem *it = handed([F stringByAppendingString:@"_b"]);
    VERIFY(it && it->shader && it->shader->fn && [it->shader->ventry isEqualToString:@"plain"] && g_shpre_n == n0 + 1,
           "③ 预取载出本机现编过的 F_b：交接 %s、函数 %s、入口 %s、预取计数 +%llu（期望 有 / 有 / plain / +1）",
           it ? "有" : "无", it && it->shader && it->shader->fn ? "有" : "无", it && it->shader ? it->shader->ventry.UTF8String : "-", (unsigned long long)(g_shpre_n - n0));

    n0 = g_shpre_n; key_md(G, md); nvn_be_shader_prefetch(md); shpre_sync();
    VERIFY(!handed([G stringByAppendingString:@"_b"]) && g_shpre_n == n0, "④ 运行时映射没登记的 G：交接 %s、预取计数 +%llu（期望 无 / +0）",
           handed([G stringByAppendingString:@"_b"]) ? "有" : "无", (unsigned long long)(g_shpre_n - n0));

    {   // ⑥–⑧ 旧翻译器译过的键：预热里按单支重译
        NSString *P = @"5a5a5a5a5a5a5a5a", *Q = @"3c3c3c3c3c3c3c3c";
        fixture([P stringByAppendingString:@"_b"], @"fedcba9876543210"); fixture([Q stringByAppendingString:@"_b"], @"fedcba9876543210");
        salvage(miss, O); salvage(miss, P);   // Q 没有补料
        uint64_t r0[DM_RF_STATS], r1[DM_RF_STATS]; dm_shader_refresh_stats(r0);
        retrans_src = vertex_source; NvShader *so = warm_shader([O stringByAppendingString:@"_b"], 0); dm_shader_refresh_stats(r1);
        NSDictionary *jo = [NSJSONSerialization JSONObjectWithData:[NSData dataWithContentsOfFile:[fallback stringByAppendingPathComponent:[O stringByAppendingString:@"_b.json"]]] options:0 error:nil];
        VERIFY(so && so->fn && [jo[@"xfp"] isEqual:@"0123456789abcdef"] && r1[0] - r0[0] == 1 && r1[1] == r0[1],
               "⑥ O_b 重译出同样源码：载出 %s、json 指纹 %s、计 没变 +%llu / 变了 +%llu（期望 有 / 0123456789abcdef / +1 / +0）",
               so && so->fn ? "有" : "无", [jo[@"xfp"] description].UTF8String, (unsigned long long)(r1[0] - r0[0]), (unsigned long long)(r1[1] - r0[1]));
        retrans_src = [vertex_source stringByAppendingString:@"// translator changed this one\n"]; NvShader *sp = warm_shader([P stringByAppendingString:@"_b"], 0); dm_shader_refresh_stats(r0);
        VERIFY(sp && sp->fn && r0[1] - r1[1] == 1 && r0[0] == r1[0], "⑦ P_b 重译出不同源码：载出 %s、计 变了 +%llu / 没变 +%llu（期望 有 / +1 / +0）",
               sp && sp->fn ? "有" : "无", (unsigned long long)(r0[1] - r1[1]), (unsigned long long)(r0[0] - r1[0]));
        int calls = retrans_calls; NvShader *sq = warm_shader([Q stringByAppendingString:@"_b"], 0); dm_shader_refresh_stats(r1);
        VERIFY(!sq && retrans_calls == calls && r1[2] - r0[2] == 1, "⑧ Q_b 没有补料：载出 %s、翻译器调用 +%d、计 做不了·没有客体输入 +%llu（期望 无 / +0 / +1）",
               sq ? "有" : "无", retrans_calls - calls, (unsigned long long)(r1[2] - r0[2]));

        // ⑨–⑪ 只写层的几何着色器（只有 json）
        NSString *GS = @"6b6b6b6b6b6b6b6b", *GC = @"7c7c7c7c7c7c7c7c", *GB = @"8d8d8d8d8d8d8d8d";
        gs_fixture(GS, @"fedcba9876543210", @"x"); salvage_t(miss, GS, 4);
        gs_comp = @"x"; dm_shader_refresh_stats(r0); int rs = dm_shader_refresh(GS.UTF8String); dm_shader_refresh_stats(r1);
        int reused = dm_shader_reuse(GS.UTF8String);
        VERIFY(rs == 2 && r1[0] - r0[0] == 1 && r1[2] == r0[2] && r1[4] == r0[4] && reused == 1,
               "⑨ 只写层几何 GS 重译、gs_slice 不变：返回 %d、计 没变 +%llu / 没有客体输入 +%llu / 翻译失败 +%llu，之后跨局复用 %d（期望 2 / +1 / +0 / +0 / 1）",
               rs, (unsigned long long)(r1[0] - r0[0]), (unsigned long long)(r1[2] - r0[2]), (unsigned long long)(r1[4] - r0[4]), reused);
        gs_fixture(GC, @"fedcba9876543210", @"x"); salvage_t(miss, GC, 4);
        gs_comp = @"y"; dm_shader_refresh_stats(r0); int rc2 = dm_shader_refresh(GC.UTF8String); dm_shader_refresh_stats(r1);
        VERIFY(rc2 == 3 && r1[1] - r0[1] == 1 && r1[0] == r0[0], "⑩ 只写层几何 GC 重译出不同 gs_slice：返回 %d、计 变了 +%llu / 没变 +%llu（期望 3 / +1 / +0）",
               rc2, (unsigned long long)(r1[1] - r0[1]), (unsigned long long)(r1[0] - r0[0]));
        gs_fixture(GB, @"fedcba9876543210", @"x"); salvage_t(miss, GB, 1);   // 补料是顶点的，json 说几何：不是这支
        calls = retrans_calls; dm_shader_refresh_stats(r0); int rb = dm_shader_refresh(GB.UTF8String); dm_shader_refresh_stats(r1);
        VERIFY(rb == 0 && retrans_calls == calls && r1[3] - r0[3] == 1 && r1[2] == r0[2], "⑪ GB 补料阶段对不上：返回 %d、翻译器调用 +%d、计 补料核不过 +%llu / 没有客体输入 +%llu（期望 0 / +0 / +1 / +0）",
               rb, retrans_calls - calls, (unsigned long long)(r1[3] - r0[3]), (unsigned long long)(r1[2] - r0[2]));
    }

    // ⑬ 解析清单前多核先过一遍兜底目录（warm_fb_prefill）。新开一个兜底目录，里面：当前翻译器译的 40 个键、旧翻译器译的 3 个、内容不是 json 的 1 个、
    //   只有 .metal 没有 .json 的 1 个、json 权限 000 读不到的 1 个（当前翻译器的内容；root 跑时不建这一个）。清单：那 40 + 3 + 1 + 1 个，再加 1 个目录里根本没有的键，共 46 行。
    //   期望（手推）：先过：看了 45 个 json（40 + 3 + 1 + 1），其中当前翻译器的 40 个，g_warm_fb_ok 里正好这 40 个；之后解析：任务 44 个（当前的 40；旧翻译器的 3 和坏 json 的 1
    //   目录里有读得到的 <键>_b.json、按 D-NJC8 留着由预热任务重译，「留着重译」计数 +4；读不到的 1 个、没有的 1 个丢掉），warm_stale 读兜底文件（fb_loadable）只剩 2 次（读不到的 + 没有的）。
    //   关掉（S2A_WARM_FB_PAR=0）：看 0 个、记 0 个，解析照旧逐个读 46 次，任务同样 44 个、「留着重译」同样 +4。
    //   负对照：先过时不判定、全记成当前的 → 记进 45（期望 40）、「留着重译」+0；全记成不是当前的 → 记进 0、「留着重译」+44；warm_stale 不看「见过」→ 读兜底文件 6 次（期望 2）；
    //   「见过」不查读不读得到（列到名字就记）→ 读不到的那 1 个被留下：任务 45（期望 44）
    { NSString *fb0 = fallback, *fb2 = [root stringByAppendingPathComponent:@"fb2"]; [NSFileManager.defaultManager createDirectoryAtPath:fb2 withIntermediateDirectories:YES attributes:nil error:nil];
      fallback = fb2; setenv("DM_MSL_FALLBACK", fb2.fileSystemRepresentation, 1);
      NSMutableString *ml = [NSMutableString string]; NSMutableSet<NSString *> *want = [NSMutableSet set];
      for (int i = 0; i < 40; i++) { NSString *kk = [NSString stringWithFormat:@"d%015x_b", i]; fixture(kk, @"0123456789abcdef"); [ml appendFormat:@"S\t%@\t0\n", kk]; [want addObject:kk]; }
      for (int i = 0; i < 3; i++) { NSString *kk = [NSString stringWithFormat:@"e%015x_b", i]; fixture(kk, @"fedcba9876543210"); [ml appendFormat:@"S\t%@\t0\n", kk]; }
      REQUIRE([@"not json" writeToFile:[fb2 stringByAppendingPathComponent:@"f000000000000000_b.json"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
      REQUIRE([vertex_source writeToFile:[fb2 stringByAppendingPathComponent:@"f000000000000001_b.metal"] atomically:YES encoding:NSUTF8StringEncoding error:nil]);
      int nr = geteuid() != 0;   // 读不到的那一个（root 什么都读得到，不建）
      if (nr) { fixture(@"f000000000000003_b", @"0123456789abcdef"); REQUIRE(!chmod([fb2 stringByAppendingPathComponent:@"f000000000000003_b.json"].fileSystemRepresentation, 0)); [ml appendString:@"S\tf000000000000003_b\t0\n"]; }
      [ml appendString:@"S\tf000000000000000_b\t0\nS\tf000000000000002_b\t0\n"];
      NSString *pm = [root stringByAppendingPathComponent:@"pso_prefill_list.tsv"]; REQUIRE([ml writeToFile:pm atomically:YES encoding:NSUTF8StringEncoding error:nil]);
      for (int par = 1; par >= 0; par--) {
          setenv("S2A_WARM_FB_PAR", par ? "1" : "0", 1);
          os_unfair_lock_lock(&g_warm_fb_lk); g_warm_fb_ok = nil; g_warm_fb_seen = nil; os_unfair_lock_unlock(&g_warm_fb_lk);
          long files = -1, ok = -1; warm_fb_prefill(&files, &ok);
          os_unfair_lock_lock(&g_warm_fb_lk); int same = par ? [g_warm_fb_ok isEqualToSet:want] : g_warm_fb_ok.count == 0; long seen = (long)g_warm_fb_seen.count; os_unfair_lock_unlock(&g_warm_fb_lk);
          uint64_t c0 = atomic_load(&g_warm_fb_calls), rf0 = atomic_load(&g_warm_rf_cand); long ln = 0; NSArray<WarmTask *> *ts = warm_parse(@[pm], &ln);
          long calls = (long)(atomic_load(&g_warm_fb_calls) - c0), rf = (long)(atomic_load(&g_warm_rf_cand) - rf0);
          if (par) VERIFY(files == 44 + nr && ok == 40 && same && seen == 4 && ts.count == 44 && ln == 44 && calls == 1 + nr && rf == 4,
                          "⑬ 先过兜底目录：看了 %ld 个 json、当前翻译器的 %ld 个、集合正好是那 40 个 %d、见过而不是当前的 %ld 个；解析得任务 %lu 个、读兜底文件 %ld 次、留着重译 +%ld（期望 %d / 40 / 1 / 4 / 44 / %d / +4）", files, ok, same, seen, (unsigned long)ts.count, calls, rf, 44 + nr, 1 + nr);
          else VERIFY(files == 0 && ok == 0 && same && seen == 0 && ts.count == 44 && ln == 44 && calls == 45 + nr && rf == 4,
                      "⑬ 关掉（S2A_WARM_FB_PAR=0）：看了 %ld 个、记进 %ld 个、集合为空 %d、见过 %ld 个；解析得任务 %lu 个、读兜底文件 %ld 次、留着重译 +%ld（期望 0 / 0 / 1 / 0 / 44 / %d / +4）", files, ok, same, seen, (unsigned long)ts.count, calls, rf, 45 + nr);
      }
      // ⑬b 「见过」只管 warm_start 自己那一次解析：清掉之后，先过时判成旧翻译器的文件被换成当前翻译器的，再解析要现读到（期望：读兜底文件 +1、不计「留着重译」）。
      //   负对照：warm_fb_seen_drop 不清 → 读 0 次、留着重译 +1
      { os_unfair_lock_lock(&g_warm_fb_lk); g_warm_fb_ok = nil; g_warm_fb_seen = nil; os_unfair_lock_unlock(&g_warm_fb_lk);
        setenv("S2A_WARM_FB_PAR", "1", 1); long files = 0, ok = 0; warm_fb_prefill(&files, &ok); int st0 = warm_fb_state(@"e000000000000000_b"); warm_fb_seen_drop(); int st1 = warm_fb_state(@"e000000000000000_b");
        fixture(@"e000000000000000_b", @"0123456789abcdef");
        NSString *p1 = [root stringByAppendingPathComponent:@"pso_prefill_one.tsv"]; REQUIRE([@"S\te000000000000000_b\t0\n" writeToFile:p1 atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        uint64_t c0 = atomic_load(&g_warm_fb_calls), rf0 = atomic_load(&g_warm_rf_cand); long ln = 0; NSArray<WarmTask *> *ts = warm_parse(@[p1], &ln);
        VERIFY(st0 == 2 && st1 == 0 && ts.count == 1 && atomic_load(&g_warm_fb_calls) - c0 == 1 && atomic_load(&g_warm_rf_cand) - rf0 == 0,
               "⑬b 清掉「见过」后文件换成当前翻译器的：清前状态 %d、清后 %d、任务 %lu 个、读兜底文件 +%llu、留着重译 +%llu（期望 2 / 0 / 1 / +1 / +0）", st0, st1, (unsigned long)ts.count,
               (unsigned long long)(atomic_load(&g_warm_fb_calls) - c0), (unsigned long long)(atomic_load(&g_warm_rf_cand) - rf0)); }
      // ⑬c 先过与另一条线程上的解析同时跑（云端种子那一路）：200 个当前翻译器译的键，名字不带 _b / 几何后缀（没有可退的 <16 位键>_b.json），一旦被当成「见过、不是当前的」就会被丢掉。
      //   期望：40 轮、每轮 3 条线程解析 + 1 条线程先过，每次解析都得 200 个任务。负对照（概率性）：warm_stale 分两次上锁先查 g_warm_fb_ok、再查 g_warm_fb_seen，
      //   或先过时先公布「见过」再记当前的 → 有的解析少于 200 个
      { NSString *fb3 = [root stringByAppendingPathComponent:@"fb3"]; [NSFileManager.defaultManager createDirectoryAtPath:fb3 withIntermediateDirectories:YES attributes:nil error:nil];
        fallback = fb3; setenv("DM_MSL_FALLBACK", fb3.fileSystemRepresentation, 1); NSMutableString *m3 = [NSMutableString string];
        for (int i = 0; i < 200; i++) { NSString *kk = [NSString stringWithFormat:@"a%015x_zz", i]; fixture(kk, @"0123456789abcdef"); [m3 appendFormat:@"S\t%@\t0\n", kk]; }
        NSString *p3 = [root stringByAppendingPathComponent:@"pso_prefill_race.tsv"]; REQUIRE([m3 writeToFile:p3 atomically:YES encoding:NSUTF8StringEncoding error:nil]);
        __block _Atomic int bad = 0;
        for (int r = 0; r < 40; r++) {
            os_unfair_lock_lock(&g_warm_fb_lk); g_warm_fb_ok = nil; g_warm_fb_seen = nil; os_unfair_lock_unlock(&g_warm_fb_lk);
            __block _Atomic int ready = 0; dispatch_group_t g = dispatch_group_create();
            for (int th = 0; th < 4; th++) dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{ @autoreleasepool {
                atomic_fetch_add(&ready, 1); while (atomic_load(&ready) < 4) ;
                if (th == 0) { long f = 0, o = 0; warm_fb_prefill(&f, &o); if (f != 200 || o != 200) atomic_fetch_add(&bad, 1); }
                else { long ln = 0; NSArray<WarmTask *> *ts = warm_parse(@[p3], &ln); if (ts.count != 200) atomic_fetch_add(&bad, 1); } } });
            dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        }
        VERIFY(atomic_load(&bad) == 0, "⑬c 先过与 3 条线程的解析同时跑 40 轮：结果不对的 %d 次（期望 0）", atomic_load(&bad)); }
      warm_fb_seen_drop(); if (nr) chmod([fb2 stringByAppendingPathComponent:@"f000000000000003_b.json"].fileSystemRepresentation, 0644);
      unsetenv("S2A_WARM_FB_PAR"); fallback = fb0; setenv("DM_MSL_FALLBACK", fb0.fileSystemRepresentation, 1);
      NSString *src = [NSString stringWithContentsOfFile:@NVN_WARM_FB_SOURCE encoding:NSUTF8StringEncoding error:nil];
      NSRange a = [src rangeOfString:@"warm_fb_prefill(&pf_files, &pf_ok);"], b = [src rangeOfString:@"NSArray<WarmTask *> *tasks = warm_parse(paths, &lines); warm_fb_seen_drop();"];
      VERIFY(a.location != NSNotFound && b.location != NSNotFound && a.location < b.location, "⑬ 接线：warm_start 里先过兜底目录排在解析清单之前，解析完清掉「见过」"); }

    [NSFileManager.defaultManager removeItemAtPath:root error:nil];
    printf("%s t_nvn_warm_fb：%u 项，%u 项失败（本机现编过的着色器进预热与预取，旧翻译器译过的按单支重译，不当别的游戏版本丢掉）\n", fails ? "✗" : "✓", checks, fails);
    return fails != 0;
} }
