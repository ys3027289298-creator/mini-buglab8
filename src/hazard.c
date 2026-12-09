#include "hazard.h"
#include <stdlib.h>
#include <stdatomic.h>

/* 每个线程自己的状态：空闲槽栈 + 退休链表 + 发布/清槽配对计数。
 * 槽只在本线程内分配和归还，所以空闲槽栈与退休链表都不需要锁；
 * 跨线程共享的只有 hz_t 里的 slots 数组，一律走原子访问。 */
struct hz_thread {
    hz_t             *h;
    int               id;
    int               free_stack[HZ]; /* 本线程当前空闲的槽号 */
    int               nfree;
    hz_node_t        *retired;        /* 本线程退休链表 */
    size_t            nretired;
    uint64_t          n_publish;      /* 发布次数：线程本地数据，普通计数即可 */
    uint64_t          n_clear;        /* 清槽成功次数，线程本地 */
};

void hz_init(hz_t *h) {
    h->slots = calloc((size_t)HZ_MAX_THREADS * HZ, sizeof(*h->slots));
    h->slot_owner = malloc((size_t)HZ_MAX_THREADS * HZ * sizeof(int));
    atomic_init(&h->nthreads, 0);
    h->on_round = NULL;
    h->on_round_ctx = NULL;
    h->on_reclaim = NULL;
    h->on_reclaim_ctx = NULL;
    atomic_init(&h->reclaimed, 0);
    atomic_init(&h->foreign_clear, 0);
    atomic_init(&h->scan_rounds, 0);
    for (int i = 0; i < HZ_MAX_THREADS; i++) h->threads[i] = NULL;
}

void hz_destroy(hz_t *h) {
    /* 正常流程里退休节点应已被各线程 drain 干净；这里兜底释放，
     * 保证“没有人用之后必须能被回收”，库自身不泄漏。 */
    int nt = atomic_load_explicit(&h->nthreads, memory_order_acquire);
    for (int i = 0; i < nt; i++) {
        hz_thread_t *t = h->threads[i];
        if (!t) continue;
        hz_node_t *n = t->retired;
        while (n) { hz_node_t *nx = n->next; free(n); n = nx; }
        free(t);
    }
    free(h->slots);
    free(h->slot_owner);
}

void hz_set_reclaim_cb(hz_t *h, void (*cb)(void *, void *), void *ctx) {
    h->on_reclaim = cb;
    h->on_reclaim_ctx = ctx;
}

void hz_set_round_cb(hz_t *h,
                     void (*cb)(int, size_t, int, size_t, void *), void *ctx) {
    h->on_round = cb;
    h->on_round_ctx = ctx;
}

hz_thread_t *hz_register(hz_t *h) {
    static atomic_flag lock = ATOMIC_FLAG_INIT;
    while (atomic_flag_test_and_set_explicit(&lock, memory_order_acquire)) { }
    int id = atomic_load_explicit(&h->nthreads, memory_order_acquire);
    if (id >= HZ_MAX_THREADS) {
        atomic_flag_clear_explicit(&lock, memory_order_release);
        return NULL;
    }
    hz_thread_t *t = calloc(1, sizeof(*t));
    t->h = h;
    t->id = id;
    int base = id * HZ;
    for (int i = 0; i < HZ; i++) {
        h->slot_owner[base + i] = id;
        t->free_stack[i] = base + HZ - 1 - i; /* 弹出时从 base 开始用 */
    }
    t->nfree = HZ;
    t->retired = NULL;
    t->nretired = 0;
    t->n_publish = 0;
    t->n_clear = 0;
    h->threads[id] = t;
    atomic_store_explicit(&h->nthreads, id + 1, memory_order_release);
    atomic_flag_clear_explicit(&lock, memory_order_release);
    return t;
}

static int slot_owned_by(hz_thread_t *t, int slot) {
    int nt = atomic_load_explicit(&t->h->nthreads, memory_order_acquire);
    if (slot < 0 || slot >= nt * HZ) return 0;
    return t->h->slot_owner[slot] == t->id;
}

int hz_set(hz_thread_t *t, void *p) {
    if (p == NULL || t->nfree == 0) return -1;
    int slot = t->free_stack[--t->nfree];
    /* release：任何 acquire 读到这个槽的回收方都能看到本线程此前的动作，
     * 且回收方在该槽清零前绝不允许回收 p。 */
    atomic_store_explicit(&t->h->slots[slot], (uintptr_t)p, memory_order_release);
    t->n_publish++;
    return slot; /* 槽号交还给调用方，清槽必须拿这个号清同一个槽 */
}

void hz_publish(hz_thread_t *t, int slot, void *p) {
    /* 契约：只能在本线程“已占用”的槽上原地换发。空闲槽（值为 0）会污染
     * 空闲栈、别人的槽不属本线程，两种情况都直接忽略。 */
    if (!slot_owned_by(t, slot) || p == NULL) return;
    if (atomic_load_explicit(&t->h->slots[slot], memory_order_acquire) == 0) return;
    atomic_store_explicit(&t->h->slots[slot], (uintptr_t)p, memory_order_release);
    /* 不递增 n_publish：槽的占用/释放配对仍由当初的 hz_set 和之后的
     * hz_clear 负责，原地换发不产生新的发布/清槽配对。 */
}

int hz_clear(hz_thread_t *t, int slot) {
    /* 属主校验：只许清自己发布时拿到的槽，从根上杜绝“清了零号别人的槽”。 */
    if (!slot_owned_by(t, slot)) {
        atomic_fetch_add_explicit(&t->h->foreign_clear, 1, memory_order_relaxed);
        return 0;
    }
    /* 槽为空说明没有未完成的发布，重复清槽同样拒绝（防止空闲槽被二次入栈）。 */
    if (atomic_load_explicit(&t->h->slots[slot], memory_order_acquire) == 0) {
        atomic_fetch_add_explicit(&t->h->foreign_clear, 1, memory_order_relaxed);
        return 0;
    }
    atomic_store_explicit(&t->h->slots[slot], 0, memory_order_release);
    t->free_stack[t->nfree++] = slot;
    t->n_clear++;
    return 1;
}

int hz_busy(const hz_t *h, const void *p) {
    uintptr_t target = (uintptr_t)p;
    int total = atomic_load_explicit(&h->nthreads, memory_order_acquire) * HZ;
    for (int i = 0; i < total; i++)
        if (atomic_load_explicit(&h->slots[i], memory_order_acquire) == target)
            return 1;
    return 0;
}

static int cmp_uintptr(const void *a, const void *b) {
    uintptr_t x = *(const uintptr_t *)a, y = *(const uintptr_t *)b;
    return (x > y) - (x < y);
}

/* 扫描本线程退休链表：收集全部槽的快照（acquire），快照里查不到的节点回收。 */
static int hz_scan(hz_thread_t *t) {
    hz_t *h = t->h;
    int total = atomic_load_explicit(&h->nthreads, memory_order_acquire) * HZ;
    uintptr_t *snap = malloc((size_t)total * sizeof(*snap));
    if (!snap) return 0; /* 内存紧张：本轮跳过，节点继续挂着，下轮退休时再扫描 */
    for (int i = 0; i < total; i++)
        snap[i] = atomic_load_explicit(&h->slots[i], memory_order_acquire);
    qsort(snap, (size_t)total, sizeof(*snap), cmp_uintptr);

    size_t scanned = t->nretired;
    int freed = 0;
    hz_node_t **pp = &t->retired;
    while (*pp) {
        hz_node_t *cur = *pp;
        uintptr_t key = (uintptr_t)cur;
        void *hit = bsearch(&key, snap, (size_t)total, sizeof(*snap), cmp_uintptr);
        if (hit) { pp = &cur->next; continue; }      /* 还有槽挂着，不许动 */
        *pp = cur->next;                             /* 摘链后回收 */
        if (h->on_reclaim) h->on_reclaim(cur, h->on_reclaim_ctx);
        free(cur);
        t->nretired--;
        freed++;
        atomic_fetch_add_explicit(&h->reclaimed, 1, memory_order_relaxed);
    }
    free(snap);
    atomic_fetch_add_explicit(&h->scan_rounds, 1, memory_order_relaxed);
    if (h->on_round)
        h->on_round(t->id, scanned, freed, t->nretired, h->on_round_ctx);
    return freed;
}

int hz_retire(hz_thread_t *t, hz_node_t *node) {
    node->next = t->retired;
    t->retired = node;
    t->nretired++;
    if (t->nretired >= HZ_SCAN_THRESHOLD) return hz_scan(t);
    return 0;
}

int hz_drain(hz_thread_t *t) {
    int freed = 0;
    while (t->nretired) {
        int n = hz_scan(t);
        freed += n;
        if (n == 0) break; /* 剩下的都还被保护着，等对方清槽后再 drain */
    }
    return freed;
}

uint64_t hz_reclaimed(const hz_t *h)      { return atomic_load_explicit(&h->reclaimed, memory_order_relaxed); }
uint64_t hz_foreign_clears(const hz_t *h) { return atomic_load_explicit(&h->foreign_clear, memory_order_relaxed); }
uint64_t hz_scan_rounds(const hz_t *h)    { return atomic_load_explicit(&h->scan_rounds, memory_order_relaxed); }
size_t   hz_pending(hz_thread_t *t)       { return t->nretired; }
long     hz_pair_gap(hz_thread_t *t) {
    return (long)(t->n_publish - t->n_clear);
}
