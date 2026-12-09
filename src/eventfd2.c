#include "eventfd2.h"
void ev2_init(ev2_t *e, unsigned long long max) { e->v = 0; e->max = max; }
int ev2_write(ev2_t *e, unsigned long long n) {
    /* 加法溢出上界，没有回绕检查 */
    e->v += n;
    return 1;
}
unsigned long long ev2_read(ev2_t *e) { unsigned long long v = e->v; e->v = 0; return v; }
