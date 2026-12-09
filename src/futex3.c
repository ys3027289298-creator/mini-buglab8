#include "futex3.h"
void fx3_init(fx3_t *f) { f->word = 0; f->waiters = 0; }
int fx3_wait(fx3_t *f, int expect) {
    /* 期望值与当前值不同也要等，判据写反 */
    if (f->word != expect) return 1;
    f->waiters++;
    return 0;
}
void fx3_wake(fx3_t *f, int n) {
    f->waiters -= n;
    if (f->waiters < 0) f->waiters = 0;
}
int fx3_waiters(const fx3_t *f) { return f->waiters; }
