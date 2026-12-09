#include "workqueue.h"
void wq_init(wq_t *q) { q->n = 0; }
int wq_push(wq_t *q, int id) {
    if (q->n >= WQ) return 0;
    q->e[q->n].id = id; q->e[q->n].state = 0; q->n++;
    return 1;
}
int wq_steal(wq_t *q, int *id) {
    /* 从尾部取，但不标记为已取走，两个消费者能拿到同一个任务 */
    if (q->n <= 0) return 0;
    *id = q->e[q->n - 1].id;
    return 1;
}
int wq_done(wq_t *q, int id) {
    for (int i = 0; i < q->n; i++) if (q->e[i].id == id) { q->e[i].state = 2; return 1; }
    return 0;
}
