#include "rwspin.h"

#include <sched.h>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#define rws_cpu_relax() _mm_pause()
#else
#define rws_cpu_relax() ((void)0)
#endif

/*
 * 自旋退避：短竞争先 pause（保持自旋锁的低进入延迟，无竞争快路径
 * 根本不进重试）；连续若干轮仍拿不到（例如 64 个读者在门口排队、
 * 或机器严重超订）时让出 CPU，避免几十个空转线程把核占满、
 * 反过来拖慢持锁者排空。
 */
static inline void rws_backoff(unsigned *spin) {
    if (++*spin < 32u) {
        rws_cpu_relax();
    } else {
        sched_yield();
        *spin = 0;
    }
}

void rws_init(rws_t *l) {
    atomic_init(&l->state, 0u);
}

int rws_rlock(rws_t *l) {
    unsigned s = atomic_load_explicit(&l->state, memory_order_acquire);
    unsigned spin = 0;
    for (;;) {
        /* 写者持锁或有写者已挂号：新读者在门外等，不增加读者计数 */
        if (s & RWS_BLOCKED_READ) {
            rws_backoff(&spin);
            s = atomic_load_explicit(&l->state, memory_order_acquire);
            continue;
        }
        /* 读者位域将满（理论上限）：等有读者释放名额，避免 +1 进位别名 WPEND */
        if (s >= RWS_RCOUNT_LIMIT) {
            rws_backoff(&spin);
            s = atomic_load_explicit(&l->state, memory_order_acquire);
            continue;
        }
        /*
         * 检查与登记合并在一次 CAS：本次加载后若有写者挂号/置位，
         * state 必然变化，CAS 失败并回到门口重判，绝不会挤进人。
         * 此时高位全 0，s 就是读者数，+1 不会进位到 WPEND 字段。
         */
        unsigned want = s + 1u;
        if (atomic_compare_exchange_weak_explicit(&l->state, &s, want,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire))
            return 1;
        spin = 0;
    }
}

int rws_wlock(rws_t *l) {
    /*
     * 第一步：挂号。用 CAS 增加一个 WPEND 单位，读者入口立即对后来者关闭。
     * 位域满（>=511 个在途写者，远超任何实际线程规模）时原地等待已有
     * 写者认领摘单位、腾出名额再挂号——绝不盲目加法导致 WPEND 进位成
     * WACTIVE（审查 F1 的边界防护）。
     */
    unsigned s = atomic_load_explicit(&l->state, memory_order_acquire);
    unsigned spin = 0;
    for (;;) {
        unsigned wp = (s & RWS_WPEND_MASK) >> RWS_WPEND_SHIFT;
        if (wp < RWS_WPEND_LIMIT) {
            unsigned want = s + RWS_WPEND_UNIT;
            if (atomic_compare_exchange_weak_explicit(&l->state, &s, want,
                                                      memory_order_acq_rel,
                                                      memory_order_acquire))
                break;
            spin = 0; /* CAS 失败：s 已被刷新为最新值，重算名额 */
            continue;
        }
        rws_backoff(&spin);
        s = atomic_load_explicit(&l->state, memory_order_acquire);
    }

    s = atomic_load_explicit(&l->state, memory_order_acquire);
    spin = 0;
    for (;;) {
        /* 第二步：等写者位清空、在册读者全部退出（排空）。 */
        if (s & RWS_DRAIN_MASK) {
            rws_backoff(&spin);
            s = atomic_load_explicit(&l->state, memory_order_acquire);
            continue;
        }
        /*
         * 第三步：把自己的一个 WPEND 单位摘掉并置 WACTIVE，一次 CAS
         * 完成。CAS 失败说明别的写者抢先拿到了锁，回到等待继续。
         */
        unsigned want = (s - RWS_WPEND_UNIT) | RWS_WACTIVE;
        if (atomic_compare_exchange_weak_explicit(&l->state, &s, want,
                                                  memory_order_acq_rel,
                                                  memory_order_acquire))
            return 1;
        spin = 0;
    }
}

void rws_unlock(rws_t *l) {
    unsigned s = atomic_load_explicit(&l->state, memory_order_acquire);
    if (s & RWS_WACTIVE) {
        /* 写者释放：清独占位；其 WPEND 单位在获取时已摘除。 */
        atomic_fetch_sub_explicit(&l->state, RWS_WACTIVE, memory_order_release);
    } else {
        /* 读者释放：读者计数 -1。 */
        atomic_fetch_sub_explicit(&l->state, 1u, memory_order_release);
    }
}

void rws_snapshot(rws_t *l, rws_snapshot_t *out) {
    unsigned s = atomic_load_explicit(&l->state, memory_order_acquire);
    out->state = s;
    out->readers = (int)(s & RWS_RCOUNT_MASK);
    out->writer_active = (s & RWS_WACTIVE) ? 1 : 0;
    out->wpending = (int)((s & RWS_WPEND_MASK) >> RWS_WPEND_SHIFT);
    if (out->writer_active)
        out->mode = RWS_MODE_WRITE;
    else if (out->readers > 0)
        out->mode = RWS_MODE_READ;
    else if (out->wpending > 0)
        out->mode = RWS_MODE_FREE; /* 无人持锁但有写者排队，瞬态 */
    else
        out->mode = RWS_MODE_FREE;
}
