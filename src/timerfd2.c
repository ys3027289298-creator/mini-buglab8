#include "timerfd2.h"
void tf2_init(tf2_t *t, long interval) { t->interval = interval; t->next = 0; t->armed = 0; }
void tf2_arm(tf2_t *t, long now) { t->next = now; t->armed = 1; }
long tf2_expire(tf2_t *t, long now) {
    if (!t->armed) return -1;
    /* 非正间隔构不成周期序列，直接返回 0，避免 next 原地不动造成死循环。 */
    if (t->interval <= 0) return 0;
    long n = 0;
    /* 边界必须用 >=：now 恰好等于 next（arm 起点本身、以及每个间隔整点）
     * 时也算一次到期。旧写法 now > next 把相等的那一拍整拍漏掉，
     * 起点正好是间隔整数倍时第一次通知永远缺席。
     * 循环把本轮之前积压的所有节拍一次补齐，触发时刻序列恒为
     * arm 时刻 + k * interval，相邻两次相差恰好一个间隔。 */
    while (now >= t->next) { t->next += t->interval; n++; }
    return n;
}
