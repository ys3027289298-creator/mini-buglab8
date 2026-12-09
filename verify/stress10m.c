/*
 * 验收项 E —— 十线程十分钟压测（对应目标 6）。
 *
 * 模型（服务端限流路径的本地等价物）：
 *   10 个工作线程在同一个有界信号量上循环：wait 成功 => 实际进入临界区
 *   （累计 entered、临界区在岗数 in_cs 加一，并检查 in_cs <= cap）
 *   => 执行一小段受保护操作 => post 归还（累计 exited）。
 *   wait 失败（配额已满）则计数 fail 并重试，绝不产生越界进入。
 *   采样线程每 1ms 读取 sem2_value，核对硬不变量 0 <= v <= cap。
 *
 * 结束后（所有线程已退出、所有许可已归还）对账：
 *   sem2_value == cap；entered == exited == 各线程之和；
 *   无 CS 超容、无计数越界、无被拒的属主 post。
 *
 * 环境变量：
 *   SEMA_STRESS_SEC  压测秒数（默认 600 = 十分钟；快速自检可设 5）
 *   SEMA_CAP         初始/上界（默认 1，即临界区只允许一个）
 *
 * 退出码 0 = 全部对账通过。
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "sema2.h"

#define N_WORKERS 10

static int g_fail;
#define CHECK(cond, ...) do {                                              \
    if (!(cond)) {                                                         \
        __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED);                  \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
        printf(__VA_ARGS__);                                               \
        printf("\n");                                                     \
    }                                                                      \
} while (0)

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

struct stress_shared {
    int cap;
    uint64_t deadline_ns;
    sem2_t *s;
    pthread_barrier_t *start;
    atomic_long entered;
    atomic_long exited;
    atomic_long failed_waits;
    atomic_long rejected_post;
    atomic_int in_cs;
    atomic_long cs_violations;
    atomic_long bound_violations;
    atomic_int sampler_stop;
    atomic_int reporter_stop;
};

struct stress_worker {
    struct stress_shared *sh;
    int tid;
    long my_entered;
    long my_posted;
    long my_failed;
};

static void protected_work(int tid) {
    /* 模拟临界区内的业务操作：少量计算，避免空转被优化掉。 */
    volatile unsigned acc = (unsigned)tid + 1u;
    for (unsigned i = 0; i < 512; i++)
        acc = acc * 1103515245u + 12345u + i;
    if (acc == 0xdeadbeefu)
        printf("tid%d acc magic\n", tid);
}

static void *worker_main(void *p) {
    struct stress_worker *w = p;
    struct stress_shared *sh = w->sh;
    pthread_barrier_wait(sh->start);

    while (now_ns() < sh->deadline_ns) {
        if (sem2_wait(sh->s) == 1) {
            w->my_entered++;
            atomic_fetch_add_explicit(&sh->entered, 1, memory_order_relaxed);

            int now = atomic_fetch_add_explicit(&sh->in_cs, 1,
                                               memory_order_acq_rel) + 1;
            if (now > sh->cap)
                atomic_fetch_add_explicit(&sh->cs_violations, 1,
                                          memory_order_relaxed);

            protected_work(w->tid);

            atomic_fetch_sub_explicit(&sh->in_cs, 1, memory_order_acq_rel);

            if (sem2_post_checked(sh->s) == 1) {
                w->my_posted++;
                atomic_fetch_add_explicit(&sh->exited, 1, memory_order_relaxed);
            } else {
                atomic_fetch_add_explicit(&sh->rejected_post, 1,
                                          memory_order_relaxed);
            }
        } else {
            w->my_failed++;
            atomic_fetch_add_explicit(&sh->failed_waits, 1,
                                      memory_order_relaxed);
            /* 失败重试的退避：每 32 次让出一次调度，其余 pause。 */
            if ((w->my_failed & 31) == 31)
                sched_yield();
            else
                __builtin_ia32_pause();
        }
    }
    return NULL;
}

static void *sampler_main(void *p) {
    struct stress_shared *sh = p;
    while (!atomic_load_explicit(&sh->sampler_stop, memory_order_relaxed)) {
        int v = sem2_value(sh->s);
        if (v < 0 || v > sh->cap)
            atomic_fetch_add_explicit(&sh->bound_violations, 1,
                                      memory_order_relaxed);
        struct timespec req = { .tv_sec = 0, .tv_nsec = 1000000L }; /* 1ms */
        nanosleep(&req, NULL);
    }
    return NULL;
}

static void *reporter_main(void *p) {
    struct stress_shared *sh = p;
    uint64_t start = now_ns();
    while (!atomic_load_explicit(&sh->reporter_stop, memory_order_relaxed)) {
        sleep(30);
        if (atomic_load_explicit(&sh->reporter_stop, memory_order_relaxed))
            break;
        double el = (now_ns() - start) / 1e9;
        printf("[progress %6.0fs] entered=%ld exited=%ld failed_wait=%ld "
               "value=%d in_cs=%d\n",
               el, atomic_load(&sh->entered), atomic_load(&sh->exited),
               atomic_load(&sh->failed_waits), sem2_value(sh->s),
               atomic_load(&sh->in_cs));
        fflush(stdout);
    }
    return NULL;
}

int main(void) {
    long secs = 600;
    int cap = 1;
    const char *e = getenv("SEMA_STRESS_SEC");
    if (e && *e) secs = strtol(e, NULL, 10);
    const char *c = getenv("SEMA_CAP");
    if (c && *c) cap = atoi(c);
    if (secs < 1) secs = 1;
    if (cap < 1) cap = 1;

    printf("STRESS-G6: %d threads, %ld seconds, cap=%d\n", N_WORKERS, secs, cap);
    fflush(stdout);

    sem2_t s;
    sem2_init(&s, cap);

    pthread_barrier_t start;
    pthread_barrier_init(&start, NULL, N_WORKERS + 1);

    struct stress_shared sh;
    memset(&sh, 0, sizeof(sh));
    sh.cap = cap;
    sh.s = &s;
    sh.start = &start;
    sh.deadline_ns = now_ns() + (uint64_t)secs * 1000000000ULL;
    atomic_init(&sh.entered, 0);
    atomic_init(&sh.exited, 0);
    atomic_init(&sh.failed_waits, 0);
    atomic_init(&sh.rejected_post, 0);
    atomic_init(&sh.in_cs, 0);
    atomic_init(&sh.cs_violations, 0);
    atomic_init(&sh.bound_violations, 0);
    atomic_init(&sh.sampler_stop, 0);
    atomic_init(&sh.reporter_stop, 0);

    pthread_t workers[N_WORKERS];
    struct stress_worker w[N_WORKERS];
    pthread_t sampler, reporter;
    for (int i = 0; i < N_WORKERS; i++) {
        w[i].sh = &sh;
        w[i].tid = i;
        w[i].my_entered = w[i].my_posted = w[i].my_failed = 0;
        pthread_create(&workers[i], NULL, worker_main, &w[i]);
    }
    pthread_create(&sampler, NULL, sampler_main, &sh);
    pthread_create(&reporter, NULL, reporter_main, &sh);

    pthread_barrier_wait(&start);
    uint64_t t_start = now_ns();

    for (int i = 0; i < N_WORKERS; i++)
        pthread_join(workers[i], NULL);

    atomic_store_explicit(&sh.reporter_stop, 1, memory_order_relaxed);
    pthread_join(reporter, NULL);
    atomic_store_explicit(&sh.sampler_stop, 1, memory_order_relaxed);
    pthread_join(sampler, NULL);
    pthread_barrier_destroy(&start);

    double elapsed = (now_ns() - t_start) / 1e9;

    long entered = atomic_load(&sh.entered);
    long exited = atomic_load(&sh.exited);
    long failed = atomic_load(&sh.failed_waits);
    long rejected_post = atomic_load(&sh.rejected_post);
    long csv = atomic_load(&sh.cs_violations);
    long bv = atomic_load(&sh.bound_violations);
    int final_v = sem2_value(&s);
    int in_cs = atomic_load(&sh.in_cs);

    long sum_entered = 0, sum_posted = 0, min_e = 1L << 60, max_e = 0;
    for (int i = 0; i < N_WORKERS; i++) {
        sum_entered += w[i].my_entered;
        sum_posted += w[i].my_posted;
        if (w[i].my_entered < min_e) min_e = w[i].my_entered;
        if (w[i].my_entered > max_e) max_e = w[i].my_entered;
        printf("  tid=%2d entered=%9ld posted=%9ld failed=%11ld\n",
               i, w[i].my_entered, w[i].my_posted, w[i].my_failed);
        CHECK(w[i].my_entered == w[i].my_posted,
              "tid=%d entered/posted not paired", i);
        CHECK(w[i].my_entered > 0, "tid=%d never entered", i);
    }

    printf("SUMMARY elapsed=%.1fs entered=%ld exited=%ld failed_wait=%ld "
           "throughput=%.0f entries/s\n",
           elapsed, entered, exited, failed, entered / elapsed);
    printf("         per-thread entered min=%ld max=%ld; sum=%ld/%ld\n",
           min_e, max_e, sum_entered, sum_posted);
    printf("         final sem2_value=%d (cap=%d) in_cs=%d\n",
           final_v, cap, in_cs);
    printf("         cs_occupancy_violations=%ld count_bound_violations=%ld "
           "rejected_owner_post=%ld\n",
           csv, bv, rejected_post);

    CHECK(csv == 0, "critical section exceeded cap during 10-min run");
    CHECK(bv == 0, "count left [0,cap] during sampling");
    CHECK(rejected_post == 0, "well-formed posts were rejected");
    CHECK(entered == exited, "entered != exited");
    CHECK(sum_entered == entered && sum_posted == exited, "per-thread sums mismatch");
    CHECK(final_v == cap, "final available %d != initial %d (accounting mismatch)",
          final_v, cap);
    CHECK(in_cs == 0, "stray holder after join");
    CHECK(elapsed >= secs * 0.99, "run too short: %.1fs < %lds", elapsed, secs);

    if (g_fail == 0) {
        printf("STRESS-G6: PASS (10 threads x %ld s, cap=%d, %ld entries reconciled)\n",
               secs, cap, entered);
        return 0;
    }
    printf("STRESS-G6: FAIL (%d checks)\n", g_fail);
    return 1;
}
