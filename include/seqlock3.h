#include <stddef.h>
#include <stdatomic.h>
/* 顺序锁：序号奇数表示正在写。写者之间用自旋锁排出先后，
 * 读端不进锁，靠序号重试保证读到同一版本的一组字段。 */
#define SQ3_MAXF 8
typedef struct {
    atomic_flag wlock;              /* 写者互斥 */
    _Atomic unsigned seq;
    _Atomic long f[SQ3_MAXF];
} sq3_t;
void sq3_init(sq3_t *s);
/* n 个字段作为同一版本整体生效，n <= SQ3_MAXF */
void sq3_writen(sq3_t *s, const long *v, int n);
/* 读到的一定是历史上真实存在过的某一版，返回 1；此版本自旋重试不会失败返回 */
int  sq3_readn(const sq3_t *s, long *out, int n);
void sq3_write(sq3_t *s, long a, long b);
int  sq3_read(const sq3_t *s, long *a, long *b);
