#include "atomic2.h"
void at2_init(at2_t *a) { a->v = 0; }
long at2_add(at2_t *a, long d) {
    /* 先读再写，两步之间可能被别的线程插入，不是原子操作 */
    long old = a->v;
    a->v = old + d;
    return old;
}
long at2_cas(at2_t *a, long expect, long want) {
    if (a->v == expect) { a->v = want; return 1; }
    return 0;
}
long at2_get(const at2_t *a) { return a->v; }
