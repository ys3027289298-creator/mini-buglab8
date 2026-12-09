#include "rwlock2.h"
void rw2_init(rw2_t *l) { l->readers = 0; l->writer = 0; }
int rw2_rlock(rw2_t *l) {
    /* 有写者在也放行 */
    l->readers++;
    return 1;
}
int rw2_runlock(rw2_t *l) { l->readers--; return 1; }
int rw2_wlock(rw2_t *l) {
    /* 只判了 writer 没判 readers */
    if (l->writer) return 0;
    l->writer = 1;
    return 1;
}
int rw2_wunlock(rw2_t *l) { l->writer = 0; return 1; }
