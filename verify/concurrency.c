/*
 * 验收项 B —— 并发（对应目标 3，以及目标 6 的并发正确性内核）。
 *
 *   G3 初始值 1 时两个线程同时 wait，恰好一个成功、一个失败，计数归 0；
 *   扩展：容量 k 时 k+1 个线程同时抢，恰好 k 个成功；
 *   重压：16 线程在 cap=1 / cap=16 下做大量 wait/CS/post，
 *         临界区在岗数永远 <= cap（直接验证容量），
 *         操作结束后 成功 wait 数 == 成功 post 数，计数回到 cap，
 *         且采样期间计数始终在 [0, cap]。
 *
 * 与超量项分开编译、分开计分。退出码 0 = 通过。
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "sema2.h"

static int g_fail;
#define CHECK(cond, ...) do {                                              \
    if (!(cond)) {                                                         \
        __atomic_add_fetch(&g_fail, 1, __ATOMIC_RELAXED);                  \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
        printf(__VA_ARGS__);                                               \
        printf("\n");                                                     \
    }                                                                      \
} while (0)

/* ---------- B1: G3 两个等待同时进来，只有一个能进 ---------- */

struct race_one_arg {
    sem2_t *s;
    pthread_barrier_t *bar;
    int got;
};

static void *race_one_worker(void *p) {
    struct race_one_arg *a = p;
    pthread_barrier_wait(a->bar);
    a->got = sem2_wait(a->s);
    return NULL;
}

static void g3_two_racers(void) {
    printf("[B3] G3: 2 racers on init(1), 300 rounds\n");
    for (int round = 0; round < 300; round++) {
        sem2_t s;
        sem2_init(&s, 1);
        pthread_barrier_t bar;
        pthread_barrier_init(&bar, NULL, 2);

        pthread_t t[2];
        struct race_one_arg args[2];
        for (int i = 0; i < 2; i++) {
            args[i].s = &s;
            args[i].bar = &bar;
            args[i].got = -1;
            pthread_create(&t[i], NULL, race_one_worker, &args[i]);
        }
        for (int i = 0; i < 2; i++)
            pthread_join(t[i], NULL);
        pthread_barrier_destroy(&bar);

        int wins = (args[0].got == 1) + (args[1].got == 1);
        int fails = (args[0].got == 0) + (args[1].got == 0);
        CHECK(wins == 1, "round %d wins=%d (got %d,%d)", round, wins,
              args[0].got, args[1].got);
        CHECK(fails == 1, "round %d fails=%d", round, fails);
        CHECK(sem2_value(&s) == 0, "round %d value=%d must be 0",
              round, sem2_value(&s));
        CHECK(sem2_post_checked(&s) == 1, "round %d release after race", round);
        CHECK(sem2_value(&s) == 1, "round %d restored", round);
    }
}

/* ---------- B2: 容量 k，k+1 个线程同时抢，恰好 k 个进 ---------- */

struct race_k_arg {
    sem2_t *s;
    pthread_barrier_t *bar;
    int got;
};

static void *race_k_worker(void *p) {
    struct race_k_arg *a = p;
    pthread_barrier_wait(a->bar);
    a->got = sem2_wait(a->s);
    return NULL;
}

static void capacity_racer_sweep(void) {
    printf("[Bcap] k+1 racers against cap k for k=1..32\n");
    for (int k = 1; k <= 32; k++) {
        int n = k + 1;
        sem2_t s;
        sem2_init(&s, k);
        pthread_barrier_t bar;
        pthread_barrier_init(&bar, NULL, (unsigned)n);

        pthread_t *t = calloc((size_t)n, sizeof(*t));
        struct race_k_arg *args = calloc((size_t)n, sizeof(*args));
        for (int i = 0; i < n; i++) {
            args[i].s = &s;
            args[i].bar = &bar;
            args[i].got = -1;
            pthread_create(&t[i], NULL, race_k_worker, &args[i]);
        }
        int wins = 0, fails = 0, weird = 0;
        for (int i = 0; i < n; i++) {
            pthread_join(t[i], NULL);
            if (args[i].got == 1) wins++;
            else if (args[i].got == 0) fails++;
            else weird++;
        }
        pthread_barrier_destroy(&bar);
        free(t);
        free(args);

        CHECK(wins == k, "k=%d wins=%d expected %d", k, wins, k);
        CHECK(fails == 1, "k=%d fails=%d expected 1", k, fails);
        CHECK(weird == 0, "k=%d weird return values=%d", k, weird);
        CHECK(sem2_value(&s) == 0, "k=%d final value=%d", k, sem2_value(&s));

        /* 归还 k 个令牌（每个胜者一次），计数回到 k。 */
        for (int i = 0; i < k; i++)
            CHECK(sem2_post_checked(&s) == 1, "k=%d refill %d", k, i);
        CHECK(sem2_value(&s) == k, "k=%d restored value=%d", k, sem2_value(&s));
    }
}

/* ---------- B3: N 线程混合重压 + 临界区在岗数守卫 ---------- */

#define MAX_THREADS 64

struct hammer_shared {
    int cap;
    long cycles;
    sem2_t *s;
    pthread_barrier_t *start;
    atomic_long entered;        /* 累计成功进入临界区 */
    atomic_long exited;         /* 累计 post 成功 */
    atomic_long rejected_post;  /* 属主正确时 post 不应被拒 */
    atomic_int in_cs;          /* 当前在临界区内的线程数 */
    atomic_long cs_violations;  /* in_cs 超过 cap 的次数 */
    atomic_long bound_violations; /* 采样到计数越界的次数 */
    atomic_int sampler_stop;
};

struct hammer_thread {
    struct hammer_shared *sh;
    int tid;
    long my_entered;
    long my_posted;
};

static void cs_work(void) {
    /* 一小段真实的临界区工作量（模拟受保护操作）。 */
    volatile unsigned x = 0;
    for (unsigned i = 0; i < 256; i++)
        x += i * 1103515245u + 12345u;
    (void)x;
}

static void *hammer_worker(void *p) {
    struct hammer_thread *ht = p;
    struct hammer_shared *a = ht->sh;
    pthread_barrier_wait(a->start);

    for (long i = 0; i < a->cycles; i++) {
        if (sem2_wait(a->s) == 1) {
            ht->my_entered++;
            atomic_fetch_add_explicit(&a->entered, 1, memory_order_relaxed);

            int now = atomic_fetch_add_explicit(&a->in_cs, 1,
                                               memory_order_acq_rel) + 1;
            if (now > a->cap)
                atomic_fetch_add_explicit(&a->cs_violations, 1,
                                          memory_order_relaxed);

            cs_work();

            atomic_fetch_sub_explicit(&a->in_cs, 1, memory_order_acq_rel);

            if (sem2_post_checked(a->s) == 1) {
                ht->my_posted++;
                atomic_fetch_add_explicit(&a->exited, 1, memory_order_relaxed);
            } else {
                atomic_fetch_add_explicit(&a->rejected_post, 1,
                                          memory_order_relaxed);
            }
        } else {
            /* 失败即重试；偶尔让出，避免纯读自旋长期占核。 */
            if ((i & 63) == 63)
                sched_yield();
            else {
                for (int z = 0; z < 8; z++)
                    __builtin_ia32_pause();
            }
        }
    }
    return NULL;
}

static void *bound_sampler(void *p) {
    struct hammer_shared *a = p;
    long samples = 0;
    while (!atomic_load_explicit(&a->sampler_stop, memory_order_relaxed)) {
        int v = sem2_value(a->s);
        if (v < 0 || v > a->cap)
            atomic_fetch_add_explicit(&a->bound_violations, 1,
                                      memory_order_relaxed);
        samples++;
        struct timespec req = { .tv_sec = 0, .tv_nsec = 1000000L }; /* 1ms */
        nanosleep(&req, NULL);
    }
    (void)samples;
    return NULL;
}

static void hammer_round(int cap, int nthreads, long cycles) {
    printf("[Bhammer] cap=%d threads=%d cycles/thread=%ld\n",
           cap, nthreads, cycles);
    sem2_t s;
    sem2_init(&s, cap);

    pthread_barrier_t start;
    pthread_barrier_init(&start, NULL, (unsigned)nthreads + 1);

    struct hammer_shared sh;
    memset(&sh, 0, sizeof(sh));
    sh.cap = cap;
    sh.cycles = cycles;
    sh.s = &s;
    sh.start = &start;
    atomic_init(&sh.entered, 0);
    atomic_init(&sh.exited, 0);
    atomic_init(&sh.rejected_post, 0);
    atomic_init(&sh.in_cs, 0);
    atomic_init(&sh.cs_violations, 0);
    atomic_init(&sh.bound_violations, 0);
    atomic_init(&sh.sampler_stop, 0);

    pthread_t workers[MAX_THREADS];
    struct hammer_thread hts[MAX_THREADS];
    pthread_t sampler;
    CHECK(nthreads <= MAX_THREADS, "too many threads");
    for (int i = 0; i < nthreads; i++) {
        hts[i].sh = &sh;
        hts[i].tid = i;
        hts[i].my_entered = 0;
        hts[i].my_posted = 0;
        pthread_create(&workers[i], NULL, hammer_worker, &hts[i]);
    }
    pthread_create(&sampler, NULL, bound_sampler, &sh);

    pthread_barrier_wait(&start); /* 释放所有 worker */
    for (int i = 0; i < nthreads; i++)
        pthread_join(workers[i], NULL);

    atomic_store_explicit(&sh.sampler_stop, 1, memory_order_relaxed);
    pthread_join(sampler, NULL);
    pthread_barrier_destroy(&start);

    long entered = atomic_load(&sh.entered);
    long exited = atomic_load(&sh.exited);
    long rejected_post = atomic_load(&sh.rejected_post);
    long cs_violations = atomic_load(&sh.cs_violations);
    long bound_violations = atomic_load(&sh.bound_violations);
    int final_v = sem2_value(&s);

    long sum_entered = 0, sum_posted = 0, min_e = 1 << 30, max_e = 0;
    for (int i = 0; i < nthreads; i++) {
        sum_entered += hts[i].my_entered;
        sum_posted += hts[i].my_posted;
        if (hts[i].my_entered < min_e) min_e = hts[i].my_entered;
        if (hts[i].my_entered > max_e) max_e = hts[i].my_entered;
        CHECK(hts[i].my_entered == hts[i].my_posted,
              "tid=%d entered=%ld posted=%ld not paired",
              i, hts[i].my_entered, hts[i].my_posted);
    }

    printf("    entered=%ld (per-thread min=%ld max=%ld) exited=%ld "
           "rejected_post=%ld\n", entered, min_e, max_e, exited, rejected_post);
    printf("    final_value=%d cap=%d in_cs_now=%d cs_violations=%ld "
           "bound_violations=%ld\n",
           final_v, cap, atomic_load(&sh.in_cs), cs_violations, bound_violations);

    CHECK(min_e > 0, "cap=%d: some thread never entered (starvation?) min=%ld",
          cap, min_e);
    CHECK(sum_entered == entered, "cap=%d: per-thread sum %ld != global %ld",
          cap, sum_entered, entered);
    CHECK(sum_posted == exited, "cap=%d: per-thread post sum %ld != global %ld",
          cap, sum_posted, exited);
    CHECK(cs_violations == 0, "cap=%d: CS occupancy exceeded cap %ld times",
          cap, cs_violations);
    CHECK(bound_violations == 0, "cap=%d: sampled count out of bounds %ld times",
          cap, bound_violations);
    CHECK(rejected_post == 0, "cap=%d: well-formed ownership must never reject post",
          cap);
    CHECK(entered == exited, "cap=%d: entered %ld != exited %ld (lost release?)",
          cap, entered, exited);
    CHECK(final_v == cap, "cap=%d: final value %d != cap %d (lost update/leak)",
          cap, final_v, cap);
    CHECK(atomic_load(&sh.in_cs) == 0, "cap=%d: in_cs not zero after join", cap);
}

int main(void) {
    g3_two_racers();
    capacity_racer_sweep();
    hammer_round(1, 16, 120000);
    hammer_round(16, 16, 120000);

    if (g_fail == 0) {
        printf("CONCURRENCY: PASS (G3 + capacity sweep + hammer invariants)\n");
        return 0;
    }
    printf("CONCURRENCY: FAIL (%d checks)\n", g_fail);
    return 1;
}
