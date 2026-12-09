#include <stdio.h>
#include "workqueue.h"
int main(void) {
    wq_t q;
    wq_init(&q);
    wq_push(&q, 7);
    int a = -1, b = -1;
    wq_steal(&q, &a); wq_steal(&q, &b);
    printf("workqueue: stolen a=%d b=%d (same task twice)\n", a, b);
    return 0;
}
