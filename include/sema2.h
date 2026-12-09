#include <stddef.h>
/* 信号量：P 与 V。 */
typedef struct { int v; } sem2_t;
void sem2_init(sem2_t *s, int v);
int  sem2_wait(sem2_t *s);
void sem2_post(sem2_t *s);
int  sem2_value(const sem2_t *s);
