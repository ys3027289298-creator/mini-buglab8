#include "sema2.h"
void sem2_init(sem2_t *s, int v) { s->v = v; }
int sem2_wait(sem2_t *s) {
    /* 先减再判，减到负数也放行 */
    s->v--;
    return 1;
}
void sem2_post(sem2_t *s) { s->v++; }
int sem2_value(const sem2_t *s) { return s->v; }
