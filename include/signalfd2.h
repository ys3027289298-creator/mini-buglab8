#include <stddef.h>
/* 信号转 fd：把收到的信号排进队列。
 * 定容环形队列：满了之后挤掉最旧的一条，始终保留最新的 cap 条；
 * 读出顺序与发入顺序一致（FIFO）。push/pop 都是 O(1)，不搬数据。
 * 非线程安全：多线程或信号处理函数里用，调用方自己同步。 */
#define SF 8          /* 默认容量 */
#define SF_MAX 1024   /* 最大容量 */

typedef struct {
    int sig[SF_MAX];   /* 环形存储，只用前 cap 个槽位 */
    unsigned head;     /* 最旧一条的槽位下标 */
    unsigned n;        /* 当前条数 */
    unsigned cap;      /* 容量，1..SF_MAX */
} sf_t;

/* cap 超出 [1, SF_MAX] 时收敛到边界。 */
void sf_init(sf_t *s, unsigned cap);
/* 满时挤掉最旧的一条再入队，始终返回 1。 */
int  sf_push(sf_t *s, int sig);
/* 空时返回 0，否则读出最旧一条并返回 1，长度减一。 */
int  sf_pop(sf_t *s, int *sig);
/* 当前排了多少条。 */
unsigned sf_len(const sf_t *s);
