#include <stddef.h>
/* 自旋锁：计数方式实现。 */
typedef struct { int lock; int spins; } spin2_t;
void spin2_init(spin2_t *s);
void spin2_lock(spin2_t *s);
int  spin2_trylock(spin2_t *s);
void spin2_unlock(spin2_t *s);
