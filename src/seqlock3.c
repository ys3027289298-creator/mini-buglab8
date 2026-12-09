#include "seqlock3.h"
void sq3_init(sq3_t *s) { s->seq = 0; s->a = s->b = 0; }
void sq3_write(sq3_t *s, long a, long b) {
    s->seq++;
    s->a = a;
    /* 两个字段之间没有保证读端看不到中间态，序号也没在结束时加一 */
    s->b = b;
}
int sq3_read(sq3_t *s, long *a, long *b) {
    unsigned before = s->seq;
    if (before & 1u) return 0;
    *a = s->a; *b = s->b;
    return s->seq == before;
}
