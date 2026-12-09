#include <stddef.h>
/* 多生产者多消费者队列：按序号与位置比较。 */
#define MC 8
typedef struct { int v[MC]; unsigned head; unsigned tail; } mpmc_t;
void mpmc_init(mpmc_t *q);
int  mpmc_push(mpmc_t *q, int x);
int  mpmc_pop(mpmc_t *q, int *out);
