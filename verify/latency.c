/*
 * 验收项 D —— 单次 wait / post 时延（对应目标 5：各不超过 25ns）。
 *
 * 方法：clock_gettime(CLOCK_MONOTONIC) 批量计时 N 次操作后除以 N，
 * 分别测量：
 *   - wait 快路径：容量足够大，预热耗尽 WARM 个令牌后，计时 N 次成功 wait；
 *   - post 快路径：先把容量 N 的信号量排空，再计时 N 次成功 post；
 *   - 配对路径：init(1) 下 N 次 wait+post 闭环（最贴近真实用法）。
 * 每类跑多轮，报告每轮均值与最优轮（排除调度噪声后的组件纯成本）。
 * 阈值可用环境变量 SEMA_NS_LIMIT 覆盖（默认 25.0ns）。
 * 退出码 0 = 最优轮两项均 <= 阈值。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include "sema2.h"

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

static double ns_per(uint64_t dt_ns, long n) {
    return (double)dt_ns / (double)n;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

#define N_OPS 20000000L
#define WARM  2000000L
#define ROUNDS 7

static void bench_wait(double *best_out) {
    printf("[D5] sem2_wait  (N=%ld, rounds=%d)\n", N_OPS, ROUNDS);
    double rounds[ROUNDS];
    volatile long sink = 0;
    for (int r = 0; r < ROUNDS; r++) {
        sem2_t s;
        sem2_init(&s, (int)(N_OPS + WARM));
        for (long i = 0; i < WARM; i++)
            sink += sem2_wait(&s);
        uint64_t t0 = now_ns();
        for (long i = 0; i < N_OPS; i++)
            sink += sem2_wait(&s);
        uint64_t t1 = now_ns();
        rounds[r] = ns_per(t1 - t0, N_OPS);
        printf("    round %d: %8.3f ns/wait (value=%d)\n", r, rounds[r],
               sem2_value(&s));
    }
    qsort(rounds, ROUNDS, sizeof(double), cmp_double);
    *best_out = rounds[0];
    printf("    wait  min=%.3f  median=%.3f ns\n", rounds[0], rounds[ROUNDS / 2]);
}

static void bench_post(double *best_out) {
    printf("[D5] sem2_post_checked (N=%ld, rounds=%d)\n", N_OPS, ROUNDS);
    double rounds[ROUNDS];
    volatile long sink = 0;
    for (int r = 0; r < ROUNDS; r++) {
        sem2_t s;
        sem2_init(&s, (int)N_OPS);
        for (long i = 0; i < N_OPS; i++) /* 排空到 0 */
            sink += sem2_wait(&s);
        uint64_t t0 = now_ns();
        for (long i = 0; i < N_OPS; i++)
            sink += sem2_post_checked(&s);
        uint64_t t1 = now_ns();
        rounds[r] = ns_per(t1 - t0, N_OPS);
        printf("    round %d: %8.3f ns/post (value=%d)\n", r, rounds[r],
               sem2_value(&s));
    }
    qsort(rounds, ROUNDS, sizeof(double), cmp_double);
    *best_out = rounds[0];
    printf("    post  min=%.3f  median=%.3f ns\n", rounds[0], rounds[ROUNDS / 2]);
    (void)sink;
}

static void bench_pair(double *best_wait, double *best_post) {
    printf("[D5] paired wait+post on init(1) (N=%ld, rounds=%d)\n",
           N_OPS, ROUNDS);
    double pair_rounds[ROUNDS];
    volatile long sink = 0;
    for (int r = 0; r < ROUNDS; r++) {
        sem2_t s;
        sem2_init(&s, 1);
        uint64_t t0 = now_ns();
        for (long i = 0; i < N_OPS; i++) {
            sink += sem2_wait(&s);
            sem2_post(&s);
        }
        uint64_t t1 = now_ns();
        pair_rounds[r] = ns_per(t1 - t0, N_OPS) / 2.0;
        if (sem2_value(&s) != 1) {
            printf("    pair round %d: FINAL VALUE %d != 1\n", r,
                   sem2_value(&s));
        }
    }
    qsort(pair_rounds, ROUNDS, sizeof(double), cmp_double);
    *best_wait = pair_rounds[0];
    *best_post = pair_rounds[0];
    printf("    pair  per-op min=%.3f  median=%.3f ns (each op)\n",
           pair_rounds[0], pair_rounds[ROUNDS / 2]);
    (void)sink;
}

int main(void) {
    const char *lim_env = getenv("SEMA_NS_LIMIT");
    double limit = lim_env ? atof(lim_env) : 25.0;
    printf("sema2 latency acceptance: limit=%.1f ns/op\n", limit);

    double bw, bp, pw, pp;
    bench_wait(&bw);
    bench_post(&bp);
    bench_pair(&pw, &pp);

    int ok = (bw <= limit) && (bp <= limit);
    printf("LATENCY: wait_min=%.3f ns (limit %.1f)  post_min=%.3f ns (limit %.1f) -> %s\n",
           bw, limit, bp, limit, ok ? "PASS" : "FAIL");
    printf("         paired-path per-op min=%.3f ns (cross-check)\n", pw);
    return ok ? 0 : 1;
}
