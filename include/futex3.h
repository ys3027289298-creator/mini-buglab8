#ifndef FUTEX3_H
#define FUTEX3_H

/*
 * futex3 —— 按「期望值 / 当前值」协调的等待-唤醒（服务端任务协调路径的
 * 等待表模型）。
 *
 * 语义（对应验收八条）：
 *   fx3_wait(f, expect)：
 *     - 若 f->word != expect（期望值与当前值不一致），说明等待条件已经
 *       满足/无需等待，立即返回 1，不登记等待记录、不增加等待数；
 *     - 若 f->word == expect（两者相等），把本次等待挂到等待表：
 *       等待数原子 +1，返回 0，表示「已挂上，等待 fx3_wake 唤醒」。
 *   fx3_wake(f, n)：唤醒至多 n 个在册等待者，按实际在册数原子扣减等待数；
 *     CAS 循环保证并发登记/唤醒下计数不丢失更新，且在任何时刻都 >= 0。
 *   fx3_waiters(f)：读取当前等待线程（等待记录）数，供前端接口展示。
 *
 * 计数全部使用 GCC __atomic 内建做原子读-改-写；结构体布局保持
 * { int word; int waiters; } 不变，调用方可直接置 f->word。
 * 本组件是无锁的快速记账模型：wait/wake 均为 O(1)、无系统调用，
 * 单次操作纯内存成本在纳秒级。
 */
typedef struct {
    int word;     /* 当前值：等待判据；初始化后由协调路径更新 */
    int waiters;  /* 当前在册等待数：一律通过 fx3_* 访问 */
} fx3_t;

/* 初始化：当前值清零，等待数清零。 */
void fx3_init(fx3_t *f);

/*
 * 等待：expect 为调用方持有的期望值。
 * 返回 1：word != expect，条件已不匹配，立即返回且未挂起；
 * 返回 0：word == expect，已登记为等待者，等待被 fx3_wake 释放。
 */
int  fx3_wait(fx3_t *f, int expect);

/* 唤醒至多 n 个等待者（n <= 0 为空操作）；等待数按实际唤醒数精确扣减。 */
void fx3_wake(fx3_t *f, int n);

/* 当前等待数（原子读取，任何时刻 >= 0）。 */
int  fx3_waiters(const fx3_t *f);

#endif /* FUTEX3_H */
