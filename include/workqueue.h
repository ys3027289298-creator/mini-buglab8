#include <stddef.h>
/* 工作队列：取任务、执行、标记完成。 */
#define WQ 16
typedef struct { int id; int state; } wqent_t;
typedef struct { wqent_t e[WQ]; int n; } wq_t;
void wq_init(wq_t *q);
int  wq_push(wq_t *q, int id);
int  wq_steal(wq_t *q, int *id);
int  wq_done(wq_t *q, int id);
