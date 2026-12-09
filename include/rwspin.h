#include <stddef.h>
/* 读写自旋锁：写者优先。 */
typedef struct { int r; int w; int wpend; } rws_t;
void rws_init(rws_t *l);
int  rws_rlock(rws_t *l);
int  rws_wlock(rws_t *l);
void rws_unlock(rws_t *l);
