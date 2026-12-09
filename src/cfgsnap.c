#include "cfgsnap.h"

void cfgsnap_init(cfgsnap_t *s, int nfields) {
    sq4_init(&s->lock);
    s->nfields = nfields;
    for (int i = 0; i < CFG_MAX_FIELDS; i++)
        atomic_init(&s->field[i], (int64_t)i);
}

uint64_t cfgsnap_update(cfgsnap_t *s, const int64_t *fields) {
    uint64_t ver;
    sq4_write_begin(&s->lock);
    for (int i = 0; i < s->nfields; i++)
        atomic_store_explicit(&s->field[i], fields[i], memory_order_relaxed);
    ver = sq4_next_version(&s->lock);
    sq4_write_end(&s->lock);
    return ver;
}

uint64_t cfgsnap_snapshot(cfgsnap_t *s, int64_t *out) {
    uint64_t v;
    do {
        v = sq4_read_begin(&s->lock);
        for (int i = 0; i < s->nfields; i++)
            out[i] = atomic_load_explicit(&s->field[i], memory_order_relaxed);
    } while (!sq4_read_retry(&s->lock, v));
    return v / 2;
}

uint64_t cfgsnap_version(const cfgsnap_t *s) {
    return sq4_version(&s->lock);
}
