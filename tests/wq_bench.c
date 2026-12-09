/*
 * workqueue 性能基准与门限判定（严格 G5：入队 <= 35ns，出队 <= 45ns）。
 *
 * 用法：./wq_bench [target_ops_per_rep]   （默认 262144；每容量轮数=target/cap）
 *
 * 测量方法（与任务书的“单次平均耗时”口径一致，并抗调度抖动）：
 *   - 先做足够预热；
 *   - 每次测量把 R 个“一批 cap 次同操作”的耗时累加，除以 R*cap 得到池化
 *     每操作平均纳秒（少量线程抢占被上百万次操作摊薄）；
 *   - 每个容量/操作重复 7 次，报告 min/median/max，以中位数作为门限判据
 *     （中位数不受单个被抢占批次影响），max 仅作参考打印。
 * 注意：本基准必须在 -O2（或更高）、不带 sanitizer 的构建下运行；
 * asan/tsan 构建的纳秒数不代表真实性能（仓库内 test_workqueue.c 只做
 * 250ns 宽松防回归门）。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>

#include "workqueue.h"

#define PUSH_GATE_NS 35.0
#define STEAL_GATE_NS 45.0
#define REPS 7

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

/* 池化测量：R 批，每批 cap 次 push；每批计时后在计时区外完成
 * steal+done 排空，保证队列有槽位且走完整回收路径。 */
static double measure_push(int cap, int rounds) {
    wq_t q;
    if (wq_init_cap(&q, cap) != 0) {
        printf("wq_init_cap(%d) failed\n", cap);
        exit(2);
    }

    /* 预热：200 个完整批次循环 */
    for (int r = 0; r < 200; r++) {
        for (int i = 0; i < cap; i++) wq_push(&q, i);
        for (int i = 0; i < cap; i++) {
            int id; unsigned long t;
            wq_steal_token(&q, &id, &t);
            wq_done_token(&q, t);
        }
    }

    double sum = 0.0;
    for (int r = 0; r < rounds; r++) {
        double t0 = now_ns();
        for (int i = 0; i < cap; i++) wq_push(&q, i);
        double t1 = now_ns();
        sum += t1 - t0;
        for (int i = 0; i < cap; i++) {
            int id; unsigned long t;
            wq_steal_token(&q, &id, &t);
            wq_done_token(&q, t);
        }
    }

    wq_destroy(&q);
    return sum / ((double)rounds * cap);
}

/* 池化测量：每轮先在计时区外填满 cap 条，再计时 cap 次 steal，
 * 计时区外逐令牌 done 回收。 */
static double measure_steal(int cap, int rounds) {
    wq_t q;
    if (wq_init_cap(&q, cap) != 0) {
        printf("wq_init_cap(%d) failed\n", cap);
        exit(2);
    }
    int *ids = (int *)malloc((size_t)cap * sizeof(int));
    unsigned long *toks = (unsigned long *)malloc((size_t)cap * sizeof(unsigned long));
    if (!ids || !toks) { printf("oom\n"); exit(2); }

    for (int r = 0; r < 200; r++) {
        for (int i = 0; i < cap; i++) wq_push(&q, i);
        for (int i = 0; i < cap; i++) {
            int id; unsigned long t;
            wq_steal_token(&q, &id, &t);
            wq_done_token(&q, t);
        }
    }

    double sum = 0.0;
    for (int r = 0; r < rounds; r++) {
        for (int i = 0; i < cap; i++) wq_push(&q, i); /* 计时外填充 */
        double t0 = now_ns();
        for (int i = 0; i < cap; i++)
            wq_steal_token(&q, &ids[i], &toks[i]);
        double t1 = now_ns();
        sum += t1 - t0;
        for (int i = 0; i < cap; i++)
            wq_done_token(&q, toks[i]); /* 计时外完成回收 */
    }

    free(ids); free(toks);
    wq_destroy(&q);
    return sum / ((double)rounds * cap);
}

static double median7(double *v) {
    double a[REPS];
    for (int i = 0; i < REPS; i++) a[i] = v[i];
    qsort(a, REPS, sizeof(double), cmp_double);
    return a[REPS / 2];
}

int main(int argc, char **argv) {
    /* 每个 rep 每容量目标操作数（池化样本量）；轮数 = target/cap，
     * 使 cap=16 与 cap=1024 的单次测量样本量相当、总耗时可控。 */
    int target_ops = argc > 1 ? atoi(argv[1]) : 262144;
    if (target_ops < 16384) target_ops = 16384;
    int caps[] = { WQ, 64, 256, WQ_MAX_CAP };
    int ncaps = (int)(sizeof(caps) / sizeof(caps[0]));
    int failures = 0;

    printf("=== workqueue latency gate: push<=%.0fns steal<=%.0fns "
           "(target ops/rep=%d, reps=%d) ===\n",
           PUSH_GATE_NS, STEAL_GATE_NS, target_ops, REPS);

    for (int c = 0; c < ncaps; c++) {
        int cap = caps[c];
        int rounds = target_ops / cap;
        if (rounds < 64)
            rounds = 64;
        double pv[REPS], sv[REPS];
        double pmin = 1e9, pmax = 0, smin = 1e9, smax = 0;
        for (int r = 0; r < REPS; r++) {
            pv[r] = measure_push(cap, rounds);
            sv[r] = measure_steal(cap, rounds);
            if (pv[r] < pmin) pmin = pv[r];
            if (pv[r] > pmax) pmax = pv[r];
            if (sv[r] < smin) smin = sv[r];
            if (sv[r] > smax) smax = sv[r];
            printf("  cap=%4d rep%d: push=%6.2f ns  steal=%6.2f ns\n",
                   cap, r, pv[r], sv[r]);
        }
        double pmed = median7(pv), smed = median7(sv);
        printf("  cap=%4d SUMMARY push  min=%.2f med=%.2f max=%.2f (gate %.0f) %s\n",
               cap, pmin, pmed, pmax, PUSH_GATE_NS,
               pmed < PUSH_GATE_NS ? "PASS" : "FAIL");
        printf("  cap=%4d SUMMARY steal min=%.2f med=%.2f max=%.2f (gate %.0f) %s\n",
               cap, smin, smed, smax, STEAL_GATE_NS,
               smed < STEAL_GATE_NS ? "PASS" : "FAIL");
        if (pmed >= PUSH_GATE_NS) {
            printf("  FAIL: cap=%d push median %.2f >= %.0f\n", cap, pmed, PUSH_GATE_NS);
            failures++;
        }
        if (smed >= STEAL_GATE_NS) {
            printf("  FAIL: cap=%d steal median %.2f >= %.0f\n", cap, smed, STEAL_GATE_NS);
            failures++;
        }
    }

    if (failures == 0) {
        printf("WQ_BENCH VERDICT: LATENCY GATES PASS\n");
        return 0;
    }
    printf("WQ_BENCH VERDICT: %d LATENCY GATE(S) FAILED\n", failures);
    return 1;
}
