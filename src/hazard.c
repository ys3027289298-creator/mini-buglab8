#include "hazard.h"
void hz_init(hz_t *h) { for (int i = 0; i < HZ; i++) h->ptr[i] = 0; h->n = 0; }
int hz_set(hz_t *h, void *p) {
    if (h->n >= HZ) return 0;
    h->ptr[h->n] = p;
    /* 没有返回槽号，调用方无法清自己那个槽 */
    return 1;
}
void hz_clear(hz_t *h, int slot) { if (slot >= 0 && slot < HZ) h->ptr[slot] = 0; }
int hz_busy(const hz_t *h, void *p) {
    for (int i = 0; i < HZ; i++) if (h->ptr[i] == p) return 1;
    return 0;
}
