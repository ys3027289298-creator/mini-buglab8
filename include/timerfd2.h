#include <stddef.h>
/* 定时器 fd：按间隔叠加，取下次到期时间。 */
typedef struct { long next; long interval; int armed; } tf2_t;
void tf2_init(tf2_t *t, long interval);
void tf2_arm(tf2_t *t, long now);
long tf2_expire(tf2_t *t, long now);
