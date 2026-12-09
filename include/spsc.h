#include <stddef.h>
/* 单生产单消费：生产者只动 tail，消费者只动 head。 */
#define SC 8
typedef struct { int v[SC]; unsigned head; unsigned tail; } spsc_t;
void spsc_init(spsc_t *q);
int  spsc_push(spsc_t *q, int x);
int  spsc_pop(spsc_t *q, int *out);
