#include "workqueue.h"

#include <stdlib.h>
#include <string.h>

/*
 * 无锁三态槽位工作队列（实现说明见 include/workqueue.h 顶部契约）。
 *
 * 关键不变量：
 *  - 每个槽位的状态迁移只能是 FREE->RESERVED（push 的 CAS）、
 *    RESERVED->PENDING（发布）、PENDING->CLAIMED（steal 的 CAS）、
 *    CLAIMED->FREE（done 的 CAS）。每次迁移都有唯一的原子线性化点。
 *  - 长度 n 只在“占槽成功”时 +1、在“完成释放成功”时 -1，因此 n 恒等于
 *    非 FREE 槽位的迁移记账数，且 0 <= n <= cap（计数本身用原子 RMW）。
 *  - 任务号 id 是载荷；条目身份是每次入队单调分配的 seq。重复 id 不合并、
 *    不去重；token=seq 让完成操作精确命中那一个条目。
 */

static void signal_not_full(wq_t *q) {
    if (!q->wait_ready)
        return;
    /* 只在有等待者的慢路径上产生竞争；broadcast 唤醒所有阻塞在
     * wq_push_wait 上的生产者，谓词由它们重新检查。 */
    pthread_mutex_lock(&q->wait_mu);
    pthread_cond_broadcast(&q->not_full);
    pthread_mutex_unlock(&q->wait_mu);
}

void wq_init(wq_t *q) {
    memset(q, 0, sizeof(*q));
    q->e = q->inline_e;      /* 默认容量 WQ=16 的内联存储，零分配 */
    q->cap = WQ;
    q->dyn = 0;
    q->next_seq = 1;         /* 实例号从 1 开始，0 保留给“无令牌” */
    pthread_mutex_init(&q->wait_mu, NULL);
    pthread_cond_init(&q->not_full, NULL);
    q->wait_ready = 1;
}

int wq_init_cap(wq_t *q, int cap) {
    memset(q, 0, sizeof(*q));
    pthread_mutex_init(&q->wait_mu, NULL);
    pthread_cond_init(&q->not_full, NULL);
    q->wait_ready = 1;

    if (cap < WQ_MIN_CAP)
        cap = WQ_MIN_CAP;
    if (cap > WQ_MAX_CAP)
        cap = WQ_MAX_CAP;
    q->cap = cap;
    q->next_seq = 1;

    if (cap <= WQ) {
        /* 16 及以下直接用内联数组，省掉分配与释放 */
        q->e = q->inline_e;
        q->dyn = 0;
        return 0;
    }

    wqent_t *a = (wqent_t *)calloc((size_t)cap, sizeof(wqent_t));
    if (a == NULL) {
        /* 分配失败不留下半初始化状态：退回可用的默认内联队列 */
        q->e = q->inline_e;
        q->cap = WQ;
        q->dyn = 0;
        return -1;
    }
    q->e = a;
    q->dyn = 1;
    return 0;
}

void wq_destroy(wq_t *q) {
    if (q == NULL)
        return;
    if (q->wait_ready) {
        pthread_cond_destroy(&q->not_full);
        pthread_mutex_destroy(&q->wait_mu);
        q->wait_ready = 0;
    }
    if (q->dyn && q->e != NULL)
        free(q->e);
    q->e = NULL;
    q->dyn = 0;
}

/* 尝试入队一次（内含并发竞争重试）。
 * 返回 1：已入队（状态 PENDING，长度已记账）。
 * 返回 0：队列满，本次没有入队，也不改动任何已有条目。
 * 不负责 rejected 计数——公开 wq_push 计数，wq_push_wait 走等待路径。 */
static int push_try(wq_t *q, int id) {
    const int cap = q->cap;

    for (;;) {
        int n = __atomic_load_n(&q->n, __ATOMIC_ACQUIRE);
        if (n >= cap)
            return 0; /* 满：拒绝，绝不覆盖 */

        /* 实例号既是条目唯一身份（也是认领令牌），又用作本轮扫描的轮转
         * 起点：一次原子 RMW 同时完成两件事；单生产者顺序入队时
         * seq=1,2,... 对应起点 0,1,...，恰好顺序落槽；多生产者下起点
         * 自然分散。用 fetch_add 取旧值，使首个实例号为 1。 */
        unsigned long seq =
            __atomic_fetch_add(&q->next_seq, 1UL, __ATOMIC_RELAXED);
        /* 首个 seq=1 对应槽位起点 0，顺序入队时正好 0,1,...,cap-1 落槽 */
        unsigned start = (unsigned)((seq - 1UL) % (unsigned long)cap);

        for (int k = 0; k < cap; k++) {
            int idx = (int)start + k;
            if (idx >= cap)
                idx -= cap;
            wqent_t *e = &q->e[idx];

            int st = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
            if (st != WQ_FREE)
                continue;

            int expected = WQ_FREE;
            if (!__atomic_compare_exchange_n(&e->state, &expected, WQ_RESERVED,
                                             0 /*strong*/,
                                             __ATOMIC_ACQ_REL,
                                             __ATOMIC_ACQUIRE)) {
                /* 该 FREE 槽被并发 push 抢先，继续扫下一个 */
                continue;
            }

            /* 本线程独占该槽直到发布：写身份与载荷。
             * id 是普通写；下面对 state 的 RELEASE 发布保证消费者
             * ACQUIRE 看到 PENDING 后一定能读到这里写入的 id/seq。 */
            __atomic_store_n(&e->seq, seq, __ATOMIC_RELAXED);
            e->id = id;

            __atomic_add_fetch(&q->n, 1, __ATOMIC_RELEASE);
            __atomic_store_n(&e->state, WQ_PENDING, __ATOMIC_RELEASE);
            return 1;
        }

        /* 预检时 n<cap 却整圈没抢到 FREE：高并发预留竞争所致，
         * 回到顶部重新读 n 再决定（可能此时已真满）；本轮分配的
         * seq 作废，但不影响其余条目身份的唯一性。 */
    }
}

int wq_push(wq_t *q, int id) {
    if (push_try(q, id))
        return 1;
    __atomic_add_fetch(&q->rejected, 1L, __ATOMIC_RELAXED);
    return 0;
}

int wq_push_wait(wq_t *q, int id) {
    for (;;) {
        if (push_try(q, id))
            return 1;

        /* 满：在条件变量上等待“有空位”的广播。谓词 n<cap 必须在持锁
         * 状态下复查，配合 done 里“先记账减一、再加锁广播”的顺序，
         * 不会错过唤醒。 */
        pthread_mutex_lock(&q->wait_mu);
        while (__atomic_load_n(&q->n, __ATOMIC_ACQUIRE) >= q->cap)
            pthread_cond_wait(&q->not_full, &q->wait_mu);
        pthread_mutex_unlock(&q->wait_mu);
        /* 谓词成立后回到循环顶部重新抢槽；多个等待者同时醒来时，
         * 抢不到槽的那个会再次进入等待。 */
    }
}

int wq_steal_token(wq_t *q, int *id, unsigned long *token) {
    const int cap = q->cap;
    unsigned start =
        __atomic_fetch_add(&q->steal_cursor, 1u, __ATOMIC_RELAXED) %
        (unsigned)cap;

    for (int k = 0; k < cap; k++) {
        int idx = (int)start + k;
        if (idx >= cap)
            idx -= cap;
        wqent_t *e = &q->e[idx];

        int st = __atomic_load_n(&e->state, __ATOMIC_ACQUIRE);
        if (st != WQ_PENDING)
            continue;

        int expected = WQ_PENDING;
        if (!__atomic_compare_exchange_n(&e->state, &expected, WQ_CLAIMED,
                                         0, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            /* 已被别的消费者认领，继续找下一个 PENDING */
            continue;
        }

        /* 认领成功：这是该条目的唯一线性化点。此后该槽不会再被任何
         * steal 看到（状态是 CLAIMED），直到 done 释放。 */
        if (id != NULL)
            *id = e->id; /* 发布链保证可见 */
        if (token != NULL)
            *token = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
        return 1;
    }
    return 0;
}

int wq_steal(wq_t *q, int *id) {
    return wq_steal_token(q, id, NULL);
}

/* 一次成功的完成迁移：CLAIMED -> FREE，长度恰好减一，并唤醒等待的生产者。 */
static int finish_slot(wq_t *q, wqent_t *e) {
    int expected = WQ_CLAIMED;
    if (!__atomic_compare_exchange_n(&e->state, &expected, WQ_FREE, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return 0; /* 状态已被并发完成改变，本次不算数 */

    __atomic_sub_fetch(&q->n, 1, __ATOMIC_RELEASE);
    signal_not_full(q);
    return 1;
}

int wq_done_token(wq_t *q, unsigned long token) {
    const int cap = q->cap;
    for (int i = 0; i < cap; i++) {
        wqent_t *e = &q->e[i];
        if (__atomic_load_n(&e->state, __ATOMIC_ACQUIRE) != WQ_CLAIMED)
            continue;
        if (__atomic_load_n(&e->seq, __ATOMIC_ACQUIRE) != token)
            continue;
        return finish_slot(q, e);
    }
    return 0; /* 令牌无匹配的在执行条目：无效/重复完成/旧实例令牌 */
}

int wq_done(wq_t *q, int id) {
    const int cap = q->cap;

    for (;;) {
        /* FIFO 判据：同号的多个 CLAIMED 条目中，关闭 seq 最小（最早入队）
         * 的那一个。这是“只持有任务号”的旧接口在任务号重复时的确定规则；
         * 精确对账应使用 wq_done_token。 */
        int best = -1;
        unsigned long best_seq = 0;

        for (int i = 0; i < cap; i++) {
            wqent_t *e = &q->e[i];
            if (__atomic_load_n(&e->state, __ATOMIC_ACQUIRE) != WQ_CLAIMED)
                continue;
            if (__atomic_load_n(&e->id, __ATOMIC_ACQUIRE) != id)
                continue;
            unsigned long s = __atomic_load_n(&e->seq, __ATOMIC_ACQUIRE);
            if (best < 0 || s < best_seq) {
                best = i;
                best_seq = s;
            }
        }

        if (best < 0)
            return 0; /* 没有该号的在执行条目；重复 done 在此幂等返回 0 */

        if (finish_slot(q, &q->e[best]))
            return 1;
        /* 选中的条目被并发完成迁移，重新按最新状态选择 */
    }
}

int wq_len(const wq_t *q) {
    return __atomic_load_n(&q->n, __ATOMIC_ACQUIRE);
}

int wq_cap(const wq_t *q) {
    return q->cap;
}

long wq_rejected_count(const wq_t *q) {
    return __atomic_load_n(&q->rejected, __ATOMIC_RELAXED);
}

int wq_occupied_scan(const wq_t *q) {
    int used = 0;
    for (int i = 0; i < q->cap; i++) {
        if (__atomic_load_n(&q->e[i].state, __ATOMIC_ACQUIRE) != WQ_FREE)
            used++;
    }
    return used;
}
