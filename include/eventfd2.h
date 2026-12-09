#include <stddef.h>
/* 事件计数器：写加、读清零。 */
typedef struct { unsigned long long v; unsigned long long max; } ev2_t;
void ev2_init(ev2_t *e, unsigned long long max);
int  ev2_write(ev2_t *e, unsigned long long n);
unsigned long long ev2_read(ev2_t *e);
