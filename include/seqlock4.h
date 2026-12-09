/*
 * seqlock4 —— 可用于生产的顺序锁（seqlock）
 *
 * seqlock3 标本里的四个缺陷，这里逐一修掉：
 *   1. 写端没有互斥：多个写者同时自增序号会丢自增，字段还会交叉落地，
 *      读者于是拼出历史上从未存在过的组合（v5 的 a + v7 的 b）；
 *   2. 写结束不再自增序号，序号停在奇数，读者无从判断写者是否仍在临界区；
 *   3. 没有内存屏障：弱内存序机器上字段读写可以越过序号读写被重排，
 *      即使两次序号相等也可能读到半新半旧；
 *   4. 32 位序号无重试：理论上两次完整写落在同一次读窗口内会漏检。
 *
 * 结构与 Linux 内核的 seqcount + 写端自旋锁一致：
 *   - 序号为奇数表示有写者在临界区，每次完整提交序号 +2；
 *   - 写者之间靠自旋锁串行，获得锁的先后就是写的全序，版本号即提交顺序；
 *   - 读者无锁、无 CAS，只做两次序号采样，不一致就重试，天然可重入；
 *   - 序号 64 位：一千万次写只占其量程的十亿分之一，不存在回绕漏检；
 *   - C11 acquire/release fence 保证字段读写不会与序号读写重排。
 */
#ifndef SEQLOCK4_H
#define SEQLOCK4_H

#include <stdatomic.h>
#include <stdint.h>

typedef struct {
    _Atomic uint64_t seq;   /* 偶数=空闲；奇数=写临界区；每次提交 +2 */
    _Atomic int      lock;  /* 写端互斥，保证多个写者串行、有全序 */
} sq4_t;

static inline void sq4_init(sq4_t *s) {
    atomic_init(&s->seq, 0);
    atomic_init(&s->lock, 0);
}

#if defined(__x86_64__) || defined(__i386__)
#define SQ4_CPU_RELAX() __builtin_ia32_pause()
#else
#define SQ4_CPU_RELAX() atomic_signal_fence(memory_order_acq_rel)
#endif

/* 进入写临界区：先抢写端自旋锁，再把序号推成奇数。 */
static inline void sq4_write_begin(sq4_t *s) {
    while (atomic_exchange_explicit(&s->lock, 1, memory_order_acquire) != 0)
        SQ4_CPU_RELAX();
    /* 持锁后只有本线程能改 seq，relaxed 读改写即可，比 LOCK XADD 便宜 */
    uint64_t v = atomic_load_explicit(&s->seq, memory_order_relaxed) + 1;
    atomic_store_explicit(&s->seq, v, memory_order_relaxed);
    /* 字段写入不允许越过"序号翻奇"往下重排（对应内核 smp_wmb） */
    atomic_thread_fence(memory_order_release);
}

/* 临界区内调用：本次提交之后的版本号（偶数序号，从 0 开始逐版 +2 之后 /2）。 */
static inline uint64_t sq4_next_version(const sq4_t *s) {
    return (atomic_load_explicit(&s->seq, memory_order_relaxed) + 1) / 2;
}

/* 离开写临界区：release 屏障后序号再 +1 翻偶，最后放行下一个写者。 */
static inline void sq4_write_end(sq4_t *s) {
    atomic_thread_fence(memory_order_release);
    uint64_t v = atomic_load_explicit(&s->seq, memory_order_relaxed) + 1;
    atomic_store_explicit(&s->seq, v, memory_order_relaxed);
    atomic_store_explicit(&s->lock, 0, memory_order_release);
}

/* 读端开始：采样序号，acquire 栅栏把后续字段读钉在采样之后。 */
static inline uint64_t sq4_read_begin(const sq4_t *s) {
    uint64_t v = atomic_load_explicit(&s->seq, memory_order_relaxed);
    atomic_thread_fence(memory_order_acquire);
    return v;
}

/* 读端一致性判据：序号仍为同一个偶数才算读到了完整的一版，否则必须重试。
 * 任何与本次读窗口交叠的写（包括窗口内完整发生的写）都会让序号变奇或变化。 */
static inline int sq4_read_retry(const sq4_t *s, uint64_t v) {
    atomic_thread_fence(memory_order_acquire);
    uint64_t now = atomic_load_explicit(&s->seq, memory_order_relaxed);
    return (now == v) && ((v & 1u) == 0);
}

/* 当前已提交版本号。 */
static inline uint64_t sq4_version(const sq4_t *s) {
    return atomic_load_explicit(&s->seq, memory_order_acquire) / 2;
}

#endif /* SEQLOCK4_H */
