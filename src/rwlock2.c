#include "rwlock2.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define cpu_relax() _mm_pause()
#else
#define cpu_relax() ((void)0)
#endif

#define WACTIVE 0x80000000u /* 写者持锁 */
#define WWAIT   0x00010000u /* 一个排队写者的计数单位 */
#define BLOCKED (WACTIVE | 0x7fff0000u) /* 写者持锁或有写者排队 */
#define BUSY    (WACTIVE | 0x0000ffffu) /* 写者持锁或有读者在册 */

void rw2_init(rw2_t *l) { atomic_init(&l->state, 0); }

int rw2_rlock(rw2_t *l) {
    unsigned s = atomic_load(&l->state);
    for (;;) {
        /* 写者持锁或排队时，新读者在门外等，写者不被读者流饿死 */
        if (s & BLOCKED) { cpu_relax(); s = atomic_load(&l->state); continue; }
        if (atomic_compare_exchange_weak(&l->state, &s, s + 1))
            return 1;
    }
}

int rw2_runlock(rw2_t *l) {
    atomic_fetch_sub(&l->state, 1);
    return 1;
}

int rw2_wlock(rw2_t *l) {
    /* 先挂号，挡住后来的读者，再等在册读者全部退出 */
    atomic_fetch_add(&l->state, WWAIT);
    unsigned s = atomic_load(&l->state);
    for (;;) {
        if (s & BUSY) { cpu_relax(); s = atomic_load(&l->state); continue; }
        /* 摘挂号与置写者位同属一次 CAS，读者插不进来 */
        if (atomic_compare_exchange_weak(&l->state, &s, s - WWAIT + WACTIVE))
            return 1;
    }
}

int rw2_wunlock(rw2_t *l) {
    atomic_fetch_sub(&l->state, WACTIVE);
    return 1;
}
