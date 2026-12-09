#include "threadpool2.h"

/* 状态字打包：低 32 位存 idle，高 32 位存 queued。
 * 两个计数必须作为一个整体做“判断 + 更新”，否则并发下会出现
 * 两个线程同时看到 idle>0 而把同一个空闲名额扣两次之类的丢更新。 */
#define TP2_IDLE_MASK   0x00000000FFFFFFFFULL
#define TP2_QUEUE_SHIFT 32

static uint64_t tp2_pack(int idle, int queued) {
    return (uint64_t)(uint32_t)idle |
           ((uint64_t)(uint32_t)queued << TP2_QUEUE_SHIFT);
}

static int tp2_word_idle(uint64_t w) { return (int)(uint32_t)w; }
static int tp2_word_queued(uint64_t w) {
    return (int)(uint32_t)(w >> TP2_QUEUE_SHIFT);
}

void tp2_init_cap(tp2_t *t, int total, int qcap) {
    if (total < 1) total = 1;
    if (total > 0x7fffffff) total = 0x7fffffff;
    if (qcap < 0) qcap = TP2_QCAP_DEFAULT;
    if (qcap > 0x7fffffff) qcap = 0x7fffffff;

    t->total = total;
    t->qcap = qcap;
    atomic_init(&t->word, tp2_pack(total, 0));
    atomic_init(&t->accepted, 0);
    atomic_init(&t->rejected, 0);
    atomic_init(&t->completed, 0);
}

void tp2_init(tp2_t *t, int total) {
    tp2_init_cap(t, total, TP2_QCAP_DEFAULT);
}

int tp2_submit(tp2_t *t) {
    uint64_t cur = atomic_load_explicit(&t->word, memory_order_acquire);

    for (;;) {
        int idle = tp2_word_idle(cur);
        int queued = tp2_word_queued(cur);
        uint64_t next;

        if (idle > 0) {
            /* 有真实空闲 worker：保留高 32 位队列计数，低 32 位 idle 减一。 */
            next = (cur & 0xFFFFFFFF00000000ULL) | (uint32_t)(idle - 1);
        } else if (queued < t->qcap) {
            /* 所有 worker 都在忙：任务进入有界队列。 */
            next = (cur & TP2_IDLE_MASK) |
                   ((uint64_t)(uint32_t)(queued + 1) << TP2_QUEUE_SHIFT);
        } else {
            /* idle=0 且队列已满：这才是真正的拒绝边界。 */
            atomic_fetch_add_explicit(&t->rejected, 1, memory_order_relaxed);
            return 0;
        }

        if (atomic_compare_exchange_weak_explicit(
                &t->word, &cur, next,
                memory_order_acq_rel, memory_order_acquire)) {
            atomic_fetch_add_explicit(&t->accepted, 1, memory_order_relaxed);
            return 1;
        }
        /* CAS 失败时 cur 已被刷新为最新状态，重试即可。 */
    }
}

void tp2_complete(tp2_t *t) {
    uint64_t cur = atomic_load_explicit(&t->word, memory_order_acquire);

    for (;;) {
        int idle = tp2_word_idle(cur);
        int queued = tp2_word_queued(cur);
        uint64_t next;

        if (queued > 0) {
            /* 刚做完的 worker 立刻接走一个排队任务：队列深度减一，
             * worker 没有变空闲，所以 idle 保持不变。 */
            next = (cur & TP2_IDLE_MASK) |
                   ((uint64_t)(uint32_t)(queued - 1) << TP2_QUEUE_SHIFT);
        } else if (idle < t->total) {
            /* 队列已空：该 worker 真正回到等任务状态，空闲数加一。
             * 这正是旧实现缺失的回收路径——计数不会再只降不升。 */
            next = (cur & 0xFFFFFFFF00000000ULL) | (uint32_t)(idle + 1);
        } else {
            /* 协议外的多余完成调用（没有对应任务）：保持状态不变，
             * 也不计入 completed，避免 idle 越过 total。 */
            return;
        }

        if (atomic_compare_exchange_weak_explicit(
                &t->word, &cur, next,
                memory_order_acq_rel, memory_order_acquire)) {
            atomic_fetch_add_explicit(&t->completed, 1, memory_order_relaxed);
            return;
        }
    }
}

int tp2_idle(const tp2_t *t) {
    uint64_t w = atomic_load_explicit((_Atomic uint64_t *)&t->word,
                                      memory_order_acquire);
    return tp2_word_idle(w);
}

int tp2_queued(const tp2_t *t) {
    uint64_t w = atomic_load_explicit((_Atomic uint64_t *)&t->word,
                                      memory_order_acquire);
    return tp2_word_queued(w);
}

long long tp2_accepted(const tp2_t *t) {
    return atomic_load_explicit((_Atomic long long *)&t->accepted,
                               memory_order_relaxed);
}

long long tp2_rejected(const tp2_t *t) {
    return atomic_load_explicit((_Atomic long long *)&t->rejected,
                               memory_order_relaxed);
}

long long tp2_completed(const tp2_t *t) {
    return atomic_load_explicit((_Atomic long long *)&t->completed,
                               memory_order_relaxed);
}
