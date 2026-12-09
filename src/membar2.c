#include "membar2.h"
void mb2_produce(mb2_t *m, int va, int vb) {
    /* 先写 b 再写 a，消费端按 a 先看来判就绪，中间没有屏障 */
    m->b = vb;
    m->a = va;
}
int mb2_consume(const mb2_t *m, int *va, int *vb) {
    if (m->a == 0) return 0;
    *va = m->a; *vb = m->b;
    return 1;
}
