#include <stddef.h>
/* 条件变量：等待者计数 + 唤醒。 */
typedef struct { int waiters; int signaled; } cv2_t;
void cv2_init(cv2_t *c);
int  cv2_wait(cv2_t *c);
void cv2_signal(cv2_t *c);
void cv2_broadcast(cv2_t *c);
