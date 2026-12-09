#include "eventfd2.h"

void ev2_init(ev2_t *e, unsigned long long max) {
    atomic_init(&e->v, 0ULL);
    e->max = max;
}

int ev2_write(ev2_t *e, unsigned long long n) {
    unsigned long long cur = atomic_load_explicit(&e->v, memory_order_relaxed);
    for (;;) {
        /* cur 恒不超过 max，先判再加，避免加法本身溢出。
         * 加上 n 会越过上界就拒绝，计数在任何时刻都不超过 max。 */
        if (n > e->max - cur)
            return 0;
        if (atomic_compare_exchange_weak_explicit(&e->v, &cur, cur + n,
                memory_order_acq_rel, memory_order_relaxed))
            return 1;
        /* CAS 失败时 cur 已被更新为当前值，重试即可。 */
    }
}

unsigned long long ev2_read(ev2_t *e) {
    /* 取走并清零是一步完成的，不会漏掉或吞掉并发写入。 */
    return atomic_exchange_explicit(&e->v, 0ULL, memory_order_acq_rel);
}
