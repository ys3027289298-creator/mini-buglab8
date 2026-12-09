#include <stddef.h>
#include <stdatomic.h>
/* 读写锁：读共享，写独占，写者优先。
 * 有写者持锁或排队时新读者在门外等，写者不被读者流饿死；
 * 写者离开后门口读者全部放行。
 * state 布局：bit31 写者持锁，bits30..16 排队写者数，bits15..0 持锁读者数。
 * 检查与登记合并在一次 CAS 里，不存在“查完又被挤进人”的窗口。 */
typedef struct { atomic_uint state; } rw2_t;
void rw2_init(rw2_t *l);
int  rw2_rlock(rw2_t *l);
int  rw2_runlock(rw2_t *l);
int  rw2_wlock(rw2_t *l);
int  rw2_wunlock(rw2_t *l);
static inline int rw2_readers(const rw2_t *l) { return (int)(atomic_load(&l->state) & 0xffffu); }
static inline int rw2_writer(const rw2_t *l)  { return (int)(atomic_load(&l->state) >> 31); }
static inline int rw2_wwait(const rw2_t *l)   { return (int)((atomic_load(&l->state) >> 16) & 0x7fffu); }
