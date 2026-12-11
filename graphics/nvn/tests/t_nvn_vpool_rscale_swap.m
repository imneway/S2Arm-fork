// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 内部分辨率（S2A_RES_SCALE ≠ 1）换掉虚拟（稀疏）池上一份「GPU 写过」的共享存储后，经页表读的那张描述还要读到画的内容（#2382 记录跟着换存储走）。
//   公开 NVN 接口 → 宿主 → 真实 Metal 读回；期望按 NVN 语义手写：同池同偏移同格式的两张描述指同一段内存，GPU 往里画了什么，之后读到的就是什么（不论宿主把存储换成多大）。
//   搭法：虚拟池（GPU 专用 + 可压缩：无用途位的渲染目标也能跟着缩放）块 0 ← 物理块 3（每字节 0x35）；写读同一张无用途位 RGBA8 描述 vt，
//   同遍另带一张 COMPRESSIBLE 的物理池目标 lead（带头放大：vt 只因池属性可缩，跟着同遍带标志的附件缩放，rs_rts）。
//   ① 只有 vt 一张目标（同遍没有带头的附件，按原尺寸画）整张清成 191 → 读 vt = 191（这时 GPU 写记录记在原尺寸那张上）
//   ② [vt, lead]：vt 跟着 lead 放大（换存储），这一遍只清 lead、vt 不画 → 读 vt 仍 = 191（换存储时内容已拷过去；之后没有 GPU 写替记录「补上」新对象）
//   ③ 再 [vt, lead]，只清 vt 左半成 64 → 读 vt 左半 64、右半 191（先前画的不能丢）
//   ④ 不画 vt：画另一个虚拟池上的无用途位描述 other（开一条新的 GPU 写记录）与 lead → 读 vt 不变
//   ⑤ 再 [vt, lead]，只清左 1/4 成 99 → 读 vt 三段 99 / 64 / 191
//   ⑥ 反例：虚拟块 0 改映射到物理块 7 → 读 vt = 物理块 7 的字节（页换了，以页为准；这条修前修后都该绿）
// 旧代码：vt 第一次解析成经页表读的打包贴图，GPU 写把它的贴图交给共享表并记「GPU 写过」（g_vpw，记的是那张贴图对象），
//   开遍前内部分辨率把共享表里那张换成放大的新存储（tex_swap_storage），记录还指着旧对象 → 下一次解析判「不是共享表里那张写的」、又按页读（页里没有画的），
//   画的内容丢掉。游戏里（010015100B514000 的场景颜色缓冲，iPad 匹配屏幕 1.26 倍）每遍循环一次：读档后场景整片黑、界面照画
// 跑法：t_nvn_vpool_rscale_swap（缺省 S2A_RES_SCALE=1.5；单测自己设）
#include "nvn_protos.h"
#include "nvn_obj.h"
#import <Foundation/Foundation.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>

extern void *h_nvnBootstrapLoader(const char *name);
extern int mtl_last_commit_error(void);
int s2a_direct_fault(void *addr, int is_write, void *uctx);
static NVNdevice device;
static NVNqueue queue;
static NVNmemoryPool cmd_pool, phys, plain;
static NVNcommandBuffer commands;
static void *cmd_storage, *phys_storage, *plain_storage;
static unsigned cases, checks, fails;
static const char *phase = "初始化";
enum { BLOCK = 0x40000, PHYS_SIZE = 16 * BLOCK, CMD_SIZE = 8 << 20, COMMAND_SIZE = 1 << 20, READ_OFFSET = 2 << 20, W = 256, H = 128 };
#define REQUIRE(x) do { checks++; if (!(x)) { fprintf(stderr,"FAIL [%s] %s:%d: %s\n",phase,__FILE__,__LINE__,#x); exit(1); } } while (0)
#define CHECK(x, ...) do { checks++; if (!(x)) { fails++; printf("FAIL [%s] %s：",phase,#x); printf(__VA_ARGS__); putchar('\n'); } else { printf("PASS [%s] ",phase); printf(__VA_ARGS__); putchar('\n'); } } while (0)
static void *load(const char *name) { void *entry = h_nvnBootstrapLoader(name); REQUIRE(entry != NULL); return entry; }
#define API(name) ((NVNT_##name)load(#name))
typedef struct { NVNmemoryPool *phys; int64_t poff, voff; uint64_t size; int32_t storage_class, _pad; } map_req;   // NVNmappingRequest，0x28 字节
static uint8_t block_byte(int b) { return (uint8_t)(0x10 * b + 5); }   // 物理块 b 的每个字节
static void pool_init(NVNmemoryPool *p, void *storage, uint64_t size, int flags) {
    NVNmemoryPoolBuilder pb; API(nvnMemoryPoolBuilderSetDefaults)(&pb); API(nvnMemoryPoolBuilderSetDevice)(&pb,&device);
    API(nvnMemoryPoolBuilderSetStorage)(&pb,storage,size); API(nvnMemoryPoolBuilderSetFlags)(&pb,flags);
    REQUIRE(API(nvnMemoryPoolInitialize)(p,&pb));
}
static void on_sig(int s, siginfo_t *si, void *uc) { if (s2a_direct_fault(si->si_addr, 1, uc)) return; signal(s, SIG_DFL); }
static void setup(void) {
    struct sigaction sa = {0}; sa.sa_sigaction = on_sig; sa.sa_flags = SA_SIGINFO; sigaction(SIGBUS, &sa, NULL); sigaction(SIGSEGV, &sa, NULL);
    NVNdeviceBuilder db; API(nvnDeviceBuilderSetDefaults)(&db); REQUIRE(API(nvnDeviceInitialize)(&device,&db));
    NVNqueueBuilder qb; API(nvnQueueBuilderSetDefaults)(&qb); API(nvnQueueBuilderSetDevice)(&qb,&device); REQUIRE(API(nvnQueueInitialize)(&queue,&qb));
    REQUIRE(posix_memalign(&cmd_storage,65536,CMD_SIZE)==0); memset(cmd_storage,0,CMD_SIZE);
    pool_init(&cmd_pool,cmd_storage,CMD_SIZE,NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED|NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(posix_memalign(&phys_storage,65536,PHYS_SIZE)==0);
    for (int b=0; b<PHYS_SIZE/BLOCK; b++) memset((uint8_t *)phys_storage+(size_t)b*BLOCK,block_byte(b),BLOCK);
    pool_init(&phys,phys_storage,PHYS_SIZE,NVN_MEMORY_POOL_FLAGS_PHYSICAL|NVN_MEMORY_POOL_FLAGS_CPU_UNCACHED|NVN_MEMORY_POOL_FLAGS_GPU_CACHED);
    REQUIRE(posix_memalign(&plain_storage,65536,PHYS_SIZE)==0); memset(plain_storage,0,PHYS_SIZE);
    pool_init(&plain,plain_storage,PHYS_SIZE,NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS|NVN_MEMORY_POOL_FLAGS_GPU_CACHED|NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE);
    REQUIRE(API(nvnCommandBufferInitialize)(&commands,&device));
    static uint8_t control[16384]; API(nvnCommandBufferAddControlMemory)(&commands,control,sizeof control);
}
static void begin(void) { API(nvnCommandBufferAddCommandMemory)(&commands,&cmd_pool,0,COMMAND_SIZE); API(nvnCommandBufferBeginRecording)(&commands); }
static void submit(void) {
    NVNcommandHandle handle=API(nvnCommandBufferEndRecording)(&commands); REQUIRE(handle!=0);
    API(nvnQueueSubmitCommands)(&queue,1,&handle); API(nvnQueueFinish)(&queue); REQUIRE(mtl_last_commit_error()==0);
}
static void tex_init(NVNtexture *t, NVNmemoryPool *p, int64_t off, int flags) {   // RGBA8 256x128：二维、非方形、2:1（不是 16:9）、一级，放大 1.5 倍可缩
    NVNtextureBuilder b; API(nvnTextureBuilderSetDefaults)(&b); API(nvnTextureBuilderSetDevice)(&b,&device); API(nvnTextureBuilderSetTarget)(&b,NVN_TEXTURE_TARGET_2D);
    API(nvnTextureBuilderSetSize2D)(&b,W,H); API(nvnTextureBuilderSetLevels)(&b,1); API(nvnTextureBuilderSetFormat)(&b,NVN_FORMAT_RGBA8); API(nvnTextureBuilderSetFlags)(&b,flags);
    REQUIRE(API(nvnTextureBuilderGetStorageSize)(&b)<=BLOCK);
    API(nvnTextureBuilderSetStorage)(&b,p,(ptrdiff_t)off); REQUIRE(API(nvnTextureInitialize)(t,&b));
}
// GPU 写：目标表 ts（n 张），把第 k 张左边 w 列（游戏坐标）清成 v（RGBA 四个通道都是 v）；w = W 是整张
static void clear_in(const NVNtexture **ts, int n, int k, uint8_t v, int w) {
    begin(); API(nvnCommandBufferSetRenderTargets)(&commands,n,ts,NULL,NULL,NULL);
    API(nvnCommandBufferSetScissor)(&commands,0,0,w,H); float c[4] = {v / 255.0f, v / 255.0f, v / 255.0f, v / 255.0f}; API(nvnCommandBufferClearColor)(&commands,k,c,15); submit();
}
// GPU 把整张（游戏尺寸）拷到命令池 READ_OFFSET，按列分三段核：[0, b1) 四个通道都是 v1、[b1, b2) 是 v2、[b2, W) 是 v3。
//   放大的存储按线性缩回游戏尺寸读，交界两侧各一列混色，不计
static void expect3(NVNtexture *t, int b1, uint8_t v1, int b2, uint8_t v2, uint8_t v3, const char *what) {
    uint8_t *p=(uint8_t *)cmd_storage+READ_OFFSET; memset(p,0xA5,W*H*4);
    NVNcopyRegion whole={0,0,0,W,H,1}; NVNbufferAddress dst=API(nvnMemoryPoolGetBufferAddress)(&cmd_pool)+READ_OFFSET;
    begin(); API(nvnCommandBufferCopyTextureToBuffer)(&commands,t,NULL,&whole,dst,0); submit();
    int good=0, all=0, bx=-1, bv=-1;
    for (int y=0; y<H; y++) for (int x=0; x<W; x++) {
        if ((b1>0 && b1<W && (x==b1-1 || x==b1)) || (b2>0 && b2<W && (x==b2-1 || x==b2))) continue;
        const uint8_t *q=p+4*(y*W+x); uint8_t want = x<b1 ? v1 : x<b2 ? v2 : v3; int ok = q[0]==want && q[1]==want && q[2]==want && q[3]==want;
        all++; good+=ok; if (!ok && bx<0) { bx=x; bv=q[0]; } }
    CHECK(good==all,"%s：列 [0,%d) = %u、[%d,%d) = %u、[%d,%d) = %u，对的纹素 %d / %d（第一个不对在第 %d 列，读到 %d）",what,b1,v1,b1,b2,v2,b2,W,v3,good,all,bx,bv);
}
static void expect(NVNtexture *t, uint8_t want, const char *what) { expect3(t,W,want,W,want,want,what); }
static void run(void) {
    NVNmemoryPool v; memset(&v,0,sizeof v);
    pool_init(&v,NULL,4*BLOCK,NVN_MEMORY_POOL_FLAGS_VIRTUAL|NVN_MEMORY_POOL_FLAGS_GPU_CACHED|NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS|NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE);
    map_req r={&phys,3*BLOCK,0,BLOCK,0,0}; REQUIRE(API(nvnMemoryPoolMapVirtual)(&v,1,(const NVNmappingRequest *)&r));
    NVNmemoryPool v2; memset(&v2,0,sizeof v2);   // 另一个虚拟池上的无用途位描述：③ 画它，开一条新的「GPU 写过」记录（g_vpw_fresh 动：同一提交里已解析的结果作废、重新判）
    pool_init(&v2,NULL,4*BLOCK,NVN_MEMORY_POOL_FLAGS_VIRTUAL|NVN_MEMORY_POOL_FLAGS_GPU_CACHED|NVN_MEMORY_POOL_FLAGS_CPU_NO_ACCESS|NVN_MEMORY_POOL_FLAGS_COMPRESSIBLE);
    map_req r5={&phys,5*BLOCK,0,BLOCK,0,0}; REQUIRE(API(nvnMemoryPoolMapVirtual)(&v2,1,(const NVNmappingRequest *)&r5));
    NVNtexture vt, lead, other; tex_init(&vt,&v,0,0); tex_init(&lead,&plain,0,NVN_TEXTURE_FLAGS_COMPRESSIBLE); tex_init(&other,&v2,0,0);
    const NVNtexture *both[2] = {&vt, &lead}, *self[1] = {&vt}, *only[2] = {&other, &lead};
    phase="① 只有 vt 一张目标（同遍没有带头的附件，按原尺寸画）整张清成 191";
    clear_in(self,1,0,191,W); expect(&vt,191,"读 vt"); cases++;
    phase="② [vt, lead]：vt 跟着 lead 放大（换存储），这一遍只清 lead、不画 vt";
    clear_in(both,2,1,30,W); expect(&vt,191,"读 vt 仍是先前画的 191"); expect(&lead,30,"读 lead"); cases++;
    phase="③ 再 [vt, lead]，只清 vt 左半成 64";
    clear_in(both,2,0,64,W/2); expect3(&vt,W/2,64,W,191,191,"读 vt：左半新画的、右半先前画的"); cases++;
    phase="④ 不画 vt：画另一个虚拟池上的 other 与 lead";
    clear_in(only,2,0,30,W); expect3(&vt,W/2,64,W,191,191,"读 vt 不变"); expect(&other,30,"读 other"); cases++;
    phase="⑤ 再 [vt, lead]，只清 vt 左 1/4 成 99";
    clear_in(both,2,0,99,W/4); expect3(&vt,W/4,99,W/2,64,191,"读 vt：三段都是各自最后画的"); cases++;
    phase="⑥ 反例：改映射到物理块 7";
    map_req r7={&phys,7*BLOCK,0,BLOCK,0,0}; REQUIRE(API(nvnMemoryPoolMapVirtual)(&v,1,(const NVNmappingRequest *)&r7));
    expect(&vt,block_byte(7),"改映射后读 vt = 物理块 7 的字节"); cases++;
    API(nvnTextureFinalize)(&other); API(nvnTextureFinalize)(&lead); API(nvnTextureFinalize)(&vt); API(nvnMemoryPoolFinalize)(&v2); API(nvnMemoryPoolFinalize)(&v);
}
int main(void) { @autoreleasepool {
    if (!getenv("S2A_RES_SCALE")) setenv("S2A_RES_SCALE","1.5",1);
    setup();
    run();
    printf("t_nvn_vpool_rscale_swap（S2A_RES_SCALE=%s）：%u 例 %u 项，失败 %u\n",getenv("S2A_RES_SCALE"),cases,checks,fails);
    return fails ? 1 : 0;
} }
