#ifndef SPINLOCK2_H
#define SPINLOCK2_H
#include <stddef.h>
#include <stdatomic.h>
/*
 * 自旋锁：0=空闲，1=持有。锁值在任何竞争下只允许落在 {0,1}，
 * 越界值（例如 2）一律被拒绝并返回 SPIN2_INVAL，绝不在越界值上自旋。
 * 同一线程重复加锁返回 SPIN2_DEADLK，不会自锁死。
 */
typedef struct {
    atomic_int   lock;   /* 只取 0/1，其它值视为损坏 */
    atomic_int   spins;  /* 诊断计数：自旋等待的次数 */
    atomic_int   owner;  /* 持锁线程 tid，0 表示无主 */
} spin2_t;

#define SPIN2_OK      0
#define SPIN2_INVAL  (-11)   /* 锁值越界/结构损坏 */
#define SPIN2_DEADLK (-35)   /* 同一线程重复拿同一把锁 */

void spin2_init(spin2_t *s);
int  spin2_reset(spin2_t *s);                 /* 出错分支走完后的恢复：锁重新可拿 */
int  spin2_lock(spin2_t *s);                  /* 0 成功；SPIN2_INVAL/SPIN2_DEADLK 拒绝 */
int  spin2_trylock(spin2_t *s);               /* 1 拿到；0 被占用；负值拒绝 */
int  spin2_unlock(spin2_t *s);                /* 0 成功；SPIN2_INVAL 未持锁或越界 */
#endif
