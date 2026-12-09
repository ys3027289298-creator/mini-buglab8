#include <stddef.h>
/* 顺序锁：序号奇数表示正在写。 */
typedef struct { unsigned seq; long a; long b; } sq3_t;
void sq3_init(sq3_t *s);
void sq3_write(sq3_t *s, long a, long b);
int  sq3_read(sq3_t *s, long *a, long *b);
