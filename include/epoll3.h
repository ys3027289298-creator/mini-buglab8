#include <stddef.h>
/* 事件循环：注册、就绪、派发。 */
#define EP3 8
typedef struct { int fd; unsigned events; int ready; } ep3ent_t;
typedef struct { ep3ent_t e[EP3]; int n; } ep3_t;
void ep3_init(ep3_t *e);
int  ep3_add(ep3_t *e, int fd, unsigned events);
int  ep3_ready(ep3_t *e, int *fds, int cap);
