#ifndef FUTEX3_H
#define FUTEX3_H

#include <stddef.h>

/*
 * futex3 —— 按「期望值 / 当前值」协调的等待-唤醒（服务端任务协调路径的
 * 等待表模型，前端经接口读取 fx3_waiters 展示在线等待线程数）。
 *
 * 语义（对应八条验收目标）：
 *   fx3_wait(f, expect)：
 *     - f->word != expect（期望值与当前值不一致）：等待条件已经无需等待，
 *       立即返回 1，不登记等待记录、等待数不变；
 *     - f->word == expect（两者相等）：把本次等待挂入等待表，等待数
 *       原子 +1，返回 0 表示「已挂上，等待 fx3_wake 唤醒」。
 *   fx3_wake(f, n)：唤醒至多 n 个在册等待者，按 min(n, 在册数) 原子
 *     扣减；CAS 循环保证并发登记/唤醒下不丢更新，且等待数在任何时刻
 *     都 >= 0；超出在册数的唤醒直接丢弃。
 *   fx3_waiters(f)：原子读取当前等待记录数（任何时刻 >= 0）。
 *
 * 结构体布局保持 { int word; int waiters; } 不变，调用方可直接置 f->word。
 * 计数全部经 GCC __atomic 内建做原子读-改-写；本组件是无锁快速记账
 * 模型：wait/wake 均为 O(1)、无系统调用，单次纯内存成本为纳秒级。
 */
typedef struct {
    int word;     /* 当前值：等待判据；初始化后由协调路径更新 */
    int waiters;  /* 当前在册等待数：一律通过 fx3_* 访问 */
} fx3_t;

/* 初始化：当前值与等待数都清零。 */
void fx3_init(fx3_t *f);

/*
 * 等待：expect 为调用方持有的期望值。
 * 返回 1：word != expect，条件不匹配，立即返回且未挂起；
 * 返回 0：word == expect，已登记为等待者，等待 fx3_wake 释放。
 */
int  fx3_wait(fx3_t *f, int expect);

/* 唤醒至多 n 个等待者（n <= 0 为空操作），等待数按实际唤醒数精确扣减。 */
void fx3_wake(fx3_t *f, int n);

/* 当前等待数（原子读取）。 */
int  fx3_waiters(const fx3_t *f);

#endif /* FUTEX3_H */
