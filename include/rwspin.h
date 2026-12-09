#ifndef RWS_H
#define RWS_H

#include <stdatomic.h>

/*
 * 读写自旋锁（writer-preference，写者优先）。
 *
 * 缺陷版本里读者无条件 l->r++、写者只试探一次，且所有字段都是普通 int：
 * 持续读者流会让写者永远排不上（饿死），多线程下还有数据竞争。
 *
 * 修复把全部状态打包进一个 atomic_uint，“检查门口状态 + 登记自己”
 * 合并在同一次 CAS 里完成，不存在“刚看完没有写者、转眼写者挂号”的窗口：
 *
 *   bit 31        RWS_WACTIVE   写者持锁（独占）
 *   bits 22..30   WPEND 计数    已挂号等待的写者数（单位 RWS_WPEND_UNIT）
 *   bits  0..21   RCOUNT        在册读者数（读共享）
 *
 * 协议要点（对应题面八条验收）：
 *  - rws_rlock：只要 WACTIVE 置位或 WPEND 非零（有写者持锁/排队），
 *    新读者就在门外自旋；否则一次 CAS 把读者数 +1。
 *    => 写者等待期间新读者进不来；写者进入后新读者也要等。
 *  - rws_wlock：先用 CAS 登记一个 WPEND 单位“挂号”（带 511 容量背压），
 *    从这一刻起所有新读者被挡；再自旋等 WACTIVE=0 且 RCOUNT=0（在册读者
 *    排空）；最后一次 CAS 把自己的 WPEND 单位换成 WACTIVE——挂号与置位
 *    同一次 CAS，读者插不进来，读写绝不并发。
 *  - rws_unlock：按当前状态判定模式：WACTIVE 置位则清写者位，
 *    否则读者数 -1。单个解锁入口同时服务读/写释放。
 *
 * 写者不会被连续读者流饿死：第一个写者挂号后读者入口即关，
 * 已在临界区的读者最多走完当前这一段，写者等待时长有界（验收 <200ms）。
 *
 * 本锁用于服务端配置路径：配置读走 rlock（可并发），配置发布/锁表
 * 落库走 wlock（独占）；rws_snapshot()/访问器给前端接口与定时汇总
 * 提供当前持有者与排队情况。
 */

#define RWS_WACTIVE       0x80000000u /* bit31：写者持锁 */
#define RWS_RCOUNT_MASK   0x003fffffu /* bits0..21：在册读者数（<=4194303） */
#define RWS_WPEND_SHIFT   22
#define RWS_WPEND_UNIT    (1u << RWS_WPEND_SHIFT)        /* 一个排队写者 */
#define RWS_WPEND_MASK     (0x1ffu << RWS_WPEND_SHIFT)    /* bits22..30：排队写者数 */
#define RWS_BLOCKED_READ  (RWS_WACTIVE | RWS_WPEND_MASK)  /* 读者进门条件：必须为 0 */
#define RWS_DRAIN_MASK    (RWS_WACTIVE | RWS_RCOUNT_MASK)/* 写者进门条件：必须为 0 */

/*
 * 位域容量背压（防止计数溢出后别名到相邻位）：
 *  - 读者字段最多 2^22-1 个在册读登记；达到上限的新读者在门口等有读者退出。
 *  - 排队写者字段最多 511 个单位；第 512 个写者在挂号 CAS 处等已有写者
 *    认领（认领即摘一个 WPEND 单位）腾出名额，而不是盲目加法把 WPEND
 *    进位成 WACTIVE。题面并发包络（读者<=64、混合 4 线程）远低于此。
 */
#define RWS_RCOUNT_LIMIT  RWS_RCOUNT_MASK
#define RWS_WPEND_LIMIT   0x1ffu

typedef struct {
    atomic_uint state;
} rws_t;

void rws_init(rws_t *l);
int  rws_rlock(rws_t *l);   /* 阻塞获取读锁，成功返回 1 */
int  rws_wlock(rws_t *l);   /* 阻塞获取写锁（写者优先），成功返回 1 */
void rws_unlock(rws_t *l);  /* 释放当前线程持有的读锁或写锁 */

/*
 * 使用契约（非所有权锁，与 pthread 读写锁一致）：
 *  - rws_unlock 必须由“同一线程”对“自己一次成功的 rws_rlock/rws_wlock”
 *    配对调用；支持同线程嵌套读（按次数配对解锁即可）。
 *  - 不支持跨线程解锁、重复解锁、读/写解锁错配——否则单字状态无法判别
 *    真实持有者。需要归属跟踪的场景应在外层加线程/请求令牌。
 */

/* ---- 观测接口：前端“当前持有者”展示与等待统计批量汇总 ---- */

static inline int rws_readers(const rws_t *l) {
    return (int)(atomic_load_explicit(&l->state, memory_order_acquire) & RWS_RCOUNT_MASK);
}
static inline int rws_writer_active(const rws_t *l) {
    return (int)((atomic_load_explicit(&l->state, memory_order_acquire) & RWS_WACTIVE) != 0);
}
static inline int rws_wpending(const rws_t *l) {
    return (int)((atomic_load_explicit(&l->state, memory_order_acquire) & RWS_WPEND_MASK)
                 >> RWS_WPEND_SHIFT);
}

typedef enum {
    RWS_MODE_FREE = 0,  /* 无人持有 */
    RWS_MODE_READ = 1,  /* 读者共享持有 */
    RWS_MODE_WRITE = 2  /* 写者独占持有 */
} rws_mode_t;

typedef struct {
    unsigned int state;     /* 原始打包状态，便于落锁表/调试 */
    int mode;               /* rws_mode_t */
    int readers;            /* 在册读者数 */
    int writer_active;      /* 写者是否持锁 */
    int wpending;           /* 排队写者数 */
} rws_snapshot_t;

void rws_snapshot(rws_t *l, rws_snapshot_t *out);

#endif /* RWS_H */
