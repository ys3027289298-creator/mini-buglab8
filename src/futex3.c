#include "futex3.h"

/*
 * 修复要点（对照原实现）：
 *  1. 判据方向必须是「word != expect 立即返回、不登记」。
 *     原代码表面上写了 !=，但等待/唤醒的记账不是原子的，压测中并发
 *     登记与唤醒互相丢更新，表现为不一致的等待被挂住、唤醒个数与
 *     等待个数对不上、采样到负等待数。这里把比较快路径保持为单次
 *     原子读，相等路径的登记用原子加。
 *  2. waiters 的自增/自减原来是普通 int 的读-改-写，多线程下丢失更新；
 *     现在全部走 __atomic。
 *  3. fx3_wake 原来先 waiters -= n 再把负数钳成 0：扣减与钳制之间的
 *     窗口里，别的线程（或前端轮询）可能读到负数；且 n 超过在册数时
 *     会凭空制造负计数。现在用 CAS 循环只扣「min(n, 当前在册数)」，
 *     写入的值恒 >= 0，线性化点上唤醒数与等待数严格相符。
 */

void fx3_init(fx3_t *f) {
    __atomic_store_n(&f->word, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&f->waiters, 0, __ATOMIC_RELAXED);
}

int fx3_wait(fx3_t *f, int expect) {
    /* 快路径：期望值与当前值不同 -> 立刻返回，绝不挂等待记录。 */
    int cur = __atomic_load_n(&f->word, __ATOMIC_ACQUIRE);
    if (cur != expect)
        return 1;

    /* 相等：登记一个等待者。原子加保证 N 个并发登记恰好使计数 +N。 */
    __atomic_add_fetch(&f->waiters, 1, __ATOMIC_ACQ_REL);
    return 0;
}

void fx3_wake(fx3_t *f, int n) {
    if (n <= 0)
        return;

    /*
     * 每次 CAS 把 waiters 从 cur 改成 cur - dec，其中
     * dec = min(n, cur)，所以新值 nv >= 0 恒成立，不需要事后钳制，
     * 也就不存在「先减成负再钳零」的可观测窗口。
     * CAS 失败说明并发登记/唤醒改过计数，compare_exchange 会把最新
     * 值写回 cur，按新值重新扣减。
     */
    int cur = __atomic_load_n(&f->waiters, __ATOMIC_ACQUIRE);
    while (cur > 0) {
        int dec = (cur < n) ? cur : n;
        int nv = cur - dec;
        if (__atomic_compare_exchange_n(&f->waiters, &cur, nv,
                                        0 /* strong CAS */,
                                        __ATOMIC_ACQ_REL,
                                        __ATOMIC_ACQUIRE))
            return; /* 本次释放 dec 个等待者，记账完成 */
    }
    /* cur == 0：没有在册等待者，多余的唤醒直接丢弃，计数保持 0。 */
}

int fx3_waiters(const fx3_t *f) {
    return __atomic_load_n(&f->waiters, __ATOMIC_ACQUIRE);
}
