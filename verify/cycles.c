/*
 * 验收项 C —— 连续一百万次 wait/post 循环（对应目标 8）。
 *
 * 每一轮 wait 成功（取一个令牌）后立即 post（归还），计数应严格回到初始值；
 * 任何一次丢失更新 / 泄漏 / 上界破坏都会让最终值偏离。
 * 对初始值 1 与 1024 各跑 1,000,000 轮，并在过程中周期性核对不变量。
 * 退出码 0 = 通过。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <time.h>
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

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void run_cycles(int init_v, long n) {
    printf("[C8] init=%d cycles=%ld\n", init_v, n);
    sem2_t s;
    sem2_init(&s, init_v);

    double t0 = now_sec();
    for (long i = 0; i < n; i++) {
        int w = sem2_wait(&s);
        int p = sem2_post_checked(&s);
        if (w != 1 || p != 1) {
            CHECK(0, "cycle %ld: wait=%d post=%d (value=%d)",
                  i, w, p, sem2_value(&s));
            break;
        }
        int v = sem2_value(&s);
        if (v != init_v) {
            CHECK(0, "cycle %ld: value drifted to %d (expected %d)", i, v, init_v);
            break;
        }
        if ((i & 0xfffff) == 0xfffff) { /* 每 ~1M 次内周期性复核 */
            if (sem2_value(&s) < 0 || sem2_value(&s) > sem2_cap(&s))
                CHECK(0, "cycle %ld invariant broken", i);
        }
    }
    double dt = now_sec() - t0;

    int final_v = sem2_value(&s);
    printf("    done in %.3fs (%.1f cycles/s), final value=%d cap=%d\n",
           dt, (double)n / dt, final_v, sem2_cap(&s));
    CHECK(final_v == init_v, "final value %d != initial %d", final_v, init_v);
    CHECK(sem2_post_checked(&s) == 0, "post at cap after cycles must reject");
    CHECK(sem2_value(&s) == init_v, "value changed by rejecting post");
}

int main(void) {
    run_cycles(1, 1000000);
    run_cycles(1024, 1000000);

    /* 额外：先耗尽再批量补回的 1M 次单方向操作混合，确认无漂移。 */
    {
        printf("[C8b] drain/refill sweep 1024 x 1000 rounds\n");
        sem2_t s;
        sem2_init(&s, 1024);
        for (int round = 0; round < 1000; round++) {
            for (int i = 0; i < 1024; i++)
                CHECK(sem2_wait(&s) == 1, "drain r%d i%d", round, i);
            CHECK(sem2_value(&s) == 0, "drain value");
            for (int i = 0; i < 1024; i++)
                CHECK(sem2_post_checked(&s) == 1, "refill r%d i%d", round, i);
            CHECK(sem2_value(&s) == 1024, "refill value");
        }
    }

    if (g_fail == 0) {
        printf("CYCLES: PASS (2x1,000,000 pairs + 1,024k drain/refill)\n");
        return 0;
    }
    printf("CYCLES: FAIL (%d checks)\n", g_fail);
    return 1;
}
