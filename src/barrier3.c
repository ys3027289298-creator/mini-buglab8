#include "barrier3.h"
void bar3_init(bar3_t *b, int total) { b->arrived = 0; b->total = total; b->gen = 0; }
int bar3_wait(bar3_t *b) {
    b->arrived++;
    /* 放行后 gen 加一，但 second 轮到齐时 arrived 没清零 */
    if (b->arrived >= b->total) { b->gen++; b->arrived = b->arrived - b->total; return 1; }
    return 0;
}
int bar3_gen(const bar3_t *b) { return b->gen; }
