/*
 * sema2 契约自测（快速版，随 `make run` 运行）：
 *   - 零计数 wait 失败且计数不为负；
 *   - post 判上界，超过初始值被拒绝；
 *   - 初始值 1..1024 逐档满足“前 k 次 wait 成功、第 k+1 次失败”；
 *   - 两个线程同时抢 init(1)，恰好一个成功。
 * 十线程十分钟压测与 1e6 次循环、25ns 时延的完整验收在 verify/ 下。
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "sema2.h"

static int g_failures;

#define CHECK(cond, ...) do {                                          \
    if (!(cond)) {                                                     \
        g_failures++;                                                  \
        printf("sema2: FAIL %s:%d: ", __FILE__, __LINE__);             \
        printf(__VA_ARGS__);                                           \
        printf("\n");                                                  \
    }                                                                  \
} while (0)

static void test_zero_wait_fails_and_never_negative(void) {
    sem2_t s;
    sem2_init(&s, 1);

    CHECK(sem2_wait(&s) == 1, "first wait on init(1) should succeed");
    CHECK(sem2_value(&s) == 0, "value after wait should be 0, got %d",
          sem2_value(&s));

    /* 计数为零：连续 20 次超量等待全部失败，计数始终是 0（不是 -1/-20）。 */
    for (int i = 0; i < 20; i++) {
        int r = sem2_wait(&s);
        CHECK(r == 0, "over-quota wait #%d should fail, got %d", i, r);
        CHECK(sem2_value(&s) == 0, "value must stay 0 after failed wait #%d, got %d",
              i, sem2_value(&s));
    }

    /* 归还一次后令牌恢复，等待可以再次成功。 */
    CHECK(sem2_post_checked(&s) == 1, "post at 0 should succeed");
    CHECK(sem2_value(&s) == 1, "value after post should be 1, got %d",
          sem2_value(&s));
    CHECK(sem2_wait(&s) == 1, "wait after post should succeed");
    CHECK(sem2_value(&s) == 0, "value should be 0 again");
}

static void test_post_upper_bound(void) {
    sem2_t s;
    sem2_init(&s, 2);

    CHECK(sem2_post_checked(&s) == 0, "post at cap must be rejected");
    CHECK(sem2_value(&s) == 2, "value must remain at cap 2, got %d",
          sem2_value(&s));

    CHECK(sem2_wait(&s) == 1 && sem2_wait(&s) == 1, "drain two tokens");
    CHECK(sem2_value(&s) == 0, "drained value should be 0");

    for (int i = 0; i < 2; i++)
        CHECK(sem2_post_checked(&s) == 1, "legitimate post #%d should succeed", i);
    CHECK(sem2_value(&s) == 2, "value back at cap");

    /* 模拟重试路径多出来的释放：连调 5 次，全部拒绝，计数永不超过 2。 */
    for (int i = 0; i < 5; i++) {
        CHECK(sem2_post_checked(&s) == 0, "extra post #%d must be rejected", i);
        CHECK(sem2_value(&s) <= sem2_cap(&s), "value %d exceeded cap %d",
              sem2_value(&s), sem2_cap(&s));
    }
    sem2_post(&s); /* void 版本同样不得突破上界 */
    CHECK(sem2_value(&s) == 2, "void post must also be bounded, got %d",
          sem2_value(&s));
}

static void test_sweep_initial_1_to_1024(void) {
    for (int k = 1; k <= 1024; k++) {
        sem2_t s;
        sem2_init(&s, k);
        CHECK(sem2_cap(&s) == k, "cap should equal init %d", k);
        CHECK(sem2_value(&s) == k, "initial value should be %d, got %d",
              k, sem2_value(&s));

        for (int i = 0; i < k; i++) {
            CHECK(sem2_wait(&s) == 1, "k=%d wait #%d should succeed", k, i);
            CHECK(sem2_value(&s) == k - 1 - i,
                  "k=%d after wait #%d value=%d expected %d",
                  k, i, sem2_value(&s), k - 1 - i);
        }
        CHECK(sem2_wait(&s) == 0, "k=%d the (k+1)th wait must fail", k);
        CHECK(sem2_value(&s) == 0, "k=%d value must be 0 after over-wait", k);

        for (int i = 0; i < k; i++)
            CHECK(sem2_post_checked(&s) == 1, "k=%d post #%d should succeed", k, i);
        CHECK(sem2_value(&s) == k, "k=%d value should return to %d", k, k);
        CHECK(sem2_post_checked(&s) == 0, "k=%d overflow post must fail", k);
        CHECK(sem2_value(&s) == k, "k=%d value must stay at cap", k);
    }
}

struct racer_arg {
    sem2_t *s;
    pthread_barrier_t *bar;
    int got;
};

static void *two_racers(void *p) {
    struct racer_arg *a = p;
    pthread_barrier_wait(a->bar); /* 尽量让两个线程同时进入 wait */
    a->got = sem2_wait(a->s);
    return NULL;
}

static void test_two_concurrent_waits_only_one_enters(void) {
    for (int round = 0; round < 100; round++) {
        sem2_t s;
        sem2_init(&s, 1);
        pthread_barrier_t bar;
        pthread_barrier_init(&bar, NULL, 2);

        pthread_t t[2];
        struct racer_arg args[2];
        for (int i = 0; i < 2; i++) {
            args[i].s = &s;
            args[i].bar = &bar;
            args[i].got = -1;
            pthread_create(&t[i], NULL, two_racers, &args[i]);
        }
        for (int i = 0; i < 2; i++)
            pthread_join(t[i], NULL);
        pthread_barrier_destroy(&bar);

        int wins = (args[0].got == 1) + (args[1].got == 1);
        int loses = (args[0].got == 0) + (args[1].got == 0);
        CHECK(wins == 1, "round %d: exactly one racer should win, wins=%d "
              "(got %d,%d)", round, wins, args[0].got, args[1].got);
        CHECK(loses == 1, "round %d: exactly one racer should fail, loses=%d",
              round, loses);
        CHECK(sem2_value(&s) == 0, "round %d: count must be 0, got %d",
              round, sem2_value(&s));

        /* 胜者归还后令牌恢复，计数回到初始值。 */
        CHECK(sem2_post_checked(&s) == 1, "round %d: winner post should succeed",
              round);
        CHECK(sem2_value(&s) == 1, "round %d: value restored to 1", round);
    }
}

int main(void) {
    test_zero_wait_fails_and_never_negative();
    test_post_upper_bound();
    test_sweep_initial_1_to_1024();
    test_two_concurrent_waits_only_one_enters();

    if (g_failures == 0) {
        printf("sema2: ALL CONTRACT CHECKS PASSED "
               "(zero-wait fail, post bound, sweep 1..1024, 2-race)\n");
        return 0;
    }
    printf("sema2: %d CHECK(S) FAILED\n", g_failures);
    return 1;
}
