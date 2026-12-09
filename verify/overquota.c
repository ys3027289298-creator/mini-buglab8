/*
 * 验收项 A —— 超量与上界（对应目标 1、2、4、7 的顺序部分）。
 *
 *   G1 计数为零时 wait 必须失败（返回 0），不得减成负数；
 *   G2 post 必须判上界，超过初始值的释放被拒绝，计数永不 > cap；
 *   G4 连续 20 次超量等待之后计数不为负（精确等于 0）；
 *   G7 初始值 1..1024 每一档都满足 G1/G2/G4（含逐档耗尽与恢复）。
 *
 * 退出码 0 = 全部通过；非 0 = 有断言失败。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include "sema2.h"

static int g_fail;

#define CHECK(cond, ...) do {                                              \
    if (!(cond)) {                                                         \
        g_fail++;                                                          \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
        printf(__VA_ARGS__);                                               \
        printf("\n");                                                     \
    }                                                                      \
} while (0)

/* 硬不变量：任意一次操作后 0 <= value <= cap。 */
static void check_invariant(const sem2_t *s, const char *where) {
    int v = sem2_value(s);
    int c = sem2_cap(s);
    if (v < 0 || v > c) {
        g_fail++;
        printf("  FAIL invariant at %s: value=%d out of [0,%d]\n", where, v, c);
    }
}

/* G1 + G4：init(1)，取走唯一令牌后连来 20 个超量等待。 */
static void g1_g4_twenty_over_waits(void) {
    printf("[A1] zero-count wait fails; 20 consecutive over-quota waits\n");
    sem2_t s;
    sem2_init(&s, 1);
    check_invariant(&s, "init");

    CHECK(sem2_wait(&s) == 1, "first wait must succeed");
    CHECK(sem2_value(&s) == 0, "value after consume must be 0, got %d",
          sem2_value(&s));
    check_invariant(&s, "after first wait");

    for (int i = 0; i < 20; i++) {
        int r = sem2_wait(&s);
        CHECK(r == 0, "over-quota wait #%d must return 0, got %d", i, r);
        int v = sem2_value(&s);
        /* G4：每一次失败后计数都必须是 0 —— 不是 -1，更不是 -20。 */
        CHECK(v == 0, "after over-wait #%d value=%d, expected exactly 0", i, v);
        check_invariant(&s, "over-wait");
    }

    /* 令牌归还后系统恢复：一次合法 post + wait 闭环。 */
    CHECK(sem2_post_checked(&s) == 1, "legitimate post at 0 must succeed");
    CHECK(sem2_value(&s) == 1, "value restored to 1, got %d", sem2_value(&s));
    CHECK(sem2_wait(&s) == 1, "wait after restore must succeed");
    CHECK(sem2_value(&s) == 0, "value back to 0");
    check_invariant(&s, "restore cycle");
}

/* G2：释放上界。对多个容量验证“满则拒、多调无效”。 */
static void g2_post_upper_bound(void) {
    printf("[A2] post upper bound for cap in {1,2,3,16,1024}\n");
    const int caps[] = {1, 2, 3, 16, 1024};
    for (unsigned ci = 0; ci < sizeof(caps) / sizeof(caps[0]); ci++) {
        int k = caps[ci];
        sem2_t s;
        sem2_init(&s, k);

        /* 初始即满：任何 post（无论 checked 还是 void）都必须被拒。 */
        CHECK(sem2_post_checked(&s) == 0, "cap=%d: post while full must be rejected", k);
        sem2_post(&s);
        CHECK(sem2_value(&s) == k, "cap=%d: value must stay %d, got %d",
              k, k, sem2_value(&s));
        check_invariant(&s, "full post reject");

        /* 耗尽 k 个令牌。 */
        for (int i = 0; i < k; i++)
            CHECK(sem2_wait(&s) == 1, "cap=%d: drain wait #%d failed", k, i);
        CHECK(sem2_value(&s) == 0, "cap=%d: drained value 0, got %d",
              k, sem2_value(&s));

        /* k 次合法释放全部成功，恰好回到上界。 */
        for (int i = 0; i < k; i++) {
            CHECK(sem2_post_checked(&s) == 1, "cap=%d: legitimate post #%d rejected",
                  k, i);
            check_invariant(&s, "legit post");
        }
        CHECK(sem2_value(&s) == k, "cap=%d: value after k posts=%d",
              k, sem2_value(&s));

        /* 模拟“重试路径多出来的释放”：连调 500 次，全部拒绝且不上溢。 */
        for (int i = 0; i < 500; i++) {
            CHECK(sem2_post_checked(&s) == 0, "cap=%d: extra post #%d must be rejected",
                  k, i);
            if (i % 7 == 0) sem2_post(&s); /* void 版本同样受限 */
            int v = sem2_value(&s);
            CHECK(v == k, "cap=%d: extra post #%d pushed value to %d", k, i, v);
            check_invariant(&s, "extra posts");
        }
    }
}

/* G7：1..1024 逐档满足前四条（顺序侧）。 */
static void g7_sweep_all_caps(void) {
    printf("[A7] sweep initial value 1..1024 (exhaust / 20 over-waits / refill)\n");
    for (int k = 1; k <= 1024; k++) {
        sem2_t s;
        sem2_init(&s, k);
        CHECK(sem2_cap(&s) == k, "k=%d cap mismatch", k);
        CHECK(sem2_value(&s) == k, "k=%d initial value %d", k, sem2_value(&s));

        for (int i = 0; i < k; i++) {
            CHECK(sem2_wait(&s) == 1, "k=%d wait #%d should succeed", k, i);
            CHECK(sem2_value(&s) == k - 1 - i,
                  "k=%d value after wait #%d = %d expected %d",
                  k, i, sem2_value(&s), k - 1 - i);
            check_invariant(&s, "sweep drain");
        }

        /* 第 k+1 个等待必须失败；随后再连续 20 个超量等待，计数恒为 0。 */
        CHECK(sem2_wait(&s) == 0, "k=%d the (k+1)th wait must fail", k);
        for (int i = 0; i < 20; i++) {
            CHECK(sem2_wait(&s) == 0, "k=%d over-wait #%d must fail", k, i);
            CHECK(sem2_value(&s) == 0, "k=%d over-wait #%d value=%d",
                  k, i, sem2_value(&s));
            check_invariant(&s, "sweep over");
        }

        /* 逐档恢复：k 次 post 回到初始值，第 k+1 次 post 被拒。 */
        for (int i = 0; i < k; i++)
            CHECK(sem2_post_checked(&s) == 1, "k=%d refill post #%d failed", k, i);
        CHECK(sem2_value(&s) == k, "k=%d final value=%d expected %d",
              k, sem2_value(&s), k);
        CHECK(sem2_post_checked(&s) == 0, "k=%d overflow post must reject", k);
        CHECK(sem2_value(&s) == k, "k=%d overflow changed value to %d",
              k, sem2_value(&s));
        check_invariant(&s, "sweep refill");

        if (k % 128 == 0)
            printf("    sweep k=%d OK\n", k);
    }
}

int main(void) {
    g1_g4_twenty_over_waits();
    g2_post_upper_bound();
    g7_sweep_all_caps();

    if (g_fail == 0) {
        printf("OVERQUOTA: PASS (G1/G2/G4/G7-sequential)\n");
        return 0;
    }
    printf("OVERQUOTA: FAIL (%d checks)\n", g_fail);
    return 1;
}
