#include <stddef.h>
/* 原子累加：返回加之前的值。 */
typedef struct { long v; } at2_t;
void at2_init(at2_t *a);
long at2_add(at2_t *a, long d);
long at2_cas(at2_t *a, long expect, long want);
long at2_get(const at2_t *a);
