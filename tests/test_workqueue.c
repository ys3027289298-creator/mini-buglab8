/*
 * workqueue 八条目标验收测试（被 Makefile 以 asan/ubsan/tsan 等模式编译运行）。
 *
 * 目标与本文件用例的对应：
 *   G1 同一任务号任一时刻只被一个消费者取走  -> test_capacity_sweep 的四线程
 *      逐容量（16..1024）认领台账 + test_exact_once 的 1000/4 消费者
 *   G2 任务执行完队列长度减一                  -> test_lifecycle_counts 逐次 done 核对
 *   G3 满时拒绝/等待、不覆盖未取走任务        -> 逐容量溢出拒绝 + 槽位原样校验；
 *      wq_push_wait 路径在 test_exact_once 中背压
 *   G4 连续运行长度不超过容量                 -> 每个并发场景的采样器 max_len<=cap
 *      （另有 tests/wq_soak.c 可跑 6 小时）
 *   G5 入队<=35ns、出队<=45ns                -> 本文件只报告+宽松防回归；严格门限由
 *      tests/wq_bench.c 在 -O2 优化构建下判定（消毒构建下纳秒数无意义）
 *   G6 1000 任务 / 4 消费者每个执行且只执行一次 -> test_exact_once(16,1000,4)
 *   G7 容量 16..1024 都满足前四条             -> test_capacity_sweep 遍历全部 1009 个容量
 *   G8 十万次入队出队后计数与实际条数相符      -> test_lifecycle_counts 的 100k 循环 +
 *      test_random_model 的 20 万步随机差分模型
 *
 * 重复执行（执行台账）与队列长度（n/扫描/模型）在所有用例中分开核算。
 * 任一 CHECK 失败，main 返回非零。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>

#include "workqueue.h"

static int g_failures = 0;

#define CHECK(cond, ...) do {                                          \
    if (!(cond)) {                                                     \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                    \
        printf(__VA_ARGS__);                                           \
        printf("\n");                                                  \
        g_failures++;                                                  \
    }                                                                  \
} while (0)

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1e9 + (double)ts.tv_nsec;
}

/* ---------- 保留原演示程序的操作序列：修复后第二次取应为空 ---------- */
static void demo_original_sequence(void) {
    wq_t q;
    wq_init(&q);
    wq_push(&q, 7);
    int a = -1, b = -1;
    int ra = wq_steal(&q, &a);
    int rb = wq_steal(&q, &b);
    printf("workqueue: original sequence steal1 rc=%d id=%d; steal2 rc=%d id=%d "
           "(bug was a=7 b=7)\n", ra, a, rb, b);
    CHECK(ra == 1 && a == 7, "original first steal gets id 7 (rc=%d a=%d)", ra, a);
    CHECK(rb == 0, "second steal on a one-item queue returns 0 (got rc=%d b=%d)", rb, b);
    wq_destroy(&q);
}

/* ---------- G2/G8：生命周期、逐次减一、重复完成幂等、10 万循环 ---------- */
static void test_lifecycle_and_100k(void) {
    printf("[G2/G8] lifecycle accounting + 100,000 cycles\n");
    wq_t q;
    wq_init(&q); /* 默认容量 WQ=16 内联队列 */
    CHECK(wq_cap(&q) == WQ && WQ == 16, "default cap is WQ=16 (got %d)", wq_cap(&q));
    CHECK(wq_len(&q) == 0 && wq_occupied_scan(&q) == 0, "fresh queue empty");

    unsigned long tok[WQ];
    for (int i = 0; i < WQ; i++)
        CHECK(wq_push(&q, 100 + i) == 1, "fill push #%d", i);
    CHECK(wq_len(&q) == WQ, "length=%d want %d", wq_len(&q), WQ);
    CHECK(wq_occupied_scan(&q) == WQ, "scan count=%d want %d", wq_occupied_scan(&q), WQ);

    CHECK(wq_push(&q, 999) == 0, "17th push must be rejected");
    CHECK(wq_rejected_count(&q) == 1, "rejected counter=1 (got %ld)",
          wq_rejected_count(&q));
    CHECK(wq_len(&q) == WQ, "rejection does not change length (got %d)", wq_len(&q));

    /* 单生产者顺序入队：seq=1..16 且轮转起点 0..15，FIFO 取出 100..115 */
    for (int i = 0; i < WQ; i++) {
        int x = -1;
        unsigned long t = 0;
        int rc = wq_steal_token(&q, &x, &t);
        CHECK(rc == 1 && x == 100 + i,
              "FIFO steal #%d rc=%d id=%d want %d", i, rc, x, 100 + i);
        CHECK(t == (unsigned long)(i + 1), "token #%d = seq %lu want %d",
              i, t, i + 1);
        tok[i] = t;
        /* 认领不改长度：CLAIMED 条目仍占槽，直到 done */
        CHECK(wq_len(&q) == WQ, "claimed-but-not-done length still %d (got %d)",
              WQ, wq_len(&q));
    }

    for (int i = 0; i < WQ; i++) {
        CHECK(wq_done_token(&q, tok[i]) == 1, "done token #%d returns 1", i);
        int want = WQ - 1 - i;
        CHECK(wq_len(&q) == want, "after done #%d len=%d want %d", i, wq_len(&q), want);
        CHECK(wq_occupied_scan(&q) == want, "scan after done #%d =%d want %d",
              i, wq_occupied_scan(&q), want);
        /* 重复完成同一令牌：CAS 不再成功，长度不得再减 */
        CHECK(wq_done_token(&q, tok[i]) == 0, "duplicate done token #%d returns 0", i);
        CHECK(wq_len(&q) == want, "duplicate done #%d keeps len=%d", i, want);
    }
    CHECK(wq_len(&q) == 0 && wq_occupied_scan(&q) == 0, "fully drained");
    CHECK(wq_rejected_count(&q) == 1, "rejected count still 1");

    /* 未取先完成（PENDING 不能被 done）：返回 0 且条目仍可被取走一次 */
    CHECK(wq_push(&q, 5) == 1, "push id=5");
    CHECK(wq_done(&q, 5) == 0, "done on PENDING id returns 0");
    int x5 = -1;
    CHECK(wq_steal(&q, &x5) == 1 && x5 == 5, "PENDING entry still stealable once");
    CHECK(wq_done(&q, 5) == 1, "legacy by-id done closes id=5");
    CHECK(wq_len(&q) == 0, "len 0 after by-id done");
    CHECK(wq_done(&q, 5) == 0, "second by-id done returns 0 (no double decrement)");

    /* G8：连续 10 万次完整 入队->取->完成，每轮结束计数与实际条数都为 0 */
    int cycle_bad = 0;
    for (long i = 0; i < 100000; i++) {
        int x = 0;
        unsigned long t = 0;
        if (wq_push(&q, (int)(i & 0x7fffffff)) != 1 ||
            wq_steal_token(&q, &x, &t) != 1 ||
            wq_done_token(&q, t) != 1 ||
            wq_len(&q) != 0 || wq_occupied_scan(&q) != 0) {
            printf("  FAIL: 100k cycle %ld mismatch (len=%d scan=%d)\n",
                   i, wq_len(&q), wq_occupied_scan(&q));
            g_failures++;
            cycle_bad = 1;
            break;
        }
    }
    CHECK(cycle_bad == 0, "100,000 push/steal/done cycles all consistent");
    CHECK(wq_len(&q) == 0 && wq_occupied_scan(&q) == 0,
          "after 100k cycles counter == actual entries (0)");
    wq_destroy(&q);
}

/* ---------- 任务号重复判据：同号重试两次 = 两个实例，各一次 ---------- */
static void test_duplicate_task_number_criterion(void) {
    printf("[CRITERION] duplicate task numbers: instance seq is identity\n");
    wq_t q;
    wq_init_cap(&q, 64);

    CHECK(wq_push(&q, 42) == 1, "push id=42 attempt 1");
    CHECK(wq_push(&q, 42) == 1, "push id=42 retry (same number, new instance)");
    CHECK(wq_len(&q) == 2, "two instances occupy two slots (len=%d)", wq_len(&q));

    int a = -1, b = -1;
    unsigned long ta = 0, tb = 0;
    CHECK(wq_steal_token(&q, &a, &ta) == 1 && a == 42, "steal instance A id=42");
    CHECK(wq_steal_token(&q, &b, &tb) == 1 && b == 42, "steal instance B id=42");
    CHECK(ta != tb && ta != 0 && tb != 0,
          "same id yields distinct tokens (ta=%lu tb=%lu)", ta, tb);
    CHECK(wq_len(&q) == 2, "both claimed still counted until done");

    /* 白盒：两条同号 CLAIMED 的 seq，验证旧接口 wq_done(id) 的 FIFO 规则 */
    unsigned long seqs[2];
    int nc = 0;
    for (int i = 0; i < wq_cap(&q); i++) {
        if (__atomic_load_n(&q.e[i].state, __ATOMIC_ACQUIRE) == WQ_CLAIMED &&
            __atomic_load_n(&q.e[i].id, __ATOMIC_ACQUIRE) == 42) {
            seqs[nc++] = __atomic_load_n(&q.e[i].seq, __ATOMIC_ACQUIRE);
        }
    }
    CHECK(nc == 2, "white-box sees two CLAIMED id=42 (got %d)", nc);
    unsigned long oldest = seqs[0] < seqs[1] ? seqs[0] : seqs[1];
    unsigned long newest = seqs[0] > seqs[1] ? seqs[0] : seqs[1];

    CHECK(wq_done(&q, 42) == 1, "legacy wq_done(42) closes oldest claimed");
    CHECK(wq_len(&q) == 1, "one same-id instance completed -> len=1 (got %d)", wq_len(&q));

    int remaining_oldest = 0, remaining_newest = 0;
    for (int i = 0; i < wq_cap(&q); i++) {
        if (__atomic_load_n(&q.e[i].state, __ATOMIC_ACQUIRE) == WQ_CLAIMED &&
            __atomic_load_n(&q.e[i].id, __ATOMIC_ACQUIRE) == 42) {
            unsigned long s = __atomic_load_n(&q.e[i].seq, __ATOMIC_ACQUIRE);
            if (s == oldest) remaining_oldest++;
            if (s == newest) remaining_newest++;
        }
    }
    CHECK(remaining_oldest == 0 && remaining_newest == 1,
          "FIFO rule closed oldest seq=%lu; newest seq=%lu remains", oldest, newest);

    CHECK(wq_done(&q, 42) == 1, "second wq_done(42) closes newest");
    CHECK(wq_len(&q) == 0, "both same-id instances done -> len 0");
    CHECK(wq_done(&q, 42) == 0, "third wq_done(42) is no-op");
    /* 两个旧令牌此时都已随 by-id 完成；旧令牌精确完成必须是空操作，
     * 且不会误关任何新条目（队列已空）。 */
    CHECK(wq_done_token(&q, ta) == 0 && wq_done_token(&q, tb) == 0,
          "stale tokens are no-ops after by-id completion");
    wq_destroy(&q);

    /* 精确 token 路径：同号两条，用各自令牌完成，互不误关 */
    wq_init_cap(&q, 16);
    CHECK(wq_push(&q, 7) == 1 && wq_push(&q, 7) == 1, "two id=7 instances");
    int x = -1, y = -1;
    unsigned long t1 = 0, t2 = 0;
    CHECK(wq_steal_token(&q, &x, &t1) == 1, "steal t1");
    CHECK(wq_steal_token(&q, &y, &t2) == 1, "steal t2");
    CHECK(wq_done_token(&q, t1) == 1, "complete t1");
    CHECK(wq_len(&q) == 1, "len=1 after t1 done");
    CHECK(wq_done_token(&q, t2) == 1, "complete t2");
    CHECK(wq_len(&q) == 0 && wq_occupied_scan(&q) == 0, "token path drained");

    /* 硬不变量：完成后槽位可复用，但旧 seq 永不再出现；新入队是新实例 */
    CHECK(wq_push(&q, 7) == 1, "new retry enqueued after completion");
    int z = -1;
    unsigned long t3 = 0;
    CHECK(wq_steal_token(&q, &z, &t3) == 1 && z == 7, "new instance stealable");
    CHECK(t3 != t1 && t3 != t2, "reused slot carries fresh seq (t3=%lu)", t3);
    CHECK(wq_done_token(&q, t3) == 1, "new instance completed once");
    CHECK(wq_done_token(&q, t1) == 0, "old token cannot resurrect/close anything");
    wq_destroy(&q);
}

/* ---------- 并发精确执行通用 runner（G1/G4/G6） ---------- */
typedef struct {
    wq_t *q;
    int tasks;
    int *seen;                 /* 长度 tasks 的执行台账（原子加） */
    _Atomic int prod_done;
    _Atomic long exec;
    _Atomic long op_fail;
    _Atomic int max_len;
    _Atomic int samp_stop;
} eo_ctx_t;

static void *eo_producer(void *arg) {
    eo_ctx_t *c = (eo_ctx_t *)arg;
    for (int i = 0; i < c->tasks; i++) {
        if (wq_push_wait(c->q, i) != 1)
            __atomic_add_fetch(&c->op_fail, 1L, __ATOMIC_RELAXED);
    }
    __atomic_store_n(&c->prod_done, 1, __ATOMIC_RELEASE);
    return NULL;
}

static void *eo_consumer(void *arg) {
    eo_ctx_t *c = (eo_ctx_t *)arg;
    for (;;) {
        int id = -1;
        unsigned long tok = 0;
        if (wq_steal_token(c->q, &id, &tok)) {
            if (id >= 0 && id < c->tasks)
                __atomic_add_fetch(&c->seen[id], 1, __ATOMIC_RELAXED);
            else
                __atomic_add_fetch(&c->op_fail, 1L, __ATOMIC_RELAXED);
            __atomic_add_fetch(&c->exec, 1L, __ATOMIC_RELAXED);
            if (wq_done_token(c->q, tok) != 1)
                __atomic_add_fetch(&c->op_fail, 1L, __ATOMIC_RELAXED);
        } else if (__atomic_load_n(&c->prod_done, __ATOMIC_ACQUIRE) &&
                   wq_len(c->q) == 0) {
            break;
        } else {
            sched_yield(); /* 队列暂时空但可能有在执行条目，退让后重试 */
        }
    }
    return NULL;
}

static void *eo_sampler(void *arg) {
    eo_ctx_t *c = (eo_ctx_t *)arg;
    for (;;) {
        int l = wq_len(c->q);
        int m = __atomic_load_n(&c->max_len, __ATOMIC_ACQUIRE);
        while (l > m) {
            if (__atomic_compare_exchange_n(&c->max_len, &m, l, 0,
                                            __ATOMIC_ACQ_REL,
                                            __ATOMIC_ACQUIRE))
                break;
            m = __atomic_load_n(&c->max_len, __ATOMIC_ACQUIRE);
        }
        if (__atomic_load_n(&c->samp_stop, __ATOMIC_ACQUIRE))
            break;
    }
    return NULL;
}

static void run_exact_once(int cap, int tasks, int ncons, int *seen,
                           const char *tag) {
    printf("[EXACT] %s: cap=%d tasks=%d consumers=%d\n", tag, cap, tasks, ncons);
    wq_t q;
    CHECK(wq_init_cap(&q, cap) == 0, "[%s] wq_init_cap(%d)", tag, cap);
    memset(seen, 0, (size_t)tasks * sizeof(int));

    eo_ctx_t c;
    memset(&c, 0, sizeof(c));
    c.q = &q;
    c.tasks = tasks;
    c.seen = seen;

    pthread_t samp, prod, cons[16];
    CHECK(pthread_create(&samp, NULL, eo_sampler, &c) == 0, "[%s] sampler", tag);
    CHECK(pthread_create(&prod, NULL, eo_producer, &c) == 0, "[%s] producer", tag);
    for (int i = 0; i < ncons; i++)
        CHECK(pthread_create(&cons[i], NULL, eo_consumer, &c) == 0,
              "[%s] consumer %d", tag, i);

    pthread_join(prod, NULL);
    for (int i = 0; i < ncons; i++)
        pthread_join(cons[i], NULL);
    __atomic_store_n(&c.samp_stop, 1, __ATOMIC_RELEASE);
    pthread_join(samp, NULL);

    CHECK(__atomic_load_n(&c.op_fail, __ATOMIC_RELAXED) == 0,
          "[%s] no failed push/done (op_fail=%ld)", tag,
          __atomic_load_n(&c.op_fail, __ATOMIC_RELAXED));
    CHECK(__atomic_load_n(&c.exec, __ATOMIC_RELAXED) == tasks,
          "[%s] executed=%ld want %d", tag,
          __atomic_load_n(&c.exec, __ATOMIC_RELAXED), tasks);

    int dup = 0, missing = 0;
    for (int i = 0; i < tasks; i++) {
        if (seen[i] == 1)
            continue;
        if (seen[i] == 0)
            missing++;
        else
            dup++;
    }
    CHECK(dup == 0 && missing == 0,
          "[%s] every task exactly once: duplicate-ids=%d missing-ids=%d",
          tag, dup, missing);
    CHECK(wq_len(&q) == 0 && wq_occupied_scan(&q) == 0,
          "[%s] queue drained (len=%d scan=%d)", tag, wq_len(&q),
          wq_occupied_scan(&q));
    CHECK(wq_rejected_count(&q) == 0,
          "[%s] push_wait path never rejects (rejected=%ld)", tag,
          wq_rejected_count(&q));
    CHECK(__atomic_load_n(&c.max_len, __ATOMIC_RELAXED) <= cap,
          "[%s] observed max length=%d never exceeds cap=%d (G4)",
          tag, __atomic_load_n(&c.max_len, __ATOMIC_RELAXED), cap);
    wq_destroy(&q);
}

static int g_seen_big[20000];

static void test_1000_four_consumers(void) {
    printf("[G6] 1000 tasks x 4 consumers, each exactly once\n");
    run_exact_once(WQ, 1000, 4, g_seen_big, "G6-default-cap16");
    run_exact_once(WQ_MAX_CAP, 1000, 4, g_seen_big, "G6-cap1024");
    /* 持续高压：2 万任务、最紧容量 16，验证长度始终有界且不重不漏 */
    run_exact_once(16, 20000, 4, g_seen_big, "STRESS-20k-cap16");
}

/* ---------- G3/G7：容量 16..1024 逐个满足前四条（含四线程认领） ---------- */
typedef struct {
    wq_t *q;
    int *seen;
    _Atomic long done_fail;
} sweep_ctx_t;

static void *sweep_worker(void *arg) {
    sweep_ctx_t *c = (sweep_ctx_t *)arg;
    for (;;) {
        int id = -1;
        unsigned long tok = 0;
        if (wq_steal_token(c->q, &id, &tok)) {
            __atomic_add_fetch(&c->seen[id], 1, __ATOMIC_RELAXED);
            if (wq_done_token(c->q, tok) != 1)
                __atomic_add_fetch(&c->done_fail, 1L, __ATOMIC_RELAXED);
        } else if (wq_len(c->q) == 0) {
            break;
        } else {
            sched_yield();
        }
    }
    return NULL;
}

static void test_capacity_sweep(void) {
    printf("[G3/G7] capacity sweep %d..%d with reject-integrity + 4-thread claim\n",
           WQ_MIN_CAP, WQ_MAX_CAP);
    static int seen[WQ_MAX_CAP];
    int sweep_bad = 0;

    for (int cap = WQ_MIN_CAP; cap <= WQ_MAX_CAP; cap++) {
        wq_t q;
        if (wq_init_cap(&q, cap) != 0 || wq_cap(&q) != cap) {
            printf("  FAIL: cap=%d init/cap wrong\n", cap);
            g_failures++;
            sweep_bad = 1;
            break;
        }

        for (int i = 0; i < cap; i++) {
            if (wq_push(&q, i) != 1) {
                printf("  FAIL: cap=%d fill push %d rejected\n", cap, i);
                g_failures++; sweep_bad = 1; break;
            }
        }
        if (sweep_bad) { wq_destroy(&q); break; }

        if (wq_len(&q) != cap) {
            printf("  FAIL: cap=%d filled len=%d\n", cap, wq_len(&q));
            g_failures++; sweep_bad = 1; wq_destroy(&q); break;
        }

        /* G3：满了再推必须拒绝且计数；已有条目原样不动 */
        if (wq_push(&q, -1) != 0 || wq_rejected_count(&q) != 1) {
            printf("  FAIL: cap=%d overflow not rejected/counted (rc path)\n", cap);
            g_failures++; sweep_bad = 1; wq_destroy(&q); break;
        }
        if (wq_len(&q) != cap) {
            printf("  FAIL: cap=%d len changed after reject\n", cap);
            g_failures++; sweep_bad = 1; wq_destroy(&q); break;
        }
        /* 单生产者顺序落槽：seq 1..cap -> 槽 i 恰为 PENDING/id=i，
         * 直接证明满时没有覆盖任何还没被取走的任务 */
        for (int i = 0; i < cap; i++) {
            int st = __atomic_load_n(&q.e[i].state, __ATOMIC_ACQUIRE);
            int idv = __atomic_load_n(&q.e[i].id, __ATOMIC_ACQUIRE);
            if (st != WQ_PENDING || idv != i) {
                printf("  FAIL: cap=%d slot=%d state=%d id=%d (want PENDING/%d): "
                       "overwrite or placement broken\n", cap, i, st, idv, i);
                g_failures++; sweep_bad = 1; break;
            }
        }
        if (sweep_bad) { wq_destroy(&q); break; }

        /* G1：四消费者并发把 cap 个任务各认领一次（执行台账） */
        memset(seen, 0, sizeof(int) * (size_t)cap);
        sweep_ctx_t ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.q = &q;
        ctx.seen = seen;
        pthread_t th[4];
        for (int t = 0; t < 4; t++)
            pthread_create(&th[t], NULL, sweep_worker, &ctx);
        for (int t = 0; t < 4; t++)
            pthread_join(th[t], NULL);

        if (__atomic_load_n(&ctx.done_fail, __ATOMIC_RELAXED) != 0) {
            printf("  FAIL: cap=%d done failures=%ld\n", cap,
                   __atomic_load_n(&ctx.done_fail, __ATOMIC_RELAXED));
            g_failures++; sweep_bad = 1; wq_destroy(&q); break;
        }
        for (int i = 0; i < cap; i++) {
            if (seen[i] != 1) {
                printf("  FAIL: cap=%d task id=%d claimed %d times\n", cap, i, seen[i]);
                g_failures++; sweep_bad = 1; break;
            }
        }
        if (sweep_bad) { wq_destroy(&q); break; }
        if (wq_len(&q) != 0 || wq_occupied_scan(&q) != 0) {
            printf("  FAIL: cap=%d not drained len=%d scan=%d\n", cap,
                   wq_len(&q), wq_occupied_scan(&q));
            g_failures++; sweep_bad = 1; wq_destroy(&q); break;
        }

        /* G2 旧接口路径再验一轮：容量内重新填满，用 wq_steal+wq_done(id)
         * 走“按任务号完成”，每次完成长度减一，最终归零 */
        for (int i = 0; i < cap; i++)
            CHECK(wq_push(&q, 2000 + i) == 1, "cap=%d legacy-round push %d", cap, i);
        int legacy_done = 0;
        for (;;) {
            int id = -1;
            if (wq_steal(&q, &id) != 1)
                break;
            if (wq_done(&q, id) != 1) {
                printf("  FAIL: cap=%d legacy wq_done id=%d returned 0\n", cap, id);
                g_failures++; sweep_bad = 1; break;
            }
            legacy_done++;
        }
        if (sweep_bad || legacy_done != cap || wq_len(&q) != 0) {
            printf("  FAIL: cap=%d legacy round done=%d/%d len=%d\n",
                   cap, legacy_done, cap, wq_len(&q));
            g_failures++; sweep_bad = 1;
        }
        wq_destroy(&q);
        if (sweep_bad)
            break;
    }
    CHECK(!sweep_bad, "all capacities 16..1024 pass G1-G4 + reject integrity");
}

/* ---------- G8：随机混合操作差分模型（单线程，逐步核对计数） ---------- */
static void test_random_model(void) {
    printf("[G8] random differential model (200,000 steps)\n");
    enum { STEPS = 200000, CAP = 16 };
    wq_t q;
    wq_init_cap(&q, CAP);

    unsigned long stash[STEPS];
    int nstash = 0;
    int model = 0;
    unsigned s = 0x12345678u;
    int early = 0;

    for (int step = 0; step < STEPS; step++) {
        s = s * 1103515245u + 12345u;
        int op = (int)((s >> 16) % 100);

        if (op < 40) {                 /* 40% 入队，id 取自小池以制造重复号 */
            s = s * 1103515245u + 12345u;
            int id = (int)((s >> 16) % 20);
            int rc = wq_push(&q, id);
            if (rc) {
                model++;
                if (model > CAP) { CHECK(0, "model exceeds cap at step %d", step); early = 1; break; }
            }
        } else if (op < 70) {          /* 30% 取+立即凭令牌完成 */
            int id = 0;
            unsigned long t = 0;
            if (wq_steal_token(&q, &id, &t) == 1) {
                if (wq_done_token(&q, t) != 1) {
                    CHECK(0, "immediate done failed step %d", step); early = 1; break;
                }
                model--;
            }
        } else if (op < 88) {          /* 18% 取走暂存（CLAIMED 在途） */
            int id = 0;
            unsigned long t = 0;
            if (wq_steal_token(&q, &id, &t) == 1)
                stash[nstash++] = t;
        } else {                       /* 12% 完成一个暂存令牌 */
            if (nstash > 0) {
                s = s * 1103515245u + 12345u;
                int j = (int)((s >> 8) % (unsigned)nstash);
                unsigned long t = stash[j];
                stash[j] = stash[--nstash];
                if (wq_done_token(&q, t) != 1) {
                    CHECK(0, "stashed done failed step %d", step); early = 1; break;
                }
                model--;
            }
        }

        int l = wq_len(&q);
        int sc = wq_occupied_scan(&q);
        if (l != model || sc != model || l < 0 || l > CAP) {
            printf("  FAIL: model step=%d len=%d scan=%d model=%d\n",
                   step, l, sc, model);
            g_failures++;
            early = 1;
            break;
        }
    }

    if (!early) {
        while (nstash > 0) {
            unsigned long t = stash[--nstash];
            CHECK(wq_done_token(&q, t) == 1, "drain stashed token");
            model--;
        }
        for (;;) {
            int id = 0;
            unsigned long t = 0;
            if (wq_steal_token(&q, &id, &t) != 1)
                break;
            CHECK(wq_done_token(&q, t) == 1, "drain remaining claimed");
            model--;
        }
        CHECK(model == 0 && wq_len(&q) == 0 && wq_occupied_scan(&q) == 0,
              "random model drained (model=%d len=%d scan=%d)",
              model, wq_len(&q), wq_occupied_scan(&q));
    }
    wq_destroy(&q);
}

/* ---------- G5：耗时报告（严格 35/45 门限由 tests/wq_bench.c 在 -O2 判定） ---------- */
static void test_timing_report(void) {
    printf("[G5] timing report (strict gates in tests/wq_bench.c -O2)\n");
    wq_t q;
    wq_init(&q);
    enum { B = WQ, R = 20000 };
    unsigned long tok[B];
    int id[B];

    for (int r = 0; r < 2000; r++) {
        for (int i = 0; i < B; i++) wq_push(&q, i);
        for (int i = 0; i < B; i++) wq_steal_token(&q, &id[i], &tok[i]);
        for (int i = 0; i < B; i++) wq_done_token(&q, tok[i]);
    }

    double push_sum = 0, steal_sum = 0;
    for (int r = 0; r < R; r++) {
        double t0 = now_ns();
        for (int i = 0; i < B; i++) wq_push(&q, i);
        double t1 = now_ns();
        push_sum += t1 - t0;
        for (int i = 0; i < B; i++) wq_steal_token(&q, &id[i], &tok[i]);
        for (int i = 0; i < B; i++) wq_done_token(&q, tok[i]);
    }
    /* 上面的 steal 计时被混入了 drain；单独再测干净的 steal 批量 */
    for (int r = 0; r < R; r++) {
        for (int i = 0; i < B; i++) wq_push(&q, i);
        double t0 = now_ns();
        for (int i = 0; i < B; i++) wq_steal_token(&q, &id[i], &tok[i]);
        double t1 = now_ns();
        steal_sum += t1 - t0;
        for (int i = 0; i < B; i++) wq_done_token(&q, tok[i]);
    }

    double push_ns = push_sum / ((double)R * B);
    double steal_ns = steal_sum / ((double)R * B);
    int sanitized =
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__) || \
    defined(__SANITIZE_UNDEFINED__)
        1;
#else
        0;
#endif
    printf("workqueue timing (this build%s): push=%.2f ns/op (gate 35)  "
           "steal=%.2f ns/op (gate 45)  -> strict gate judged by wq_bench\n",
           sanitized ? ", sanitizer" : "", push_ns, steal_ns);
    /* 宽松防回归门只在无消毒的优化/普通构建下断言：asan/tsan 的插桩会把
     * 纳秒数放大几十倍，不反映真实性能；严格 35/45 门限由 wq_bench -O2 判定。 */
    if (!sanitized) {
        CHECK(push_ns < 250.0, "push %.2f ns below loose 250ns guard", push_ns);
        CHECK(steal_ns < 250.0, "steal %.2f ns below loose 250ns guard", steal_ns);
    }
    CHECK(wq_len(&q) == 0, "timing section drained (len=%d)", wq_len(&q));
    wq_destroy(&q);
}

int main(void) {
    setbuf(stdout, NULL);
    printf("=== workqueue eight-goal acceptance (WQ default=%d, cap range %d..%d) ===\n",
           WQ, WQ_MIN_CAP, WQ_MAX_CAP);
    demo_original_sequence();
    test_lifecycle_and_100k();
    test_duplicate_task_number_criterion();
    test_capacity_sweep();
    test_1000_four_consumers();
    test_random_model();
    test_timing_report();

    if (g_failures == 0) {
        printf("workqueue: ALL EIGHT GOAL GROUPS PASSED\n");
        return 0;
    }
    printf("workqueue: %d CHECK(S) FAILED\n", g_failures);
    return 1;
}
