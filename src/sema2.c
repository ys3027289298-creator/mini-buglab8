#include "sema2.h"

/*
 * 修复要点（对照原实现的三处缺陷）：
 *  1. 原 sem2_wait 先 s->v-- 再无条件 return 1 —— 计数到零后会减成负数并放行，
 *     连续超量等待全部进入临界区。现在“判 >0”与“减一”合并进同一次 CAS：
 *     CAS 只可能把一个正数 x 改成 x-1，零计数时直接失败，负数在任何时刻都不出现。
 *  2. 原 sem2_post 无条件 s->v++，没有上界 —— 重试路径多调几次就超过初始值，
 *     随后放出一百多个等待。现在以 init 给定的 cap 为硬上界，满则拒绝。
 *  3. 原计数是普通 int 的非原子读-改-写，两个线程同时减会丢一次更新，
 *     可用数永久少一。现在全部使用 __atomic 操作 + CAS 循环，增减不丢失。
 */

void sem2_init(sem2_t *s, int v) {
    if (v < 0)
        v = 0;
    s->cap = v;
    /* 初始时令牌池是满的：当前可用数 == 初始值 == 上界。 */
    __atomic_store_n(&s->v, v, __ATOMIC_RELAXED);
}

int sem2_wait(sem2_t *s) {
    int cur = __atomic_load_n(&s->v, __ATOMIC_ACQUIRE);

    /* 循环里只在观测到 cur > 0 时尝试 CAS；CAS 失败说明期间被别的线程
     * 改动过，compare_exchange 会把最新值写回 cur，按新值重新判定。 */
    while (cur > 0) {
        if (__atomic_compare_exchange_n(&s->v, &cur, cur - 1, 0 /* strong */,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    }
    /* cur == 0：没有令牌，本次等待失败（调用方应据此拒绝/重试）。 */
    return 0;
}

int sem2_post_checked(sem2_t *s) {
    int cur = __atomic_load_n(&s->v, __ATOMIC_ACQUIRE);

    /* 只有 cur < cap 时才归还；CAS 成功保证线性化点上 v == cur < cap，
     * 因而 cur + 1 <= cap，计数永远不会超过初始值。 */
    while (cur < s->cap) {
        if (__atomic_compare_exchange_n(&s->v, &cur, cur + 1, 0 /* strong */,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 1;
    }
    /* cur == cap：释放过剩（例如重试路径重复释放），拒绝且不改动计数。 */
    return 0;
}

void sem2_post(sem2_t *s) {
    (void)sem2_post_checked(s);
}

int sem2_value(const sem2_t *s) {
    return __atomic_load_n(&s->v, __ATOMIC_ACQUIRE);
}

int sem2_cap(const sem2_t *s) {
    return s->cap;
}
