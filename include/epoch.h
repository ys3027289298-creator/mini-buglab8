#include <stddef.h>
/* 纪元回收：每个线程报一个纪元，全局最小那个之前的对象可回收。 */
#define ER 4
typedef struct { unsigned ep[ER]; unsigned cur; } ep_t;
void ep_init(ep_t *e);
void ep_enter(ep_t *e, int t);
void ep_exit(ep_t *e, int t);
unsigned ep_min(const ep_t *e);
