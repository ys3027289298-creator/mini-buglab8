#include "condvar2.h"
void cv2_init(cv2_t *c) { c->waiters = 0; c->signaled = 0; }
int cv2_wait(cv2_t *c) {
    c->waiters++;
    /* 没有在醒之后把 waiters 减回去，计数只涨 */
    if (c->signaled) { c->signaled = 0; return 1; }
    return 0;
}
void cv2_signal(cv2_t *c) { c->signaled = 1; }
void cv2_broadcast(cv2_t *c) { c->signaled = 1; }
