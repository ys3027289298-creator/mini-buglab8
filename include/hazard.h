#ifndef HAZARD_H
#define HAZARD_H
#include <stddef.h>
#include <stdint.h>

/* 危险指针：读共享对象之前先把指针发布到自己的槽里，回收方扫描所有槽，
 * 任何槽里还挂着的对象一律不许回收。
 *
 * 事故根因：旧版 hz_set 只返回成功/失败，不返回槽号，调用方清槽只能猜，
 * 清掉了别人的槽（别人保护的对象被提前回收 -> UAF），自己槽里的指针又
 * 永远挂着（自己保护过的对象永远回收不了）。新版发布与清槽必须通过同一个
 * 槽号成对出现，清槽只认属主，错清直接拒绝并计入 foreign_clear。 */

/* 槽数：编译期可配，验收要求 8..1024 每一档都正确。 */
#ifndef HZ
#define HZ 8
#endif
/* 最多支持的线程数；每个线程拥有 HZ 个槽。 */
#ifndef HZ_MAX_THREADS
#define HZ_MAX_THREADS 64
#endif
/* 每个线程退休链表积累到多少个节点触发一次扫描。 */
#ifndef HZ_SCAN_THRESHOLD
#define HZ_SCAN_THRESHOLD HZ
#endif

typedef struct hz_node hz_node_t;
struct hz_node {
    hz_node_t *next;
};

typedef struct hz_thread hz_thread_t;

typedef struct {
    /* 槽位扁平存放：线程 t 的第 i 个槽是 slots[t*HZ + i]。
     * 0 表示空；非零就是某个线程正在保护的对象。 */
    _Atomic(uintptr_t) *slots;
    hz_thread_t       *threads[HZ_MAX_THREADS];
    /* 原子量：注册在锁内 release 写，稳态的扫描/清槽 acquire 读，
     * 建立“注册 happens-before 后续访问”，消除线程表的数据竞争。 */
    _Atomic(int)       nthreads;
    /* 属主表：slot_owner[s] = 拥有槽 s 的线程 id，清槽时校验。 */
    int               *slot_owner;
    /* 每轮扫描结束回调一次（可为 NULL），ctx 透传：用于落回收表。
     * scanned=本轮扫描的退休节点数，reclaimed=实际回收数，busy=仍被保护留下数。 */
    void             (*on_round)(int thread_id, size_t scanned, int reclaimed, size_t busy, void *ctx);
    void              *on_round_ctx;
    /* 每次真正回收一个对象回调一次（可为 NULL）。 */
    void             (*on_reclaim)(void *obj, void *ctx);
    void              *on_reclaim_ctx;
    /* 统计：回收总数、错清拒绝次数（正常运行必须恒为 0）。 */
    _Atomic(uint64_t)  reclaimed;
    _Atomic(uint64_t)  foreign_clear;
    _Atomic(uint64_t)  scan_rounds;
} hz_t;

void hz_init(hz_t *h);
void hz_destroy(hz_t *h);
void hz_set_reclaim_cb(hz_t *h, void (*cb)(void *, void *), void *ctx);
void hz_set_round_cb(hz_t *h,
                     void (*cb)(int thread_id, size_t scanned, int reclaimed,
                                size_t busy, void *ctx),
                     void *ctx);

/* 线程首次使用前注册，返回线程句柄（每个线程各自持有，不可跨线程用）。 */
hz_thread_t *hz_register(hz_t *h);

/* 从本线程的空闲槽里取一个，原子发布 p，返回槽号（>=0）。
 * 槽耗尽（同线程嵌套发布超过 HZ 个）返回 -1。
 * 这是“发布”动作本身：成功后任何回收方都必须把 p 视为在用。 */
int  hz_set(hz_thread_t *t, void *p);

/* 在“已被本线程 hz_set 占用、尚未 clear”的槽上换发一个新指针（release）。
 * 不分配也不释放槽，配对关系不变（仍是当初 hz_set 拿到的那个槽号）。
 * 契约：slot 必须是本线程当前占用中的槽；对空闲槽或别人的槽调用会被
 * 忽略。常规读路径用 hz_set/hz_clear 即可，本接口用于原地换指针。 */
void hz_publish(hz_thread_t *t, int slot, void *p);

/* 清槽：必须由属主线程清自己发布时拿到的那个槽。先原子置空再把槽还给
 * 本线程空闲链。清别人的槽一律拒绝并累加 foreign_clear，返回 0。 */
int  hz_clear(hz_thread_t *t, int slot);

/* 退休：对象从共享结构摘除后调用，挂到本线程退休链表；积累到阈值自动
 * 扫描，任何槽里都查不到的节点当场回收。返回本轮扫描回收的个数。 */
int  hz_retire(hz_thread_t *t, hz_node_t *node);

/* 立刻扫描并回收本线程退休链表中所有无人保护的节点（测试收尾用）。 */
int  hz_drain(hz_thread_t *t);

/* 全局扫描视角：p 是否正被任意线程的任意槽保护（acquire 读）。 */
int  hz_busy(const hz_t *h, const void *p);

/* 调试/验收辅助。 */
uint64_t hz_reclaimed(const hz_t *h);
uint64_t hz_foreign_clears(const hz_t *h);
uint64_t hz_scan_rounds(const hz_t *h);
/* 本线程退休链上还挂着（未回收）的节点数。 */
size_t   hz_pending(hz_thread_t *t);
/* 配对自检：本线程发布计数必须等于清槽计数，返回差值（0 即完全成对）。 */
long     hz_pair_gap(hz_thread_t *t);

#endif
