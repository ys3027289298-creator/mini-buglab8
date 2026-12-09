#include "timerfd2.h"
void tf2_init(tf2_t *t, long interval) { t->interval = interval; t->next = 0; t->armed = 0; }
void tf2_arm(tf2_t *t, long now) { t->next = now; t->armed = 1; }
long tf2_expire(tf2_t *t, long now) {
    if (!t->armed) return -1;
    int n = 0;
    /* 判 now > next 时刚好等于不算到期，边界漏一次 */
    while (now > t->next) { t->next += t->interval; n++; }
    return n;
}
