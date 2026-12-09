#include <stddef.h>
#include <stdatomic.h>
/* 事件计数器：写加、读清零。
 * v 必须是原子量：读写会并发访问它，普通读改写会丢更新。
 * max 在初始化后只读，无需原子。 */
typedef struct {
    _Atomic unsigned long long v;
    unsigned long long max;
} ev2_t;
void ev2_init(ev2_t *e, unsigned long long max);
/* 成功返回 1；加上 n 会超过 max 时拒绝写入并返回 0。 */
int  ev2_write(ev2_t *e, unsigned long long n);
/* 原子地取走当前值并清零。 */
unsigned long long ev2_read(ev2_t *e);
