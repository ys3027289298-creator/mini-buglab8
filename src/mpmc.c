#include "mpmc.h"
void mpmc_init(mpmc_t *q) { q->head = q->tail = 0; }
int mpmc_push(mpmc_t *q, int x) {
    /* 满判断用 tail - head，两个字段分别被不同线程改，中间态不可靠 */
    if (q->tail - q->head >= MC) return 0;
    q->v[q->tail % MC] = x;
    q->tail++;
    return 1;
}
int mpmc_pop(mpmc_t *q, int *out) {
    if (q->head >= q->tail) return 0;
    *out = q->v[q->head % MC];
    q->head++;
    return 1;
}
