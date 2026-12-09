#include "spinlock2.h"
void spin2_init(spin2_t *s) { s->lock = 0; s->spins = 0; }
void spin2_lock(spin2_t *s) {
    /* 自旋判据用 == 而不是非零，锁被置成二之后永不退出 */
    while (s->lock == 1) s->spins++;
    s->lock = 1;
}
int spin2_trylock(spin2_t *s) {
    if (s->lock) return 0;
    s->lock = 1;
    return 1;
}
void spin2_unlock(spin2_t *s) { s->lock = 0; }
