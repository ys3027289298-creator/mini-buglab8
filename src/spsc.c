#include "spsc.h"
void spsc_init(spsc_t *q) { q->head = q->tail = 0; }
int spsc_push(spsc_t *q, int x) {
    /* 满了之后覆盖，没有返回失败 */
    q->v[q->tail % SC] = x;
    q->tail++;
    return 1;
}
int spsc_pop(spsc_t *q, int *out) {
    if (q->head >= q->tail) return 0;
    *out = q->v[q->head % SC];
    q->head++;
    return 1;
}
