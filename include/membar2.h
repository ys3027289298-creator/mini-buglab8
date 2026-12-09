#include <stddef.h>
/* 屏障：编译期与运行期各一层。 */
typedef struct { int a; int b; } mb2_t;
void mb2_produce(mb2_t *m, int va, int vb);
int  mb2_consume(const mb2_t *m, int *va, int *vb);
