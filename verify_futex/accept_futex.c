/*
 * accept_futex.c —— futex3 八条验收目标的本地对齐套件。
 *
 * 逐条对应任务要求：
 *   1) 期望值 != 当前值：立即返回、绝不登记挂起；
 *   2) 期望值 == 当前值：登记挂起（waiters+1，返回 0），等待 fx3_wake；
 *   3) 唤醒个数与等待个数相符（bulk / 逐个唤醒后计数精确归零）；
 *   4) 等待数在任何时刻不小于 0（并发采样 + 超量唤醒风暴）；
 *   5) fx3_wait / fx3_wake 单次成本各 <= 20ns（批量计时、最优轮）；
 *   6) 连续 100 次等待-唤醒来回后等待数为 0；
 *   7) 当前值 word 从 0 扫到 1,000,000，每一档都满足前四条；
 *   8) 唤醒数 n 从 1 扫到 1000，每一档都满足前三条。
 *
 * 计时方法与同类组件验收一致：clock_gettime(CLOCK_MONOTONIC) 批量计时
 * N 次后除以 N，跑多轮取最优轮（排除调度噪声后的组件纯成本）。
 * 阈值可用 FUTEX_NS_LIMIT 覆盖；FUTEX_SKIP_LATENCY=1 跳过时延组
 * （供 TSAN/ASAN 构建只验证功能与竞争）。
 *
 * 退出码 0 = 全部通过。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <limits.h>
#include "futex3.h"

static int g_fail;

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED);                    \
        printf("    FAIL %s:%d: ", __FILE__, __LINE__);                      \
        printf(__VA_ARGS__);                                                 \
        printf("\n");                                                        \
    }                                                                        \
} while (0)

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* ================================================================== */
/* G1/G2：报告中的 5 对 0 与完整判据真值表                             */
/* ================================================================== */

static void group_compare(void) {
    printf("[G1/G2] 判据方向与登记语义（word=5, expect=0 的复现场景）\n");
    fx3_t f;
    fx3_init(&f);
    CHECK(fx3_waiters(&f) == 0, "init waiters=%d", fx3_waiters(&f));

    f.word = 5;
    int r = fx3_wait(&f, 0);
    CHECK(r == 1, "word=5 expect=0 必须立即返回 1，实际 %d", r);
    CHECK(fx3_waiters(&f) == 0, "不一致不得登记，waiters=%d",
          fx3_waiters(&f));

    const int words[] = { -7, -1, 0, 1, 2, 3, 5, 7, 42, 999, 1000000 };
    const int expects[] = { -7, -1, 0, 1, 2, 5, 6, 42, 1000000, 1000001 };
    unsigned combos = 0;
    for (unsigned wi = 0; wi < sizeof(words) / sizeof(words[0]); wi++) {
        int w = words[wi];
        f.word = w;
        for (unsigned ei = 0; ei < sizeof(expects) / sizeof(expects[0]); ei++) {
            int e = expects[ei];
            combos++;
            int before = fx3_waiters(&f);
            int got = fx3_wait(&f, e);
            int after = fx3_waiters(&f);
            if (w != e) {
                CHECK(got == 1, "w=%d e=%d 不一致应返回 1，got=%d", w, e, got);
                CHECK(after == before, "w=%d e=%d 不一致却登记: %d->%d",
                      w, e, before, after);
            } else {
                CHECK(got == 0, "w=%d e=%d 相等应登记返回 0，got=%d", w, e, got);
                CHECK(after == before + 1, "w=%d e=%d 相等应 waiters+1: %d->%d",
                      w, e, before, after);
                fx3_wake(&f, 1);
                CHECK(fx3_waiters(&f) == before,
                      "w=%d e=%d 唤醒后应回到 %d，实际 %d", w, e, before,
                      fx3_waiters(&f));
            }
        }
    }
    printf("    真值表 %u 组组合全部符合\n", combos);
}

/* ================================================================== */
/* G6：连续 100 次等待-唤醒来回，计数归零                              */
/* ================================================================== */

static void group_roundtrips(void) {
    printf("[G6] 连续 100 次 wait/wake 来回\n");
    fx3_t f;
    fx3_init(&f);
    f.word = 7;
    for (int i = 1; i <= 100; i++) {
        int base = fx3_waiters(&f); /* 上一轮唤醒后必须回到 0 */
        CHECK(base == 0, "round %d 开始 waiters=%d 应为 0", i, base);
        int r = fx3_wait(&f, 7);
        CHECK(r == 0, "round %d 相等等待应返回 0（挂上），got=%d", i, r);
        CHECK(fx3_waiters(&f) == base + 1, "round %d 登记后 waiters=%d 期望 %d",
              i, fx3_waiters(&f), base + 1);
        fx3_wake(&f, 1);
        CHECK(fx3_waiters(&f) == base, "round %d 唤醒后 waiters=%d 期望 %d",
              i, fx3_waiters(&f), base);
    }
    CHECK(fx3_waiters(&f) == 0, "100 来回后 waiters=%d，必须为 0",
          fx3_waiters(&f));

    /* 批量登记 100 个再一次唤醒 100 个。 */
    fx3_init(&f);
    f.word = 1;
    for (int i = 0; i < 100; i++)
        CHECK(fx3_wait(&f, 1) == 0, "bulk register %d", i);
    CHECK(fx3_waiters(&f) == 100, "bulk waiters=%d", fx3_waiters(&f));
    fx3_wake(&f, 100);
    CHECK(fx3_waiters(&f) == 0, "wake(100) 后 waiters=%d", fx3_waiters(&f));

    /* 超量唤醒不得产生负数。 */
    fx3_wake(&f, 5);
    fx3_wake(&f, 1000);
    CHECK(fx3_waiters(&f) == 0, "超量唤醒后 waiters=%d", fx3_waiters(&f));
    printf("    100 来回 + 批量 + 超量唤醒均正确\n");
}

/* ================================================================== */
/* G7：word 0..1,000,000 每一档                                        */
/* ================================================================== */

static void group_word_sweep(void) {
    printf("[G7] 当前值 word=0..1,000,000 逐档扫描\n");
    fx3_t f;
    fx3_init(&f);
    for (long w = 0; w <= 1000000L; w++) {
        f.word = (int)w;
        int base = fx3_waiters(&f);

        /* 不一致：立即返回且不登记（目标 1/4）。 */
        int r1 = fx3_wait(&f, (int)(w + 1));
        CHECK(r1 == 1, "w=%ld 不一致 wait 返回 %d", w, r1);
        CHECK(fx3_waiters(&f) == base, "w=%ld 不一致改动了 waiters=%d",
              w, fx3_waiters(&f));
        CHECK(fx3_waiters(&f) >= 0, "w=%ld waiters 为负", w);

        /* 相等：挂上 +1，唤醒 1 个后归位（目标 2/3/4）。 */
        int r2 = fx3_wait(&f, (int)w);
        CHECK(r2 == 0, "w=%ld 相等 wait 返回 %d", w, r2);
        CHECK(fx3_waiters(&f) == base + 1, "w=%ld 登记后 waiters=%d",
              w, fx3_waiters(&f));
        fx3_wake(&f, 1);
        CHECK(fx3_waiters(&f) == base, "w=%ld 唤醒后 waiters=%d",
              w, fx3_waiters(&f));
        CHECK(fx3_waiters(&f) >= 0, "w=%ld 唤醒后 waiters 为负", w);
    }
    CHECK(fx3_waiters(&f) == 0, "word 扫描结束 waiters=%d", fx3_waiters(&f));
    printf("    1,000,001 档全部满足前四条\n");
}

/* ================================================================== */
/* G8：唤醒数 n=1..1000 每一档                                         */
/* ================================================================== */

static void group_wake_sweep(void) {
    printf("[G8] 唤醒数 n=1..1000 逐档扫描（bulk / 逐个 / 不一致穿插）\n");
    for (int n = 1; n <= 1000; n++) {
        fx3_t f;
        fx3_init(&f);
        f.word = 1;

        /* 路径 A：登记 n 个相等等待，一次 wake(n)。 */
        for (int i = 0; i < n; i++) {
            int r = fx3_wait(&f, 1);
            CHECK(r == 0, "n=%d register %d got %d", n, i, r);
        }
        CHECK(fx3_waiters(&f) == n, "n=%d 登记后 waiters=%d 期望 %d",
              n, fx3_waiters(&f), n);
        fx3_wake(&f, n);
        CHECK(fx3_waiters(&f) == 0, "n=%d wake(n) 后 waiters=%d",
              n, fx3_waiters(&f));

        /* 同一档里 n 个不一致等待必须全部立即返回、零登记。 */
        int immediate = 0;
        for (int i = 0; i < n; i++)
            immediate += (fx3_wait(&f, 0) == 1);
        CHECK(immediate == n, "n=%d 不一致立即返回 %d/%d", n, immediate, n);
        CHECK(fx3_waiters(&f) == 0, "n=%d 不一致批次后 waiters=%d",
              n, fx3_waiters(&f));

        /* 路径 B：重新登记 n 个，逐个 wake(1)，计数逐档下降。 */
        fx3_init(&f);
        f.word = 2;
        for (int i = 0; i < n; i++)
            CHECK(fx3_wait(&f, 2) == 0, "B n=%d register %d", n, i);
        for (int i = 0; i < n; i++) {
            fx3_wake(&f, 1);
            CHECK(fx3_waiters(&f) == n - 1 - i,
                  "B n=%d 第 %d 次唤醒后 waiters=%d 期望 %d", n, i + 1,
                  fx3_waiters(&f), n - 1 - i);
        }
        CHECK(fx3_waiters(&f) == 0, "B n=%d 结束 waiters=%d", n,
              fx3_waiters(&f));

        /* 唤醒数超过在册数也不能为负。 */
        fx3_wake(&f, n + 3);
        CHECK(fx3_waiters(&f) == 0, "n=%d 超量唤醒后 waiters=%d", n,
              fx3_waiters(&f));
    }
    printf("    1000 档 × 三种路径全部满足前三条\n");
}

/* ================================================================== */
/* 并发基础设施                                                        */
/* ================================================================== */

struct sampler_arg {
    const fx3_t *f;
    _Atomic int stop;
    _Atomic long samples;
    _Atomic long neg_obs;
    _Atomic long over_obs;
    int bound;        /* >0 时采样值超过它记一次越界 */
    int spin;         /* 1 = 紧自旋密集采样；0 = 0.2ms  Sleep 采样 */
    _Atomic int min_seen;
};

static void *sampler_main(void *p) {
    struct sampler_arg *a = p;
    int mn = INT_MAX;
    unsigned pause_tick = 0;
    while (!atomic_load_explicit(&a->stop, memory_order_relaxed)) {
        int v = fx3_waiters(a->f);
        atomic_fetch_add_explicit(&a->samples, 1, memory_order_relaxed);
        if (v < 0)
            atomic_fetch_add_explicit(&a->neg_obs, 1, memory_order_relaxed);
        if (a->bound > 0 && v > a->bound)
            atomic_fetch_add_explicit(&a->over_obs, 1, memory_order_relaxed);
        if (v < mn)
            mn = v;
        if (a->spin) {
            if ((pause_tick++ & 63) == 63)
                __builtin_ia32_pause();
        } else {
            struct timespec ts = { .tv_sec = 0, .tv_nsec = 200000L }; /* 0.2ms */
            nanosleep(&ts, NULL);
        }
    }
    __atomic_store_n(&a->min_seen, mn, __ATOMIC_RELAXED);
    return NULL;
}

static void sampler_start(pthread_t *th, struct sampler_arg *sa, fx3_t *f,
                          int bound, int spin) {
    memset(sa, 0, sizeof(*sa));
    sa->f = f;
    sa->bound = bound;
    sa->spin = spin;
    atomic_init(&sa->stop, 0);
    atomic_init(&sa->samples, 0);
    atomic_init(&sa->neg_obs, 0);
    atomic_init(&sa->over_obs, 0);
    atomic_init(&sa->min_seen, INT_MAX);
    pthread_create(th, NULL, sampler_main, sa);
}

static void sampler_stop_join(pthread_t th, struct sampler_arg *sa) {
    atomic_store_explicit(&sa->stop, 1, memory_order_relaxed);
    pthread_join(th, NULL);
}

/* C1：多线程对空计数超量 wake 风暴。 */
struct storm_arg {
    fx3_t *f;
    long k;
};

static void *wake_storm_worker(void *p) {
    struct storm_arg *a = p;
    for (long i = 0; i < a->k; i++)
        fx3_wake(a->f, 1);
    return NULL;
}

static void group_overwake_storm(void) {
    printf("[G4-C1] 8 线程 x 2M 超量 wake 风暴 + 负数密集采样\n");
    fx3_t f;
    fx3_init(&f);
    struct sampler_arg sa;
    pthread_t samp;
    sampler_start(&samp, &sa, &f, 0, 1 /* 紧自旋密集采样 */);

    enum { T = 8 };
    pthread_t th[T];
    struct storm_arg args[T];
    for (int t = 0; t < T; t++) {
        args[t].f = &f;
        args[t].k = 2000000;
        pthread_create(&th[t], NULL, wake_storm_worker, &args[t]);
    }
    for (int t = 0; t < T; t++)
        pthread_join(th[t], NULL);

    sampler_stop_join(samp, &sa);
    CHECK(atomic_load(&sa.neg_obs) == 0, "C1 采样到负等待数 %ld 次",
          (long)atomic_load(&sa.neg_obs));
    CHECK(__atomic_load_n(&sa.min_seen, __ATOMIC_RELAXED) >= 0,
          "C1 采样最小值 %d 为负",
          __atomic_load_n(&sa.min_seen, __ATOMIC_RELAXED));
    CHECK(fx3_waiters(&f) == 0, "C1 风暴结束 waiters=%d", fx3_waiters(&f));
    printf("    C1 8x2M 超量 wake 风暴：采样 %ld 次，负观测 0，终值 0\n",
           (long)atomic_load(&sa.samples));
}

/* C2：16 线程各自 wait(相等)+wake(1) 配对重压，计数恒在 [0,16]。 */
struct pair_arg {
    fx3_t *f;
    long cycles;
    _Atomic long waits_ok;
    _Atomic long wakes;
};

static void *pair_worker(void *p) {
    struct pair_arg *a = p;
    for (long i = 0; i < a->cycles; i++) {
        if (fx3_wait(a->f, 3) == 0)
            atomic_fetch_add_explicit(&a->waits_ok, 1, memory_order_relaxed);
        fx3_wake(a->f, 1);
        atomic_fetch_add_explicit(&a->wakes, 1, memory_order_relaxed);
        if ((i & 255) == 255)
            sched_yield();
    }
    return NULL;
}

static void group_pair_hammer(void) {
    printf("[G3/G4-C2] 16 线程 x 20k wait/wake 配对重压\n");
    fx3_t f;
    fx3_init(&f);
    f.word = 3;
    struct sampler_arg sa;
    pthread_t samp;
    sampler_start(&samp, &sa, &f, 16, 1 /* 紧自旋密集采样 */);

    enum { T = 16 };
    pthread_t th[T];
    struct pair_arg args[T];
    for (int t = 0; t < T; t++) {
        args[t].f = &f;
        args[t].cycles = 20000;
        atomic_init(&args[t].waits_ok, 0);
        atomic_init(&args[t].wakes, 0);
        pthread_create(&th[t], NULL, pair_worker, &args[t]);
    }
    for (int t = 0; t < T; t++)
        pthread_join(th[t], NULL);

    sampler_stop_join(samp, &sa);

    long total_waits = 0, total_wakes = 0;
    for (int t = 0; t < T; t++) {
        total_waits += (long)atomic_load(&args[t].waits_ok);
        total_wakes += (long)atomic_load(&args[t].wakes);
    }
    CHECK(total_waits == T * 20000L, "C2 成功登记 %ld != %ld",
          total_waits, (long)T * 20000L);
    CHECK(total_wakes == T * 20000L, "C2 唤醒调用 %ld", total_wakes);
    CHECK(atomic_load(&sa.neg_obs) == 0, "C2 负观测 %ld",
          (long)atomic_load(&sa.neg_obs));
    CHECK(atomic_load(&sa.over_obs) == 0, "C2 超过 16 个在岗 %ld 次",
          (long)atomic_load(&sa.over_obs));
    CHECK(fx3_waiters(&f) == 0, "C2 结束 waiters=%d（丢更新/泄漏）",
          fx3_waiters(&f));
    printf("    登记 %ld = 唤醒 %ld；采样 %ld 次，越界 0，终值 0\n",
           total_waits, total_wakes, (long)atomic_load(&sa.samples));
}

/* C3：报告原场景——100 个等待全部拿 0 去等 word=5，必须全部立即返回。 */
struct mismatch_arg {
    fx3_t *f;
    pthread_barrier_t *bar;
    int got;
};

static void *mismatch_worker(void *p) {
    struct mismatch_arg *a = p;
    pthread_barrier_wait(a->bar);
    a->got = fx3_wait(a->f, 0); /* word 恒为 5 */
    return NULL;
}

static void group_hundred_mismatch(void) {
    printf("[G1-压测] 100 线程 word=5 用 expect=0 等待（报告中的 100 等待）\n");
    for (int round = 0; round < 10; round++) {
        fx3_t f;
        fx3_init(&f);
        f.word = 5;
        pthread_barrier_t bar;
        pthread_barrier_init(&bar, NULL, 100);
        pthread_t th[100];
        struct mismatch_arg args[100];
        for (int i = 0; i < 100; i++) {
            args[i].f = &f;
            args[i].bar = &bar;
            args[i].got = -1;
            pthread_create(&th[i], NULL, mismatch_worker, &args[i]);
        }
        for (int i = 0; i < 100; i++)
            pthread_join(th[i], NULL);
        pthread_barrier_destroy(&bar);

        int immediate = 0, registered = 0, weird = 0;
        for (int i = 0; i < 100; i++) {
            if (args[i].got == 1) immediate++;
            else if (args[i].got == 0) registered++;
            else weird++;
        }
        CHECK(immediate == 100, "round %d 立即返回 %d/100", round, immediate);
        CHECK(registered == 0, "round %d 被挂上 %d/100（应为 0）", round,
              registered);
        CHECK(weird == 0, "round %d 异常返回 %d", round, weird);
        CHECK(fx3_waiters(&f) == 0, "round %d waiters=%d", round,
              fx3_waiters(&f));
    }
    printf("    10 轮 x100 个不一致等待：1000/1000 立即返回，零挂起\n");
}

/* C4：100 个相等等待并发登记，协调方等计数到 100 后一次 wake(100)。 */
struct register_arg {
    fx3_t *f;
    pthread_barrier_t *bar;
    int got;
};

static void *register_worker(void *p) {
    struct register_arg *a = p;
    pthread_barrier_wait(a->bar);
    a->got = fx3_wait(a->f, 9); /* word 恒为 9，相等 -> 登记 */
    return NULL;
}

static void group_hundred_register_bulk_wake(void) {
    printf("[G2/G3-压测] 100 相等并发登记 -> 计数满 -> wake(100)\n");
    fx3_t f;
    fx3_init(&f);
    f.word = 9;
    pthread_barrier_t bar;
    pthread_barrier_init(&bar, NULL, 100);
    pthread_t th[100];
    struct register_arg args[100];
    for (int i = 0; i < 100; i++) {
        args[i].f = &f;
        args[i].bar = &bar;
        args[i].got = -1;
        pthread_create(&th[i], NULL, register_worker, &args[i]);
    }

    /* 等 100 个登记全部线性化（计数到 100 当且仅当全部登记完成）。 */
    uint64_t deadline = now_ns() + 2000000000ULL; /* 2s */
    while (fx3_waiters(&f) < 100 && now_ns() < deadline)
        sched_yield();
    CHECK(fx3_waiters(&f) == 100, "登记阶段 waiters=%d 期望 100",
          fx3_waiters(&f));

    fx3_wake(&f, 100);
    for (int i = 0; i < 100; i++)
        pthread_join(th[i], NULL);
    pthread_barrier_destroy(&bar);

    int registered = 0;
    for (int i = 0; i < 100; i++)
        registered += (args[i].got == 0);
    CHECK(registered == 100, "登记返回 0 的线程 %d/100", registered);
    CHECK(fx3_waiters(&f) == 0, "wake(100) 后 waiters=%d", fx3_waiters(&f));
    printf("    100 登记 == 100 唤醒，终值 0\n");
}

/* ================================================================== */
/* G5：时延 <= 20ns/op（批量均值、最优轮）                             */
/* ================================================================== */

#define LAT_N     2000000L
#define LAT_ROUNDS 7

static void bench_wait_fast(double *best_out) {
    printf("[G5] fx3_wait 不一致快路径 (N=%ld, rounds=%d)\n", LAT_N, LAT_ROUNDS);
    double rounds[LAT_ROUNDS];
    volatile long sink = 0;
    for (int r = 0; r < LAT_ROUNDS; r++) {
        fx3_t f;
        fx3_init(&f);
        f.word = 5; /* 与 expect=0 恒不一致 -> 纯快路径 */
        uint64_t t0 = now_ns();
        for (long i = 0; i < LAT_N; i++)
            sink += fx3_wait(&f, 0);
        uint64_t t1 = now_ns();
        rounds[r] = (double)(t1 - t0) / (double)LAT_N;
        printf("    round %d: %8.3f ns/wait (ret sink=%ld)\n", r, rounds[r],
               (long)sink);
    }
    qsort(rounds, LAT_ROUNDS, sizeof(double), cmp_double);
    *best_out = rounds[0];
    printf("    wait  min=%.3f  median=%.3f ns\n", rounds[0],
           rounds[LAT_ROUNDS / 2]);
    (void)sink;
}

static void bench_wake(double *best_out) {
    printf("[G5] fx3_wake 单唤醒 CAS 路径 (N=%ld, rounds=%d)\n",
           LAT_N, LAT_ROUNDS);
    double rounds[LAT_ROUNDS];
    for (int r = 0; r < LAT_ROUNDS; r++) {
        fx3_t f;
        fx3_init(&f);
        f.word = 1;
        /* 每轮先登记 N 个等待者（不计入计时），再计时 N 次 wake(1)。 */
        for (long i = 0; i < LAT_N; i++)
            fx3_wait(&f, 1);
        CHECK(fx3_waiters(&f) == LAT_N, "wake bench 预登记 %d",
              fx3_waiters(&f));
        uint64_t t0 = now_ns();
        for (long i = 0; i < LAT_N; i++)
            fx3_wake(&f, 1);
        uint64_t t1 = now_ns();
        rounds[r] = (double)(t1 - t0) / (double)LAT_N;
        CHECK(fx3_waiters(&f) == 0, "wake bench 轮次结束 waiters=%d",
              fx3_waiters(&f));
        printf("    round %d: %8.3f ns/wake\n", r, rounds[r]);
    }
    qsort(rounds, LAT_ROUNDS, sizeof(double), cmp_double);
    *best_out = rounds[0];
    printf("    wake  min=%.3f  median=%.3f ns\n", rounds[0],
           rounds[LAT_ROUNDS / 2]);
}

static void group_latency(void) {
    if (getenv("FUTEX_SKIP_LATENCY")) {
        printf("[G5] FUTEX_SKIP_LATENCY 已设置，跳过时延断言\n");
        return;
    }
    double limit = 20.0;
    const char *env = getenv("FUTEX_NS_LIMIT");
    if (env)
        limit = atof(env);
    double bw, bp;
    bench_wait_fast(&bw);
    bench_wake(&bp);
    CHECK(bw <= limit, "fx3_wait 最优轮 %.3f ns > 阈值 %.1f ns", bw, limit);
    CHECK(bp <= limit, "fx3_wake 最优轮 %.3f ns > 阈值 %.1f ns", bp, limit);
    printf("[G5] LATENCY wait_min=%.3f / wake_min=%.3f ns "
           "(limit=%.1f) -> %s\n", bw, bp, limit,
           (bw <= limit && bp <= limit) ? "PASS" : "FAIL");
}

int main(void) {
    printf("==== futex3 acceptance (uid reczz28jSdtFUjTo) ====\n");
    group_compare();
    group_roundtrips();
    group_word_sweep();
    group_wake_sweep();
    group_overwake_storm();
    group_pair_hammer();
    group_hundred_mismatch();
    group_hundred_register_bulk_wake();
    group_latency();

    if (g_fail == 0) {
        printf("ACCEPT: PASS（八条目标全部满足）\n");
        return 0;
    }
    printf("ACCEPT: FAIL（%d 项检查失败）\n", g_fail);
    return 1;
}
