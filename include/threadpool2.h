#ifndef THREADPOOL2_H
#define THREADPOOL2_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

/* 线程池：任务计数与空闲线程数。
 *
 * 计数模型（与真实线程池的生命周期一一对应）：
 *   total  : 工作线程数，进程启动 / 建池时由配置（池表）给定，运行期不变；
 *   idle   : 当前没有任务、正在等活的工作线程数，必须恒等于真实空闲线程数；
 *   queued : 已入队但还没有 worker 接走的任务数，受 qcap 上界约束。
 *
 * 一次提交 tp2_submit：
 *   - 若 idle > 0：任务直接交给一个空闲 worker，idle 减 1（任务转为 running）；
 *   - 否则若 queued < qcap：任务进入队列，queued 加 1；
 *   - 否则队列已满：拒绝，返回 0，rejected 加 1。
 * 一个 worker 做完一个任务后调用 tp2_complete：
 *   - 队列非空：立刻接走一个排队任务，queued 减 1，worker 仍忙，idle 不变；
 *   - 队列空：该 worker 回到空闲，idle 加 1。
 *
 * idle 与 queued 打包在同一个原子字里，提交决策与状态更新是一次
 * 线性化的 CAS，因此任意时刻 tp2_idle()/tp2_queued() 都与状态机一致，
 * 多生产者 / 多消费者并发下也不会丢更新或重复计数。
 */

#define TP2_QCAP_DEFAULT 1024 /* 默认队列上限；tp2_init 沿用 */

typedef struct tp2_t {
    _Atomic uint64_t word;    /* 低 32 位 = idle，高 32 位 = queued */
    int total;                 /* 工作线程数（建池配置，不变） */
    int qcap;                  /* 队列上限；0 表示不排队、只做直接派发 */
    _Atomic long long accepted;  /* 累计被接受的提交数 */
    _Atomic long long rejected;  /* 累计被拒绝的提交数 */
    _Atomic long long completed;  /* 累计完成的任务数 */
} tp2_t;

/* 建池：total 个工作线程，队列用默认上限 TP2_QCAP_DEFAULT。 */
void tp2_init(tp2_t *t, int total);

/* 建池并显式指定队列上限（qcap=0 时 idle 归零后新任务一律拒绝）。 */
void tp2_init_cap(tp2_t *t, int total, int qcap);

/* 提交一个任务。返回 1 表示已接受（直接派发或入队），0 表示池满被拒。 */
int  tp2_submit(tp2_t *t);

/* worker 完成一个任务后调用，驱动 idle/queued 的回收与交接。 */
void tp2_complete(tp2_t *t);

/* 按接口读取的实时计数（前端 / 监控用）。 */
int  tp2_idle(const tp2_t *t);
int  tp2_queued(const tp2_t *t);

/* 累计统计。 */
long long tp2_accepted(const tp2_t *t);
long long tp2_rejected(const tp2_t *t);
long long tp2_completed(const tp2_t *t);

#endif /* THREADPOOL2_H */
