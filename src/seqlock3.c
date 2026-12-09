#include "seqlock3.h"

void sq3_init(sq3_t *s) {
    atomic_flag_clear(&s->wlock);
    atomic_store_explicit(&s->seq, 0, memory_order_relaxed);
    for (int i = 0; i < SQ3_MAXF; i++)
        atomic_store_explicit(&s->f[i], 0, memory_order_relaxed);
}

void sq3_writen(sq3_t *s, const long *v, int n) {
    /* 写者互斥：两个写者之间必须有先后，靠这把锁排出来 */
    while (atomic_flag_test_and_set_explicit(&s->wlock, memory_order_acquire))
        ;
    unsigned q = atomic_load_explicit(&s->seq, memory_order_relaxed);
    atomic_store_explicit(&s->seq, q + 1, memory_order_relaxed); /* 奇数：写入进行中 */
    atomic_thread_fence(memory_order_release);                   /* 字段不许排到序号前面 */
    for (int i = 0; i < n; i++)
        atomic_store_explicit(&s->f[i], v[i], memory_order_relaxed);
    /* release：字段先于序号变偶对其他线程可见 */
    atomic_store_explicit(&s->seq, q + 2, memory_order_release);
    atomic_flag_clear_explicit(&s->wlock, memory_order_release);
}

int sq3_readn(const sq3_t *s, long *out, int n) {
    unsigned q0, q1;
    for (;;) {
        q0 = atomic_load_explicit(&s->seq, memory_order_acquire);
        if (q0 & 1u) continue;              /* 写了一半，等它写完 */
        for (int i = 0; i < n; i++)
            out[i] = atomic_load_explicit(&s->f[i], memory_order_relaxed);
        atomic_thread_fence(memory_order_acquire); /* 字段不许排到序号校验后面 */
        q1 = atomic_load_explicit(&s->seq, memory_order_acquire);
        if (q0 == q1) return 1;             /* 前后序号一致且为偶数：同一版本 */
    }
}

void sq3_write(sq3_t *s, long a, long b) {
    sq3_writen(s, (const long[]){a, b}, 2);
}

int sq3_read(const sq3_t *s, long *a, long *b) {
    long v[2];
    int ok = sq3_readn(s, v, 2);
    *a = v[0];
    *b = v[1];
    return ok;
}
