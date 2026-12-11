// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 S2Arm contributors
// 即时存档写游戏内存文件（mem2.bin）的写盘队列（纯 C、头文件即实现；runtime/src/snapshot.c dump_mem 用，runtime/tests/t_snap_wq.c 测）。
//   iPad Pro 11 M4（8 GB）三局 14 次存档：游戏停住 4.2～11.4 秒，其中写游戏内存文件 0.42～5.81 秒、换上新快照 0.25～1.07 秒，这两段不需要游戏停着。
//   原先压一批（64 段）、写一批，写完才压下一批，全部写完才放开游戏。数据压好以后已经在我们自己的缓冲里，写盘不再读游戏内存——
//   改成压缩线程把压好的段交给一条写盘线程按序写：压缩不等写盘；游戏内存全部读完、压好那一刻就可以放开游戏（snapshot.c snap_read_done），剩下的在后台写完。
//   队列里等着写的字节有上限（cap）：超过了压缩那边等（snap_wq_wait_below），盘慢时不会把整份压缩结果都堆在内存里。
//   写出的字节和逐段直接 snap_dw_put 的完全相同（记录头 3 × 8 字节 + 数据，按交来的顺序；单测逐字节比）。
//   写盘线程起不来：put 当场同步写。写失败 / 作废（cancel）/ 存档被放弃（stop 非零）后队列里剩的只放不写，put、wait 都回 -1。
#ifndef S2A_SNAP_WQ_H
#define S2A_SNAP_WQ_H
#include "snap_dw.h"
#include <pthread.h>
#include <time.h>
typedef struct snap_wq_item { struct snap_wq_item *next; uint64_t hdr[3]; uint8_t *data; size_t n; } snap_wq_item;
typedef struct {
    snap_dw *dw; pthread_t th; int started, closed, err;
    pthread_mutex_t mu; pthread_cond_t cv_put, cv_get;
    snap_wq_item *head, *tail;
    size_t queued, cap, peak, pending;   // queued：交来了还没写完的数据字节（含正在写的那一段）；peak：它的峰值；pending：还没写完的段数（数据长 0 的段只有记录头，queued 看不出）
    uint64_t put_bytes, done_bytes;      // 累计交来 / 写完（或丢掉）的数据字节
    _Atomic int *stop;                   // 存档被放弃的标志（可空）
    void (*delay)(size_t n);             // 单测用：每段写之前调（模拟盘慢）
    uint64_t free_ns, free_max, idle_ns; // 诊断：写盘线程放缓冲合计 / 最长一次、空等来货合计（纳秒）
} snap_wq;
static inline void *snap_wq_main(void *arg) {
    snap_wq *q = arg; pthread_setname_np("s2a-存档写盘");
    pthread_mutex_lock(&q->mu);
    for (;;) {
        if (!q->head && !q->closed) { uint64_t i0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); while (!q->head && !q->closed) pthread_cond_wait(&q->cv_get, &q->mu); q->idle_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - i0; }
        snap_wq_item *it = q->head; if (!it) break;   // 收尾了、队列也空了
        q->head = it->next; if (!q->head) q->tail = NULL;
        if (q->stop && atomic_load(q->stop)) q->err = 1;
        int drop = q->err;
        pthread_mutex_unlock(&q->mu);
        int e = 0;
        if (!drop) { if (q->delay) q->delay(it->n); e = snap_dw_put(q->dw, it->hdr, sizeof it->hdr) || snap_dw_put(q->dw, it->data, it->n); }
        size_t n = it->n; { uint64_t f0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW); free(it->data); free(it); uint64_t d = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - f0; q->free_ns += d; if (d > q->free_max) q->free_max = d; }
        pthread_mutex_lock(&q->mu);
        if (e) q->err = 1;
        q->queued -= n; q->done_bytes += n; q->pending--;
        pthread_cond_broadcast(&q->cv_put);
    }
    pthread_mutex_unlock(&q->mu); return NULL;
}
static int snap_wq_test_no_thread;   // 单测用：置 1 后 start 不起写盘线程（走「起不来」那条当场写的路）
// 开始：dw 已 snap_dw_begin；之后到 snap_wq_finish 返回前，dw 只归写盘线程用。cap 只是记下来给调用方用（每批压缩前 snap_wq_wait_below(q, q->cap, …)）
static inline void snap_wq_start(snap_wq *q, snap_dw *dw, size_t cap, _Atomic int *stop) {
    memset(q, 0, sizeof *q); q->dw = dw; q->cap = cap; q->stop = stop;
    pthread_mutex_init(&q->mu, NULL); pthread_cond_init(&q->cv_put, NULL); pthread_cond_init(&q->cv_get, NULL);
    q->started = !snap_wq_test_no_thread && !pthread_create(&q->th, NULL, snap_wq_main, q);
}
// 交一段：记录头（地址、原长、存的长度）+ data 的 cl 字节。data 归队列（写完 / 丢掉后 free），调用方不能再碰。0 成、-1 败（败了 data 也已放）
static inline int snap_wq_put(snap_wq *q, uint64_t a, uint64_t n, uint64_t cl, uint8_t *data) {
    if (!q->started) {   // 写盘线程没起来：当场写
        int e = q->err || (q->stop && atomic_load(q->stop));
        if (!e) e = snap_dw_put(q->dw, &a, 8) || snap_dw_put(q->dw, &n, 8) || snap_dw_put(q->dw, &cl, 8) || snap_dw_put(q->dw, data, (size_t)cl);
        free(data); if (e) q->err = 1; q->put_bytes += cl; q->done_bytes += cl; return e ? -1 : 0;
    }
    snap_wq_item *it = malloc(sizeof *it);
    pthread_mutex_lock(&q->mu);
    if (!it || q->err) { q->err = 1; pthread_mutex_unlock(&q->mu); free(it); free(data); return -1; }
    it->next = NULL; it->hdr[0] = a; it->hdr[1] = n; it->hdr[2] = cl; it->data = data; it->n = (size_t)cl;
    if (q->tail) q->tail->next = it; else q->head = it;
    q->tail = it; q->queued += it->n; q->pending++; q->put_bytes += it->n; if (q->queued > q->peak) q->peak = q->queued;
    pthread_cond_signal(&q->cv_get); pthread_mutex_unlock(&q->mu);
    return 0;
}
// 等到队列里等着写的不超过 level 字节（level = 0：全部写完，含只有记录头的空段）。进来时存档已被放弃也回 -1。
//   等的时候写盘每前进一段调一次 tick（存档看门狗报进度；写盘卡住就不报，看门狗照常判卡住）。0 成、-1 = 写失败 / 已作废 / 存档被放弃
static inline int snap_wq_wait_below(snap_wq *q, size_t level, void (*tick)(void)) {
    if (!q->started) return q->err ? -1 : 0;
    pthread_mutex_lock(&q->mu);
    uint64_t seen = q->done_bytes; size_t seen_n = q->pending;
    if (q->stop && atomic_load(q->stop)) q->err = 1;
    while ((q->queued > level || (!level && q->pending)) && !q->err) {
        if (q->stop && atomic_load(q->stop)) { q->err = 1; break; }
        struct timespec ts = {0, 50 * 1000000}; pthread_cond_timedwait_relative_np(&q->cv_put, &q->mu, &ts);   // 定时醒：放弃标志没有人来叫
        if (q->done_bytes != seen || q->pending != seen_n) { seen = q->done_bytes; seen_n = q->pending; if (tick) { pthread_mutex_unlock(&q->mu); tick(); pthread_mutex_lock(&q->mu); } }
    }
    int e = q->err; pthread_mutex_unlock(&q->mu);
    return e ? -1 : 0;
}
static inline size_t snap_wq_queued(snap_wq *q) { if (!q->started) return 0; pthread_mutex_lock(&q->mu); size_t n = q->queued; pthread_mutex_unlock(&q->mu); return n; }
// 作废：队列里剩的只放不写
static inline void snap_wq_cancel(snap_wq *q) { if (!q->started) { q->err = 1; return; } pthread_mutex_lock(&q->mu); q->err = 1; pthread_cond_broadcast(&q->cv_put); pthread_mutex_unlock(&q->mu); }
// 收尾：不再收新的，等写盘线程把队列走完（写完或丢完）再返回；之后 dw 还给调用方（接着写结束标记、snap_dw_end）。0 成、-1 = 写失败过 / 作废过
static inline int snap_wq_finish(snap_wq *q) {
    if (q->started) {
        pthread_mutex_lock(&q->mu); q->closed = 1; pthread_cond_signal(&q->cv_get); pthread_mutex_unlock(&q->mu);
        pthread_join(q->th, NULL); q->started = 0;
    }
    pthread_mutex_destroy(&q->mu); pthread_cond_destroy(&q->cv_put); pthread_cond_destroy(&q->cv_get);
    return q->err ? -1 : 0;
}
// 盘快满时不提前放开（snapshot.c dump_mem 读完那一刻判）：iPad Pro 11 M4 存档所在盘物理空闲只剩 2457 MB（这一局启动时 statfs；系统「可用空间」口径还有 34 GB，差的是要现腾的）时打 Hades，
//   每次存档写约 1.2 GB：隔 7～8 秒连存的第二次，放开后剩下的 387 / 542 MB 写了 19.5 / 12.7 秒（约 20～40 MB/s，平时不到 1 秒），这段时间画面最长 7.8 秒不出帧、游戏逻辑照跑，
//   人物在画面冻住时被打死。同机腾出空间后连存 5 次后台 0.43～2.44 秒。读完那一刻查存档所在盘的物理空闲：写完剩下的以后还剩不到 2 GB 就不放开（游戏停到写完），够就照常放开；
//   查不到按够算。env = S2A_SNAP_THAW_LATE：=0 一律读完就放开（不看空间，对照用）；=1 一律写完才放开在 snapshot.c snap_take_ 判（不设钩子）
#define SNAP_THAW_SPACE_MARGIN (2ull << 30)
static inline int snap_thaw_space_ok(const char *env, int known, uint64_t free_bytes, uint64_t left) { if (env && *env == '0') return 1; return !known || free_bytes >= left + SNAP_THAW_SPACE_MARGIN; }
#endif
