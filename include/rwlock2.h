#include <stddef.h>
/* 读写锁：读共享，写独占。 */
typedef struct { int readers; int writer; } rw2_t;
void rw2_init(rw2_t *l);
int  rw2_rlock(rw2_t *l);
int  rw2_runlock(rw2_t *l);
int  rw2_wlock(rw2_t *l);
int  rw2_wunlock(rw2_t *l);
