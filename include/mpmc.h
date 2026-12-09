#ifndef MPMC_H
#define MPMC_H

#include <stddef.h>
#include <stdatomic.h>

/* mpmc：多生产者多消费者有界队列（MPMC）。
 *
 * 每个槽位带一个序号：当序号等于“下一次允许写入该槽位的入队位置”时
 * 槽位可写，等于“该位置 + 1”时可读。入队位置与出队位置各由一个
 * 原子量独占推进（CAS），槽位内容在发布序号（release）之前写入，
 * 读者 acquire 到序号后才读内容，因此不会读到写了一半的数据。
 *
 * 语义约定：
 *  - mpmc_push 成功返回 1；队列已满返回 0，且不改动队列、不覆盖尚未
 *    取走的数据。
 *  - mpmc_pop 成功返回 1 并写 *out；队列已空返回 0，且不写 *out
 *    （不会返回槽位里的残留值）。
 *  - 因而“投递成功”与“消费成功”一一对应：成功入队的总数减去成功
 *    出队的总数恰好等于队列内仍在途的条数。
 *
 * 长度（mpmc_size）由独立的原子计数维护：成功入队时在条目发布前加一，
 * 成功出队时在条目消失前减一。队列静止时读数等于真实条数；并发时
 * 最多短暂多报一条正在入队/正在出队的条目，不会少报、不会在还有
 * 条目时报零。
 */
#define MC 8
#define MPMC_MIN_CAP 8u     /* 最小容量 */
#define MPMC_MAX_CAP 8192u  /* 最大容量 */

typedef struct mpmc_slot mpmc_slot_t; /* 私有，定义在 mpmc.c */

typedef struct {
    mpmc_slot_t *slots;
    unsigned cap;
    unsigned mask;      /* cap 为 2 的幂时 = cap-1；否则为 0 表示走取模路径 */
    _Alignas(64) _Atomic unsigned long long enqueue_pos;
    _Alignas(64) _Atomic unsigned long long dequeue_pos;
    _Alignas(64) _Atomic unsigned long long count;
} mpmc_t;

/* mpmc_init_cap(q, MC)：容量 8。失败返回 0（参数不合法或内存不足）。 */
int mpmc_init(mpmc_t *q);
/* 容量为 cap，范围 [MPMC_MIN_CAP, MPMC_MAX_CAP]。任意整数容量都支持：
 * 2 的幂走位掩码，其他走取模。失败返回 0（参数越界或内存不足）。 */
int mpmc_init_cap(mpmc_t *q, unsigned cap);
void mpmc_destroy(mpmc_t *q);

/* 成功返回 1；已满返回 0，不改动队列。 */
int mpmc_push(mpmc_t *q, int x);
/* 成功返回 1 并写 *out；已空返回 0，不改动 *out。 */
int mpmc_pop(mpmc_t *q, int *out);

/* 当前长度。由独立原子计数维护：成功入队时在条目发布前加一，成功
 * 出队时在条目消失前减一。队列静止时读到的就是真实条数；并发读时
 * 最多只会短暂多报一条正在入队/正在出队的条目，绝不会少报，
 * 也不会在尚有条目时报零。 */
unsigned long long mpmc_size(const mpmc_t *q);
unsigned mpmc_capacity(const mpmc_t *q);

#endif
