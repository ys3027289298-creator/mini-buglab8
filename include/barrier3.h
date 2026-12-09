#include <stddef.h>
/* 屏障：到齐后放行，可重用。 */
typedef struct { int arrived; int total; int gen; } bar3_t;
void bar3_init(bar3_t *b, int total);
int  bar3_wait(bar3_t *b);
int  bar3_gen(const bar3_t *b);
