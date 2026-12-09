#include "futex3.h"

/*
 * 原实现的两处缺陷（任务报告中的现象）：
 *  1. 判据方向虽然写成了 != 早返回，但 waiters 的自增/自减是普通 int
 *     的读-改-写，多线程下互相丢更新；并发压测时登记与唤醒错配，
 *     表现为「期望值与当前值不一致的等待也被挂住」、唤醒个数与等待
 *     个数对不上。
 *  2. fx3_wake 先 waiters -= n 再把负数钳成 0：扣减与钳制之间存在
 *     可观测的负计数窗口（前端轮询/密集采样会读到负数），且 n 超过
 *     在册数时会凭空制造负计数。
 *
 * 修复：word 判据走单次原子读；相等路径用原子加登记；wake 用 CAS
 * 循环只扣 min(n, 当前在册数)，写入值恒 >= 0，线性化点上唤醒数与
 * 等待数严格相符。
 */

void fx3_init(fx3_t *f) {
    __atomic_store_n(&f->word, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&f->waiters, 0, __ATOMIC_RELAXED);
}

int fx3_wait(fx3_t *f, int expect) {
    /* 快路径：期望值与当前值不同 -> 立刻返回 1，绝不写等待表。
       报告复现场景 word=5、expect=0 恒走此分支。 */
    int word = __atomic_load_n(&f->word, __ATOMIC_ACQUIRE);
    if (word != expect)
        return 1;

    /* 相等才挂上：原子 +1，N 个并发登记恰好使计数 +N，不丢更新。
       返回 0 与头文件约定一致：已登记、等待唤醒。 */
    __atomic_add_fetch(&f->waiters, 1, __ATOMIC_ACQ_REL);
    return 0;
}

void fx3_wake(fx3_t *f, int n) {
    if (n <= 0)
        return;

    /*
     * 每次 CAS 把 waiters 从 cur 改成 cur - dec，
     * dec = min(n, cur)，所以新值 nv >= 0 恒成立；不需要事后钳制，
     * 也就不存在「先减成负再钳零」的可观测窗口。
     * CAS 失败说明并发登记/唤醒改过计数，compare_exchange 会把最新
     * 值写回 cur，按新值重新扣减。cur == 0 时没有在册等待者，
     * 多余的唤醒直接丢弃，计数保持 0。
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
}

int fx3_waiters(const fx3_t *f) {
    return __atomic_load_n(&f->waiters, __ATOMIC_ACQUIRE);
}
