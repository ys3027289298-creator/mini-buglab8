#include "mpmc.h"

#include <stdlib.h>

struct mpmc_slot {
    _Atomic unsigned long long seq;
    int value;
};

/* 入队/出队位置到槽位下标：2 的幂走掩码，其他容量走取模。 */
static inline unsigned slot_index(const mpmc_t *q, unsigned long long pos) {
    return q->mask ? (unsigned)(pos & q->mask) : (unsigned)(pos % q->cap);
}

int mpmc_init_cap(mpmc_t *q, unsigned cap) {
    if (!q) return 0;
    if (cap < MPMC_MIN_CAP || cap > MPMC_MAX_CAP) return 0;
    mpmc_slot_t *s = malloc(cap * sizeof(*s));
    if (!s) return 0;
    for (unsigned i = 0; i < cap; i++) atomic_init(&s[i].seq, (unsigned long long)i);
    atomic_init(&q->enqueue_pos, 0);
    atomic_init(&q->dequeue_pos, 0);
    atomic_init(&q->count, 0);
    q->slots = s;
    q->cap = cap;
    /* 2 的幂可以用掩码；其他容量用取模（mask=0 作为标志） */
    q->mask = (cap & (cap - 1u)) ? 0u : (cap - 1u);
    return 1;
}

int mpmc_init(mpmc_t *q) { return mpmc_init_cap(q, MC); }

void mpmc_destroy(mpmc_t *q) {
    if (!q) return;
    free(q->slots);
    q->slots = NULL;
    q->cap = 0;
    q->mask = 0;
}

int mpmc_push(mpmc_t *q, int x) {
    unsigned long long pos = atomic_load_explicit(&q->enqueue_pos, memory_order_relaxed);
    mpmc_slot_t *slot;
    unsigned long long seq;
    for (;;) {
        slot = &q->slots[slot_index(q, pos)];
        seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
        long long diff = (long long)seq - (long long)pos;
        if (diff == 0) {
            /* 槽位属于本次入队位置，尝试占位 */
            if (atomic_compare_exchange_weak_explicit(&q->enqueue_pos, &pos, pos + 1,
                                                      memory_order_relaxed,
                                                      memory_order_relaxed))
                break;
            /* CAS 失败后 pos 已被更新为重读值，重试 */
        } else if (diff < 0) {
            /* seq 落后于 pos：槽位里还是上一圈的数据，队列已满 */
            return 0;
        } else {
            /* seq 领先：别的生产者占了这个槽位，重读 enqueue_pos */
            pos = atomic_load_explicit(&q->enqueue_pos, memory_order_relaxed);
        }
    }
    slot->value = x;
    /* 先加长度、再发布槽位：出队方必须先 acquire 到 seq 才会减一，
     * 因此 count 的减永远排在这次加之后，不会回绕；代价只是计数在
     * count++ 与 seq 发布之间的极小窗口内可能偏大，绝不会偏小。 */
    atomic_fetch_add_explicit(&q->count, 1, memory_order_relaxed);
    /* release 发布内容：读者 acquire 到这个 seq 才能读 value */
    atomic_store_explicit(&slot->seq, pos + 1, memory_order_release);
    return 1;
}

int mpmc_pop(mpmc_t *q, int *out) {
    unsigned long long pos = atomic_load_explicit(&q->dequeue_pos, memory_order_relaxed);
    mpmc_slot_t *slot;
    unsigned long long seq;
    for (;;) {
        slot = &q->slots[slot_index(q, pos)];
        seq = atomic_load_explicit(&slot->seq, memory_order_acquire);
        long long diff = (long long)seq - (long long)(pos + 1);
        if (diff == 0) {
            if (atomic_compare_exchange_weak_explicit(&q->dequeue_pos, &pos, pos + 1,
                                                      memory_order_relaxed,
                                                      memory_order_relaxed))
                break;
        } else if (diff < 0) {
            /* seq 还没到 pos+1：槽位尚未写入，队列已空 */
            return 0;
        } else {
            pos = atomic_load_explicit(&q->dequeue_pos, memory_order_relaxed);
        }
    }
    int v = slot->value;
    /* 先减长度再归还槽位：长度绝不会大于真实条数，也不会在归还之后
     * 还留着一条已消费的计数。 */
    atomic_fetch_sub_explicit(&q->count, 1, memory_order_relaxed);
    /* 把槽位还给下一圈的入队者：seq 变成 pos + cap */
    atomic_store_explicit(&slot->seq, pos + q->cap, memory_order_release);
    *out = v;
    return 1;
}

unsigned long long mpmc_size(const mpmc_t *q) {
    return atomic_load_explicit(&q->count, memory_order_acquire);
}

unsigned mpmc_capacity(const mpmc_t *q) { return q->cap; }
