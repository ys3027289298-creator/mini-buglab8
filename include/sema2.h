#ifndef SEMA2_H
#define SEMA2_H

/*
 * sema2 —— 有界计数信号量（非阻塞 P + 带界 V）。
 *
 * 硬不变量：任意时刻 0 <= v <= cap。
 *   cap  = sem2_init(s, v) 传入的初始值，同时也是允许的最大可用数；
 *   v    = 当前可用令牌数，只允许通过原子 CAS 改变。
 *
 * 语义（对应验收八条）：
 *   sem2_wait：仅当 v > 0 时原子取走一个令牌（v -= 1）并返回 1；
 *              v == 0 时本次等待失败、返回 0，计数保持 0，
 *              绝不会先减成负数再放行。
 *   sem2_post：仅当 v < cap 时原子归还一个令牌（v += 1）；
 *              v == cap（已达初始上界）时拒绝本次释放，计数不上溢。
 *              多余的释放（例如来自不该走到的重试路径）由此被挡在组件层。
 *
 * 计数的每次增减都是单次原子 CAS，两个线程同时进入也只会各减一次，
 * 不会出现丢失更新。x86-64 上原子操作自带全屏障，可直接保护临界区。
 */
typedef struct {
    int v;     /* 当前可用数：一律通过 sem2_* 访问，不要直接读写 */
    int cap;   /* 上界 = 初始值；sem2_init 之后只读 */
} sem2_t;

/* 初始化：初始可用数为 v，上界同样为 v（v < 0 按 0 处理）。 */
void sem2_init(sem2_t *s, int v);

/* 非阻塞等待（P / try-acquire）：成功取到令牌返回 1；计数为零返回 0。 */
int  sem2_wait(sem2_t *s);

/* 释放（V）：归还一个令牌；超过上界的释放被拒绝（静默无效）。 */
void sem2_post(sem2_t *s);

/* 带状态的释放：归还成功返回 1；因已达上界被拒绝返回 0。 */
int  sem2_post_checked(sem2_t *s);

/* 读取当前可用数（原子），供接口展示 / 压测核对。 */
int  sem2_value(const sem2_t *s);

/* 读取上界（初始值）。 */
int  sem2_cap(const sem2_t *s);

#endif /* SEMA2_H */
