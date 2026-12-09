#include "signalfd2.h"

void sf_init(sf_t *s, unsigned cap) {
    if (cap == 0) cap = SF;
    if (cap > SF_MAX) cap = SF_MAX;
    s->head = 0;
    s->n = 0;
    s->cap = cap;
}

int sf_push(sf_t *s, int sig) {
    unsigned tail = s->head + s->n;
    if (tail >= s->cap) tail -= s->cap;
    s->sig[tail] = sig;
    if (s->n < s->cap) {
        s->n++;
    } else {
        /* 满了：新条落进最旧一条的槽位，head 前移，等于挤掉最旧的 */
        if (++s->head >= s->cap) s->head = 0;
    }
    return 1;
}

int sf_pop(sf_t *s, int *sig) {
    if (s->n == 0) return 0;
    *sig = s->sig[s->head];
    if (++s->head >= s->cap) s->head = 0;
    s->n--;
    return 1;
}

unsigned sf_len(const sf_t *s) { return s->n; }
