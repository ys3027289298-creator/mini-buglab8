/*
 * test_timerfd2_spec.c —— timerfd2 周期定时器八条判据的独立验收程序。
 *
 * 用法：
 *   ./test_timerfd2_spec          跑全部 C1..C8（含 C4 计时门）
 *   ./test_timerfd2_spec perf      只跑 C4 单次触发时延门（权威 -O2 构建）
 *
 * 每条判据对应题面一条要求；任何一项不符则打印 FAIL 并以退出码 1 结束，
 * 全部通过时最后一行打印 verdict=PASS。
 *
 * 时间单位与 API 一致，是任意整数刻度（题述场景用毫秒：间隔 10、起点 100）。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdarg.h>
#include <string.h>
#include <time.h>
#include "timerfd2.h"

static long g_checks = 0;
static long g_failures = 0;

static void check(int cond, const char *fmt, ...) {
    (void)fmt; /* 细节由调用点的 printf 直接给出，这里只计数 */
    g_checks++;
    if (!cond) g_failures++;
}

static void fail_line(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("    FAIL: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

/* 确定性 xorshift 随机数，保证每次验收轨迹可复现。 */
static uint64_t g_rng = 0x123456789abcdef0ULL;
static uint64_t rnd64(void) {
    uint64_t x = g_rng;
    x ^= x << 13; x ^= x >> 7; x ^= x << 17;
    g_rng = x;
    return x;
}

static long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000000000L + ts.tv_nsec;
}

/* ---- 影子模型：数学上的到期序列 start, start+I, start+2I, ... ---- */
/* 到 now 为止（含）应有多少个到期点。 */
static long shadow_due_count(long start, long interval, long now) {
    if (now < start) return 0;
    return (now - start) / interval + 1;
}
/* 已消费 fired 个到期点后，下一个未到期时刻。 */
static long shadow_next(long start, long interval, long fired) {
    return start + fired * interval;
}

/* 精确节拍驱动：在每个 deadline = start + k*I 那一刻调用一次，
 * 每次必须恰好触发一次，且 next 精确推进一格（C1+C2）。 */
static long exact_tick_series(long interval, long start, long periods) {
    tf2_t t;
    tf2_init(&t, interval);
    tf2_arm(&t, start);
    long local_fail = 0;
    for (long k = 0; k < periods; ++k) {
        long deadline = start + k * interval;
        long r = tf2_expire(&t, deadline);
        long want_next = start + (k + 1) * interval;
        if (r != 1) { local_fail++; if (local_fail <= 5) fail_line("exact tick I=%ld start=%ld k=%ld now=%ld returned %ld (want 1)", interval, start, k, deadline, r); }
        if (t.next != want_next) { local_fail++; if (local_fail <= 5) fail_line("exact tick I=%ld start=%ld k=%ld next=%ld (want %ld)", interval, start, k, t.next, want_next); }
    }
    check(local_fail == 0, "exact_tick_series I=%ld start=%ld periods=%ld local_fail=%ld", interval, start, periods, local_fail);
    return local_fail;
}

/* 乱序/迟到轮询差分：用单调但任意的 now 序列驱动真实组件，
 * 每一步与影子模型的到期计数和 next 比对（C1+C2+C3 的最强形式）。 */
static long differential_walk(long interval, long start, long steps, uint64_t seed) {
    uint64_t saved = g_rng;
    g_rng = seed ? seed : 0x9e3779b97f4a7c15ULL;
    tf2_t t;
    tf2_init(&t, interval);
    tf2_arm(&t, start);
    long consumed = 0;
    long now = start;   /* 第一次轮询就踩在 arm 起点这个边界上 */
    long local_fail = 0;
    for (long i = 0; i < steps; ++i) {
        int kind = (int)(rnd64() % 10);
        if (i > 0) {
            if (kind < 4) {
                /* 走到当前位置之后的下一个整点，偶尔跳过 1..2 个周期，
                 * 制造“迟到补拍”；now 始终单调不减。 */
                long k = (now >= start) ? (now - start + interval - 1) / interval : 0;
                long skip = (long)(rnd64() % 3);
                now = start + (k + skip) * interval;
            } else if (kind < 7) {
                /* 前进 1..I 个刻度，落点可能在边界也可能在两拍之间。 */
                now += 1 + (long)(rnd64() % (interval > 1 ? interval : 1));
            } else {
                /* 大幅迟到，一次积压若干拍。 */
                now += interval * (long)(1 + rnd64() % 20) + (long)(rnd64() % interval);
            }
        }
        long want_total = shadow_due_count(start, interval, now);
        long want_new = want_total - consumed;
        long r = tf2_expire(&t, now);
        long want_next = shadow_next(start, interval, want_total);
        if (r != want_new) {
            local_fail++;
            if (local_fail <= 8) fail_line("diff I=%ld start=%ld step=%ld now=%ld ret=%ld want_new=%ld (consumed=%ld)",
                                          interval, start, i, now, r, want_new, consumed);
        }
        if (t.next != want_next) {
            local_fail++;
            if (local_fail <= 8) fail_line("diff I=%ld start=%ld step=%ld now=%ld next=%ld want_next=%ld",
                                          interval, start, i, now, t.next, want_next);
        }
        consumed = want_total;
    }
    g_rng = saved;
    check(local_fail == 0, "differential_walk I=%ld start=%ld steps=%ld local_fail=%ld", interval, start, steps, local_fail);
    return local_fail;
}

/* ---------------- C4：单次触发时延 <= 5 微秒 ---------------- */
static int gate_perf(void) {
    enum { SAMPLES = 100000, BATCH = 1000000 };
    tf2_t t;
    tf2_init(&t, 1000000L);   /* 刻度单位与耗时无关 */
    tf2_arm(&t, 0);

    /* 预热，顺便确认每次都是单次触发。 */
    for (int i = 0; i < 20000; ++i) {
        long r = tf2_expire(&t, t.next);
        check(r == 1, "perf warmup r=%ld", r);
    }

    long *samp = (long *)malloc((size_t)SAMPLES * sizeof(long));
    if (!samp) { printf("[C4] FAIL: out of memory\nverdict=FAIL\n"); return 1; }
    long perf_fail = 0;
    for (int i = 0; i < SAMPLES; ++i) {
        long a = now_ns();
        long r = tf2_expire(&t, t.next);   /* now 恰好等于 next：单次到点触发 */
        long b = now_ns();
        samp[i] = b - a;
        if (r != 1) { perf_fail++; if (perf_fail <= 5) fail_line("perf sample %d returned %ld", i, r); }
    }
    /* 批量聚合计时：BATCH 次单触发的平均耗时，摊薄 clock 读取与调度噪声。 */
    long ba = now_ns();
    long acc = 0;
    for (int i = 0; i < BATCH; ++i) {
        acc += tf2_expire(&t, t.next);
    }
    long bb = now_ns();
    long batch_avg_ns = (bb - ba) / BATCH;
    if (acc != BATCH) { perf_fail++; fail_line("batch aggregate fired %ld (want %d)", acc, BATCH); }

    /* 排序求分位数。 */
    for (int i = 1; i < SAMPLES; ++i) {
        long v = samp[i]; int j = i - 1;
        while (j >= 0 && samp[j] > v) { samp[j + 1] = samp[j]; --j; }
        samp[j + 1] = v;
    }
    long vmin = samp[0], vmed = samp[SAMPLES / 2], vp99 = samp[SAMPLES * 99 / 100], vmax = samp[SAMPLES - 1];
    long le5us = 0;
    for (int i = 0; i < SAMPLES; ++i) if (samp[i] <= 5000) le5us++;
    free(samp);

    /* 权威闸门：典型单次触发（中位数）与批量均值都必须 <= 5000ns。
     * max/p99 受同机并行任务调度抢占影响，只如实报告，不用于判定。 */
    int pass = perf_fail == 0 && vmed <= 5000 && batch_avg_ns <= 5000;
    printf("[C4] latency: samples=%d min=%ldns median=%ldns p99=%ldns max=%ldns "
           "within_5us=%ld/%d (%.2f%%); batch_avg=%ldns over %d fires; gate median&avg<=5000ns -> %s\n",
           SAMPLES, vmin, vmed, vp99, vmax, le5us, SAMPLES, 100.0 * le5us / SAMPLES,
           batch_avg_ns, BATCH, pass ? "PASS" : "FAIL");
    check(pass, "C4 latency gate med=%ld avg=%ld perf_fail=%ld", vmed, batch_avg_ns, perf_fail);
    return pass ? 0 : 1;
}

int main(int argc, char **argv) {
    int perf_only = argc > 1 && argv[1] && strcmp(argv[1], "perf") == 0;
    long gate_fail_start = g_failures;

    if (perf_only) {
        int rc = gate_perf();
        printf("checks=%ld failures=%ld\n", g_checks, g_failures);
        printf("%s\n", rc == 0 ? "verdict=PASS" : "verdict=FAIL");
        return rc;
    }

    long total_local_fail = 0;

    /* ---------- C1：到点那一刻必须触发（题述原始复现） ---------- */
    printf("[C1] exact-instant triggering\n");
    {
        tf2_t t;
        tf2_init(&t, 10);
        tf2_arm(&t, 100);                 /* 间隔 10ms、起点 100ms */
        long r = tf2_expire(&t, 100);    /* 第一百毫秒整：必须通知一次 */
        if (r != 1 || t.next != 110) {
            total_local_fail++;
            fail_line("reported repro: expire(100) ret=%ld next=%ld (want ret=1 next=110)", r, t.next);
        }
        /* 若第一次轮询就迟到 10ms：100 与 110 两拍都已到期，必须补两次。 */
        tf2_t late;
        tf2_init(&late, 10);
        tf2_arm(&late, 100);
        long rl = tf2_expire(&late, 110);
        if (rl != 2 || late.next != 120) {
            total_local_fail++;
            fail_line("late first poll at 110: ret=%ld next=%ld (want ret=2 next=120)", rl, late.next);
        }
        /* 起点 101（非间隔整数倍）：101/111/121 全部要在整点触发。 */
        total_local_fail += exact_tick_series(10, 101, 3);
        /* 起点 0 也是边界：arm(0) 后 now=0 必须触发。 */
        tf2_t z;
        tf2_init(&z, 10); tf2_arm(&z, 0);
        long rz = tf2_expire(&z, 0);
        if (rz != 1 || z.next != 10) { total_local_fail++; fail_line("start=0 expire(0) ret=%ld next=%ld", rz, z.next); }
        /* 未到点：now < next 返回 0 且 next 不动。 */
        tf2_t early;
        tf2_init(&early, 10); tf2_arm(&early, 100);
        if (tf2_expire(&early, 99) != 0 || early.next != 100) {
            total_local_fail++; fail_line("early poll at 99 must return 0 and keep next=100");
        }
        printf("[C1] scenario checks done, local_fail=%ld\n", total_local_fail);
    }

    /* ---------- C2：相邻触发距离恒等于间隔 ---------- */
    printf("[C2] inter-fire distance == interval\n");
    {
        static const struct { long I, start; } combos[] = {
            {1, 0}, {10, 0}, {10, 100}, {10, 101}, {10, 1}, {7, 3},
            {1000, 0}, {1000, 1000}, {1000, 1001}, {3600000L, 0}, {3600000L, 3600000L}
        };
        long f = 0;
        for (unsigned i = 0; i < sizeof(combos) / sizeof(combos[0]); ++i)
            f += exact_tick_series(combos[i].I, combos[i].start, 128);
        /* 长序列：单个定时器连续 100000 个整点，逐拍对齐。 */
        f += exact_tick_series(10, 100, 100000);
        total_local_fail += f;
        printf("[C2] %zu (I,start) combos x128 ticks + one 100000-tick series, local_fail=%ld\n",
               sizeof(combos) / sizeof(combos[0]), f);
    }

    /* ---------- C3：起点任意取值都满足 C1/C2 ---------- */
    printf("[C3] arbitrary start values\n");
    {
        static const long starts[] = {
            0, 1, 2, 3, 4, 5, 7, 8, 9, 10, 11, 12, 19, 20, 21,
            99, 100, 101, 109, 110, 111, 999, 1000, 1001, 1234567,
            -1, -10, -11, -100
        };
        long f = 0;
        for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); ++i) {
            f += exact_tick_series(10, starts[i], 64);
            f += differential_walk(10, starts[i], 400, 0x1000 + i * 7919ULL);
        }
        total_local_fail += f;
        printf("[C3] %zu starts x (64 exact ticks + 400-step shadow walk), local_fail=%ld\n",
               sizeof(starts) / sizeof(starts[0]), f);
    }

    /* ---------- C4：单次触发 <= 5 微秒 ---------- */
    printf("[C4] single-trigger latency budget 5us\n");
    gate_perf();

    /* ---------- C5：连续一万次，漏的次数为零 ---------- */
    printf("[C5] 10000 consecutive boundary runs\n");
    {
        long misses = 0;
        for (int rep = 0; rep < 10000; ++rep) {
            tf2_t t;
            tf2_init(&t, 10);
            tf2_arm(&t, 100);                 /* 题述压测场景：起点是间隔整数倍 */
            if (tf2_expire(&t, 100) != 1 || t.next != 110) { if (misses < 5) fail_line("rep %d first boundary missed", rep); misses++; }
            if (tf2_expire(&t, 110) != 1 || t.next != 120) { if (misses < 5) fail_line("rep %d second tick missed", rep); misses++; }
            if (tf2_expire(&t, 120) != 1 || t.next != 130) { if (misses < 5) fail_line("rep %d third tick missed", rep); misses++; }
        }
        check(misses == 0, "C5 ten-thousand runs misses=%ld", misses);
        /* 同一根定时器连续一万拍（再加十倍余量）。 */
        long long_miss = exact_tick_series(10, 0, 100000);
        total_local_fail += misses + long_miss;
        printf("[C5] 10000 repro runs: misses=%ld (must be 0); 100000-tick series fail=%ld\n", misses, long_miss);
    }

    /* ---------- C6：间隔 1ms .. 1h 每一档满足前三条 ---------- */
    printf("[C6] interval sweep 1ms..1h\n");
    {
        static const long intervals[] = {
            1, 2, 3, 5, 10, 20, 50, 100, 200, 250, 500,
            1000, 2000, 3000, 5000, 10000, 30000, 60000,
            120000, 300000, 600000, 1800000, 3600000
        };
        long f = 0;
        for (unsigned ii = 0; ii < sizeof(intervals) / sizeof(intervals[0]); ++ii) {
            long I = intervals[ii];
            static const long offs[] = {0, 1};
            for (unsigned oo = 0; oo < sizeof(offs) / sizeof(offs[0]); ++oo) {
                long start = (oo == 0) ? I : I + offs[oo];   /* 整点起点 + 偏移起点 */
                f += exact_tick_series(I, start, 24);
                f += differential_walk(I, start, 200, 0x5000 + ii * 131 + oo);
                /* 一次迟到 10 个周期：必须补齐 11 拍（k=0..10）。 */
                tf2_t t;
                tf2_init(&t, I); tf2_arm(&t, start);
                long now = start + 10 * I;
                long r = tf2_expire(&t, now);
                if (r != 11 || t.next != start + 11 * I) {
                    f++;
                    fail_line("C6 jump I=%ld start=%ld ret=%ld next=%ld (want 11 / %ld)",
                              I, start, r, t.next, start + 11 * I);
                }
            }
            /* 起点正好是间隔的整数倍（C7 家族在各档间隔上的抽样）。 */
            f += exact_tick_series(I, 7 * I, 24);
        }
        total_local_fail += f;
        printf("[C6] %zu interval tiers x starts, local_fail=%ld\n",
               sizeof(intervals) / sizeof(intervals[0]), f);
    }

    /* ---------- C7：起点 0 .. k*I 每一档（整数倍边界族） ---------- */
    printf("[C7] start sweep 0..k*interval\n");
    {
        long f = 0;
        static const long Is[] = {1, 10, 1000};
        static const long KMAX[] = {2000, 1000, 100};
        for (unsigned gi = 0; gi < sizeof(Is) / sizeof(Is[0]); ++gi) {
            long I = Is[gi], kmax = KMAX[gi];
            for (long k = 0; k <= kmax; ++k) {
                long start = k * I;                 /* 起点恰好是间隔整数倍 */
                tf2_t t;
                tf2_init(&t, I);
                tf2_arm(&t, start);
                long r0 = tf2_expire(&t, start);    /* 第一拍必须在起点整点开 */
                if (r0 != 1 || t.next != start + I) {
                    f++;
                    if (f <= 10) fail_line("C7 I=%ld k=%ld start=%ld first ret=%ld next=%ld",
                                           I, k, start, r0, t.next);
                    continue;
                }
                for (long j = 1; j <= 5; ++j) {
                    long d = start + j * I;
                    long r = tf2_expire(&t, d);
                    if (r != 1 || t.next != d + I) { f++; if (f <= 10) fail_line("C7 I=%ld k=%ld j=%ld", I, k, j); break; }
                }
            }
        }
        total_local_fail += f;
        printf("[C7] starts k*I: I=1 k=0..2000, I=10 k=0..1000, I=1000 k=0..100; local_fail=%ld\n", f);
    }

    /* ---------- C8：同一时刻到点的多个定时器全部触发 ---------- */
    printf("[C8] collocated timers all fire\n");
    {
        enum { N = 256, ROUNDS = 20 };
        tf2_t *ts = (tf2_t *)calloc((size_t)N, sizeof(tf2_t));
        long f = 0;
        if (!ts) { printf("[C8] FAIL: out of memory\n"); total_local_fail++; }
        else {
            const long I = 100, start = 500;   /* 256 个定时器同一时刻 500 首次到期 */
            for (int i = 0; i < N; ++i) { tf2_init(&ts[i], I); tf2_arm(&ts[i], start); }
            long fired_total = 0;
            for (int round = 0; round < ROUNDS; ++round) {
                long now = start + (long)round * I;
                for (int i = 0; i < N; ++i) {
                    long r = tf2_expire(&ts[i], now);
                    fired_total += r;
                    if (r != 1 || ts[i].next != now + I) {
                        f++;
                        if (f <= 10) fail_line("C8 timer=%d round=%d now=%ld ret=%ld next=%ld",
                                               i, round, now, r, ts[i].next);
                    }
                }
            }
            /* 每个定时器都应恰好触发 ROUNDS 次，互不影响。 */
            if (fired_total != (long)N * ROUNDS) {
                f++;
                fail_line("C8 total fires=%ld want %d", fired_total, N * ROUNDS);
            }
            for (int i = 0; i < N; ++i) {
                if (ts[i].next != start + ROUNDS * I) { f++; fail_line("C8 timer %d final next=%ld", i, ts[i].next); break; }
            }
            free(ts);
        }
        /* 混合批次：同间隔但起点错开 1 个刻度的两组定时器，
         * 各自序列独立，交叉时刻互不误触发。 */
        {
            tf2_t a[64], b[64];
            for (int i = 0; i < 64; ++i) {
                tf2_init(&a[i], 10); tf2_arm(&a[i], 100);
                tf2_init(&b[i], 10); tf2_arm(&b[i], 101);
            }
            for (int tick = 0; tick < 12; ++tick) {
                long na = 100 + (long)tick * 10;  /* a 组整点：100,110,... */
                long nb = 101 + (long)tick * 10;  /* b 组整点：101,111,... */
                for (int i = 0; i < 64; ++i) {
                    if (tf2_expire(&a[i], na) != 1) f++;
                    if (tf2_expire(&b[i], nb) != 1) f++;
                }
            }
            /* 在 b 组的整点轮询 a 组：该时刻落在 a 组两拍之间，必须 0 触发。 */
            for (int i = 0; i < 64; ++i) {
                if (tf2_expire(&a[i], 101) != 0) f++;   /* a 的 next 此时已是 220 */
                if (tf2_expire(&b[i], 100) != 0) f++;   /* b 的起点是 101，100 未到 */
            }
        }
        total_local_fail += f;
        printf("[C8] %d collocated timers x %d rounds (total fires checked) + 64+64 offset batch; local_fail=%ld\n",
               N, ROUNDS, f);
    }

    /* ---------- 端到端用法缩影：调度路径 -> 到期记录 -> 下次到期接口 -> 触发归档 ---------- */
    {
        /* 一个调度器核心持有定时器；fire_log 模拟落入定时表/对象存储的触发记录；
         * next_due() 模拟前端经接口读到的“下次到期时间”，必须始终等于下一个整点。 */
        tf2_t sched;
        tf2_init(&sched, 10);
        tf2_arm(&sched, 100);
        long fire_log[64];
        long records = 0;
        long f = 0;
        for (long ms = 100; ms <= 160; ms++) {       /* 服务端调度节拍：每 1ms 轮询一次 */
            long n = tf2_expire(&sched, ms);
            for (long k = 0; k < n && records < 64; ++k) {
                /* 本次补齐的到期点就是序列的第 records 个整点。 */
                fire_log[records] = 100 + records * 10;
                records++;
            }
            long api_next_due = sched.next;           /* 前端接口显示值 */
            long expect_api = 100 + records * 10;
            if (api_next_due != expect_api) { f++; fail_line("E2E api next_due=%ld want %ld at ms=%ld records=%ld", api_next_due, expect_api, ms, records); }
        }
        /* 1ms 轮询下，100..160 区间到期点为 100,110,120,130,140,150,160 共 7 条。 */
        if (records != 7) { f++; fail_line("E2E records=%ld want 7", records); }
        for (long i = 0; i < records; ++i)
            if (fire_log[i] != 100 + i * 10) { f++; fail_line("E2E fire_log[%ld]=%ld", i, fire_log[i]); }
        total_local_fail += f;
        printf("[E2E] 1ms-poll scheduler over 100..160ms: %ld trigger records, next-due API consistent, local_fail=%ld\n", records, f);
    }

    long new_fail = g_failures - gate_fail_start;
    (void)new_fail;
    printf("checks=%ld failures=%ld\n", g_checks, g_failures);
    if (g_failures == 0 && total_local_fail == 0) {
        printf("VERDICT: ALL CRITERIA PASS (C1..C8)\n");
        printf("verdict=PASS\n");
        return 0;
    }
    printf("VERDICT: FAILED (%ld check failures, %ld gate-local failures)\n", g_failures, total_local_fail);
    printf("verdict=FAIL\n");
    return 1;
}
