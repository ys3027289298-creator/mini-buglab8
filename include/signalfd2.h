#include <stddef.h>
/* 信号转 fd：把收到的信号排进队列。 */
#define SF 8
typedef struct { int sig[SF]; int n; } sf_t;
void sf_init(sf_t *s);
int  sf_push(sf_t *s, int sig);
int  sf_pop(sf_t *s, int *sig);
