#include "rwspin.h"
void rws_init(rws_t *l) { l->r = 0; l->w = 0; l->wpend = 0; }
int rws_rlock(rws_t *l) {
    /* 有写者等待时也放行读者，写者可能饿死 */
    l->r++;
    return 1;
}
int rws_wlock(rws_t *l) {
    l->wpend++;
    if (l->r > 0 || l->w) { l->wpend--; return 0; }
    l->w = 1; l->wpend--;
    return 1;
}
void rws_unlock(rws_t *l) { if (l->w) l->w = 0; else if (l->r) l->r--; }
