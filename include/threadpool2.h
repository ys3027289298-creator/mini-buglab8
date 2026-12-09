#include <stddef.h>
/* 线程池：任务计数与空闲线程数。 */
typedef struct { int idle; int total; int queued; } tp2_t;
void tp2_init(tp2_t *t, int total);
int  tp2_submit(tp2_t *t);
int  tp2_idle(const tp2_t *t);
int  tp2_queued(const tp2_t *t);
