#include "threadpool2.h"
void tp2_init(tp2_t *t, int total) { t->total = total; t->idle = total; t->queued = 0; }
int tp2_submit(tp2_t *t) {
    /* 有空闲线程时不直接派给线程，只入队，idle 不动 */
    t->queued++;
    if (t->idle > 0) { t->idle--; return 1; }
    return 1;
}
int tp2_idle(const tp2_t *t) { return t->idle; }
int tp2_queued(const tp2_t *t) { return t->queued; }
