#include <stddef.h>
/* 等待/唤醒：按地址与期望值。 */
typedef struct { int word; int waiters; } fx3_t;
void fx3_init(fx3_t *f);
int  fx3_wait(fx3_t *f, int expect);
void fx3_wake(fx3_t *f, int n);
int  fx3_waiters(const fx3_t *f);
