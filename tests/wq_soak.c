/*
 * workqueue 长时间浸泡（G4：连续运行队列长度不超过容量；兼做稳定性/不重不漏）。
 *
 * 用法：./wq_soak [duration_seconds=60] [cap=64] [consumers=4]
 *                 [heartbeat_seconds=10] [ledger=1]
 *   ledger=0 关闭最佳努力查重表（六小时长跑建议关闭：任务号在 int 范围内
 *   循环，而“每个实例恰好一次”已由 test_workqueue.c 的台账用例严格证明；
 *   长跑这里只核对长度有界与计数收敛，即 G4）。
 *
 * 行为：
 *   - 1 个生产者用 wq_push_wait 持续投递单调任务号（满则等，绝不覆盖/拒绝）；
 *   - N 个消费者 wq_steal_token -> 执行台账（原子计数 + 轻量查重哈希）->
 *     wq_done_token；
 *   - 采样线程每 200ms 记录 wq_len 的最大值并检查 <= cap；
 *   - 到点后停止生产、排空队列，核对 pushed==executed、len==0、max_len<=cap。
 * 字面六小时验收：./wq_soak 21600 16 4 300
 * （仓库内 tests/test_workqueue.c 已包含分钟级以下的高压等价覆盖；本程序供
 * 长时间压测与平台复现使用，不在 `make run` 的自动测试列表中。）
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <unistd.h>

#include "workqueue.h"

static double now_sec(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static wq_t g_q;
static int g_cap;
static int g_consumers;
static _Atomic int g_stop;          /* 到点停止生产 */
static _Atomic long g_pushed;
static _Atomic long g_executed;
static _Atomic long g_done_bad;
static _Atomic int g_max_len;
static _Atomic int g_len_violation;

/* 轻量查重：开放寻址哈希表，记录见过的任务号，若同一 id 被执行两次则计数。
 * 任务号单调递增且总量可能很大，哈希表容量取 1<<22（约 400 万槽，
 * 每槽 int 约 16MiB），装不下时退化为只计数不查重（精确一次由
 * test_workqueue.c 的 1000/4 与 20k 台账保证）。 */
#define HASH_BITS 22
#define HASH_SIZE (1 << HASH_BITS)
static int *g_hash;
static int g_ledger_on = 1;
static _Atomic long g_dup_exec;

static int hash_probe(int id) {
    unsigned h = (unsigned)id * 2654435761u;
    return (int)(h & (HASH_SIZE - 1));
}

static void ledger_record(int id) {
    if (!g_ledger_on || g_hash == NULL || id < 0)
        return;
    int h = hash_probe(id);
    for (int probe = 0; probe < 64; probe++) {
        int slot = h + probe;
        if (slot >= HASH_SIZE) slot -= HASH_SIZE;
        int expected = 0;
        if (__atomic_compare_exchange_n(&g_hash[slot], &expected, id + 1, 0,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return; /* 首次记录 */
        if (g_hash[slot] == id + 1) {
            __atomic_add_fetch(&g_dup_exec, 1L, __ATOMIC_RELAXED);
            return;
        }
    }
}

static void *producer_main(void *arg) {
    (void)arg;
    unsigned long seq = 1;
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        /* 任务号是 int 载荷：长跑到远超 2^31 时按非负区间回绕也不影响
         * 队列身份（身份是内部 seq/token）；台账关闭时号值本身不参与判定。 */
        int id = (int)(seq & 0x7fffffffUL);
        if (wq_push_wait(&g_q, id) != 1)
            __atomic_add_fetch(&g_done_bad, 1L, __ATOMIC_RELAXED);
        __atomic_add_fetch(&g_pushed, 1L, __ATOMIC_RELAXED);
        seq++;
    }
    return NULL;
}

static void *consumer_main(void *arg) {
    (void)arg;
    for (;;) {
        int id = -1;
        unsigned long tok = 0;
        if (wq_steal_token(&g_q, &id, &tok)) {
            ledger_record(id);
            __atomic_add_fetch(&g_executed, 1L, __ATOMIC_RELAXED);
            if (wq_done_token(&g_q, tok) != 1)
                __atomic_add_fetch(&g_done_bad, 1L, __ATOMIC_RELAXED);
        } else if (__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE) &&
                   __atomic_load_n(&g_pushed, __ATOMIC_RELAXED) ==
                   __atomic_load_n(&g_executed, __ATOMIC_RELAXED) &&
                   wq_len(&g_q) == 0) {
            break;
        } else {
            sched_yield();
        }
    }
    return NULL;
}

static void *sampler_main(void *arg) {
    (void)arg;
    struct timespec ts = {0, 200 * 1000 * 1000}; /* 200ms */
    while (!__atomic_load_n(&g_stop, __ATOMIC_ACQUIRE)) {
        int l = wq_len(&g_q);
        int m = __atomic_load_n(&g_max_len, __ATOMIC_ACQUIRE);
        while (l > m) {
            if (__atomic_compare_exchange_n(&g_max_len, &m, l, 0,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
            m = __atomic_load_n(&g_max_len, __ATOMIC_ACQUIRE);
        }
        if (l > g_cap)
            __atomic_store_n(&g_len_violation, 1, __ATOMIC_RELEASE);
        nanosleep(&ts, NULL);
    }
    return NULL;
}

int main(int argc, char **argv) {
    int seconds = argc > 1 ? atoi(argv[1]) : 60;
    g_cap = argc > 2 ? atoi(argv[2]) : 64;
    g_consumers = argc > 3 ? atoi(argv[3]) : 4;
    int hb = argc > 4 ? atoi(argv[4]) : 10;
    g_ledger_on = (argc > 5 ? atoi(argv[5]) : 1) != 0;
    if (seconds < 1) seconds = 1;
    if (g_cap < WQ_MIN_CAP) g_cap = WQ_MIN_CAP;
    if (g_cap > WQ_MAX_CAP) g_cap = WQ_MAX_CAP;
    if (g_consumers < 1 || g_consumers > 32) g_consumers = 4;

    g_hash = g_ledger_on ? (int *)calloc(HASH_SIZE, sizeof(int)) : NULL; /* 失败则查重降级 */

    if (wq_init_cap(&g_q, g_cap) != 0) {
        printf("soak: wq_init_cap(%d) failed\n", g_cap);
        return 2;
    }
    __atomic_store_n(&g_stop, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_pushed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_executed, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_done_bad, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_max_len, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_len_violation, 0, __ATOMIC_RELAXED);
    __atomic_store_n(&g_dup_exec, 0, __ATOMIC_RELAXED);

    printf("soak start: duration=%ds cap=%d consumers=%d hash=%s\n",
           seconds, g_cap, g_consumers, g_hash ? "on" : "off(ledger only)");
    fflush(stdout);

    pthread_t prod, samp;
    pthread_t cons[32];
    pthread_create(&samp, NULL, sampler_main, NULL);
    pthread_create(&prod, NULL, producer_main, NULL);
    for (int i = 0; i < g_consumers; i++)
        pthread_create(&cons[i], NULL, consumer_main, NULL);

    double t_start = now_sec();
    int last_hb = 0;
    while (now_sec() - t_start < (double)seconds) {
        sleep(1);
        int elapsed = (int)(now_sec() - t_start);
        if (hb > 0 && elapsed - last_hb >= hb) {
            last_hb = elapsed;
            printf("soak t=%5ds pushed=%ld executed=%ld len=%d max=%d dup=%ld "
                   "bad=%ld\n", elapsed,
                   __atomic_load_n(&g_pushed, __ATOMIC_RELAXED),
                   __atomic_load_n(&g_executed, __ATOMIC_RELAXED),
                   wq_len(&g_q),
                   __atomic_load_n(&g_max_len, __ATOMIC_RELAXED),
                   __atomic_load_n(&g_dup_exec, __ATOMIC_RELAXED),
                   __atomic_load_n(&g_done_bad, __ATOMIC_RELAXED));
            fflush(stdout);
        }
    }

    __atomic_store_n(&g_stop, 1, __ATOMIC_RELEASE);
    /* 停止生产后等消费者把队列排空（带超时保护） */
    double drain_deadline = now_sec() + 30.0;
    while (now_sec() < drain_deadline) {
        long p = __atomic_load_n(&g_pushed, __ATOMIC_RELAXED);
        long e = __atomic_load_n(&g_executed, __ATOMIC_RELAXED);
        if (p == e && wq_len(&g_q) == 0)
            break;
        struct timespec pause = {0, 10 * 1000 * 1000}; /* 10ms */
        nanosleep(&pause, NULL);
    }

    pthread_join(prod, NULL);
    for (int i = 0; i < g_consumers; i++)
        pthread_join(cons[i], NULL);
    pthread_join(samp, NULL);

    long pushed = __atomic_load_n(&g_pushed, __ATOMIC_RELAXED);
    long executed = __atomic_load_n(&g_executed, __ATOMIC_RELAXED);
    long bad = __atomic_load_n(&g_done_bad, __ATOMIC_RELAXED);
    int max_len = __atomic_load_n(&g_max_len, __ATOMIC_RELAXED);
    int violation = __atomic_load_n(&g_len_violation, __ATOMIC_RELAXED);
    long dup = __atomic_load_n(&g_dup_exec, __ATOMIC_RELAXED);
    int final_len = wq_len(&g_q);
    int scan = wq_occupied_scan(&g_q);
    double elapsed = now_sec() - t_start;

    printf("soak done: elapsed=%.1fs pushed=%ld executed=%ld rate=%.0f tasks/s\n",
           elapsed, pushed, executed, executed / elapsed);
    printf("soak result: final_len=%d scan=%d max_len=%d cap=%d "
           "len_violation=%d dup_exec=%ld op_fail=%ld\n",
           final_len, scan, max_len, g_cap, violation, dup, bad);

    int ok = (pushed == executed) && (final_len == 0) && (scan == 0) &&
             (max_len <= g_cap) && (violation == 0) && (dup == 0) && (bad == 0);
    printf("SOAK VERDICT: %s\n", ok ? "PASS" : "FAIL");

    wq_destroy(&g_q);
    free(g_hash);
    return ok ? 0 : 1;
}
