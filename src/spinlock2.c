#define _GNU_SOURCE
#include "spinlock2.h"
#include <sched.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <stdatomic.h>

/* 每线程只发一次 gettid 系统调用，快路径上零系统调用 */
static _Thread_local int tls_tid;

static int current_tid(void) {
    if (tls_tid == 0)
        tls_tid = (int)syscall(SYS_gettid);
    return tls_tid;
}

#if defined(__x86_64__) || defined(__i386__)
#  define SPIN2_PAUSE() __asm__ __volatile__("pause" ::: "memory")
#elif defined(__aarch64__)
#  define SPIN2_PAUSE() __asm__ __volatile__("yield" ::: "memory")
#else
#  define SPIN2_PAUSE() ((void)0)
#endif

void spin2_init(spin2_t *s) {
    atomic_init(&s->lock, 0);
    atomic_init(&s->spins, 0);
    atomic_init(&s->owner, 0);
}

/* 损坏后唯一的恢复入口：恢复成空闲可拿状态，诊断计数清零 */
int spin2_reset(spin2_t *s) {
    if (s == NULL) return SPIN2_INVAL;
    atomic_store_explicit(&s->owner, 0, memory_order_relaxed);
    atomic_store_explicit(&s->spins, 0, memory_order_relaxed);
    atomic_store_explicit(&s->lock, 0, memory_order_release);
    return SPIN2_OK;
}

/* 任何时刻锁值只允许 0 或 1；读到别的值立即拒绝，绝不在其上自旋 */
static int spin2_check(const spin2_t *s) {
    int v = atomic_load_explicit(&s->lock, memory_order_acquire);
    return (v == 0 || v == 1) ? SPIN2_OK : SPIN2_INVAL;
}

int spin2_lock(spin2_t *s) {
    if (s == NULL) return SPIN2_INVAL;
    int rc = spin2_check(s);
    if (rc != SPIN2_OK) return rc;

    int tid = current_tid();
    /* 同线程重复拿同一把锁：拒绝而不是死等 */
    if (atomic_load_explicit(&s->owner, memory_order_acquire) == tid)
        return SPIN2_DEADLK;

    int zero = 0;
    int pause_n = 0;
    for (;;) {
        /* CAS 把"判空闲"和"占为己有"合成一次原子动作，杜绝双进临界区 */
        if (atomic_compare_exchange_weak_explicit(
                &s->lock, &zero, 1,
                memory_order_acquire, memory_order_relaxed)) {
            atomic_store_explicit(&s->owner, tid, memory_order_relaxed);
            return SPIN2_OK;
        }
        /* CAS 失败时 zero 被刷新成当前实际值，三种情况分别处理 */
        if (zero != 0 && zero != 1) return SPIN2_INVAL;   /* 真越界：立即拒绝，不空转 */
        if (zero == 0) continue;                          /* weak 伪失败，锁仍空闲，立刻重试 */
        /* zero == 1：锁被持有，自旋等待 */
        atomic_fetch_add_explicit(&s->spins, 1, memory_order_relaxed);
        SPIN2_PAUSE();
        if (++pause_n == 1024) { sched_yield(); pause_n = 0; }

        rc = spin2_check(s);
        if (rc != SPIN2_OK) return rc;
        if (atomic_load_explicit(&s->owner, memory_order_acquire) == tid)
            return SPIN2_DEADLK;
        zero = 0;
    }
}

int spin2_trylock(spin2_t *s) {
    if (s == NULL) return SPIN2_INVAL;
    int rc = spin2_check(s);
    if (rc != SPIN2_OK) return rc;

    int tid = current_tid();
    if (atomic_load_explicit(&s->owner, memory_order_acquire) == tid)
        return SPIN2_DEADLK;

    int zero = 0;
    if (atomic_compare_exchange_strong_explicit(
            &s->lock, &zero, 1,
            memory_order_acquire, memory_order_relaxed)) {
        atomic_store_explicit(&s->owner, tid, memory_order_relaxed);
        return 1;
    }
    /* CAS 后 zero 是实际值：不是 1 就是越界 */
    return (zero == 1) ? 0 : SPIN2_INVAL;
}

int spin2_unlock(spin2_t *s) {
    if (s == NULL) return SPIN2_INVAL;
    int rc = spin2_check(s);
    if (rc != SPIN2_OK) return rc;

    int tid = current_tid();
    int owner = atomic_load_explicit(&s->owner, memory_order_acquire);
    if (owner == 0 || owner != tid) return SPIN2_INVAL;   /* 未持锁/别人的锁 */

    atomic_store_explicit(&s->owner, 0, memory_order_relaxed);
    /* release 保证临界区内的读写先于释放对其它核可见 */
    atomic_store_explicit(&s->lock, 0, memory_order_release);
    return SPIN2_OK;
}
