#include <stdio.h>
#include <stdlib.h>
#include "timerfd2.h"

/* 仓库自带冒烟测试：保留题述最小场景，全部改为硬断言。
 * 完整八条判据见 tests/test_timerfd2_spec.c。 */
static int failures = 0;

#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        printf("timerfd2 smoke FAIL: %s:%d ", __FILE__, __LINE__); \
        printf(__VA_ARGS__); \
        printf("\n"); \
        failures++; \
    } \
} while (0)

int main(void) {
    tf2_t t;
    tf2_init(&t, 10);
    tf2_arm(&t, 100);

    long r1 = tf2_expire(&t, 100);
    printf("timerfd2: at now=100 expires=%ld (expect 1), next=%ld (expect 110)\n",
           r1, t.next);
    CHECK(r1 == 1, "at exact arm deadline must fire once, got %ld", r1);
    CHECK(t.next == 110, "next deadline must be 110, got %ld", t.next);

    long r2 = tf2_expire(&t, 120);
    printf("timerfd2: at now=120 expires=%ld (expect 2: deadlines 110 and 120), next=%ld (expect 130)\n",
           r2, t.next);
    CHECK(r2 == 2, "late poll at 120 must catch up 110 and 120, got %ld", r2);
    CHECK(t.next == 130, "next deadline must be 130, got %ld", t.next);

    /* 起点不是间隔整数倍：101 -> 111 -> 121 每个整点都要触发。 */
    tf2_t u;
    tf2_init(&u, 10);
    tf2_arm(&u, 101);
    long expect_at[] = {101, 111, 121};
    for (unsigned i = 0; i < sizeof(expect_at) / sizeof(expect_at[0]); ++i) {
        long r = tf2_expire(&u, expect_at[i]);
        printf("timerfd2: start=101 at now=%ld expires=%ld (expect 1), next=%ld\n",
               expect_at[i], r, u.next);
        CHECK(r == 1, "start=101 deadline %ld must fire once, got %ld", expect_at[i], r);
        CHECK(u.next == 101 + (long)(i + 1) * 10, "spacing broken at i=%u next=%ld", i, u.next);
    }

    /* 未 arm 的定时器返回 -1，且不产生状态。 */
    tf2_t v;
    tf2_init(&v, 10);
    CHECK(tf2_expire(&v, 0) == -1, "unarmed timer must return -1");

    if (failures) {
        printf("timerfd2 smoke: FAIL (%d check(s) failed)\n", failures);
        return 1;
    }
    printf("timerfd2 smoke: PASS\n");
    return 0;
}
