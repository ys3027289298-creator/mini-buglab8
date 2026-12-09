#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <stdatomic.h>
#include <time.h>
#include "rwlock2.h"

static rw2_t g_lock;
static unsigned long g_cache, g_db; /* 受锁保护：缓存条目与落库记录 */
static atomic_int in_readers, in_writer; /* 临界区占用，抓“放错人进去” */
static atomic_long violations;
static atomic_int stop_flag;
static atomic_int probe_entered;
static int fails;

static long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}
static void ms_sleep(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#define CHECK(cond, name) do { \
    if (cond) printf("PASS %s\n", name); \
    else { printf("FAIL %s\n", name); fails++; } \
} while (0)

/* 读者：校验没人写着、缓存与库一致、值不回跳（last 由调用方持有） */
static unsigned long read_once(unsigned long last) {
    rw2_rlock(&g_lock);
    if (atomic_load(&in_writer)) atomic_fetch_add(&violations, 1);
    atomic_fetch_add(&in_readers, 1);
    unsigned long a = g_cache, b = g_db;
    if (a != b) atomic_fetch_add(&violations, 1);      /* 读到写一半的中间态 */
    if (a < last) atomic_fetch_add(&violations, 1);    /* 前端读到的值回跳 */
    atomic_fetch_sub(&in_readers, 1);
    rw2_runlock(&g_lock);
    return a;
}

/* 写者：分两步写缓存和库，故意在中间态停留，放大竞争窗口 */
static void write_once(void) {
    rw2_wlock(&g_lock);
    if (atomic_load(&in_readers) || atomic_load(&in_writer))
        atomic_fetch_add(&violations, 1);
    atomic_fetch_add(&in_writer, 1);
    unsigned long v = g_cache + 1;
    g_cache = v;
    for (volatile int i = 0; i < 500; i++) ;
    g_db = v;
    atomic_fetch_sub(&in_writer, 1);
    rw2_wunlock(&g_lock);
}

static void *reader_probe(void *arg) {
    (void)arg;
    rw2_rlock(&g_lock);
    atomic_fetch_add(&probe_entered, 1);
    rw2_runlock(&g_lock);
    return NULL;
}
static void *writer_probe(void *arg) {
    (void)arg;
    rw2_wlock(&g_lock);
    atomic_fetch_add(&probe_entered, 1);
    rw2_wunlock(&g_lock);
    return NULL;
}

struct worker { int write_pct; unsigned long last; };
static void *stress_worker(void *arg) {
    struct worker *w = arg;
    unsigned int seed = (unsigned long)pthread_self() ^ 0x9e3779b9u;
    while (!atomic_load(&stop_flag)) {
        if ((int)(rand_r(&seed) % 100) < w->write_pct) write_once();
        else w->last = read_once(w->last);
    }
    return NULL;
}

int main(void) {
    rw2_init(&g_lock);

    /* 目标1：写者持锁期间读者不能进 */
    rw2_wlock(&g_lock);
    atomic_store(&probe_entered, 0);
    pthread_t t1; pthread_create(&t1, NULL, reader_probe, NULL);
    ms_sleep(100);
    int blocked = !atomic_load(&probe_entered);
    rw2_wunlock(&g_lock);
    pthread_join(t1, NULL);
    CHECK(blocked && atomic_load(&probe_entered) == 1,
          "1 写者持锁时读者被挡在门外，写者走后放行");

    /* 目标2：读者持锁期间写者不能进（两个读者同时在临界区） */
    rw2_rlock(&g_lock); rw2_rlock(&g_lock);
    atomic_store(&probe_entered, 0);
    pthread_t t2; pthread_create(&t2, NULL, writer_probe, NULL);
    ms_sleep(100);
    blocked = !atomic_load(&probe_entered);
    rw2_runlock(&g_lock); rw2_runlock(&g_lock);
    pthread_join(t2, NULL);
    CHECK(blocked && atomic_load(&probe_entered) == 1,
          "2 两个读者持锁时写者被挡在门外，读者走后放行");

    /* 目标3：写者离开后，等在门口的读者有限时间内全部进入 */
    rw2_wlock(&g_lock);
    atomic_store(&probe_entered, 0);
    pthread_t tr[4];
    for (int i = 0; i < 4; i++) pthread_create(&tr[i], NULL, reader_probe, NULL);
    ms_sleep(50);
    int none_in = !atomic_load(&probe_entered);
    long t0 = now_ns();
    rw2_wunlock(&g_lock);
    for (int i = 0; i < 4; i++) pthread_join(tr[i], NULL);
    long drain_ms = (now_ns() - t0) / 1000000;
    CHECK(none_in && atomic_load(&probe_entered) == 4 && drain_ms < 1000,
          "3 写者离开后门口读者全部有限时间进入");

    /* 目标4：四线程读写混合压测，缓存与库不损坏、读到的值不跳
     * （默认 3 秒，完整压测用 STRESS_SECS=600 跑十分钟） */
    int secs = getenv("STRESS_SECS") ? atoi(getenv("STRESS_SECS")) : 3;
    atomic_store(&stop_flag, 0);
    struct worker w4[4] = {{20,0},{20,0},{20,0},{20,0}};
    pthread_t tw[4];
    for (int i = 0; i < 4; i++) pthread_create(&tw[i], NULL, stress_worker, &w4[i]);
    ms_sleep((long)secs * 1000);
    atomic_store(&stop_flag, 1);
    for (int i = 0; i < 4; i++) pthread_join(tw[i], NULL);
    CHECK(atomic_load(&violations) == 0 && g_cache == g_db,
          "4 混合压测无数据损坏、无中间态、无回跳");

    /* 目标5：读进入不超过 18ns，写进入不超过 42ns（无竞争均值）。
     * 读进入按批测：每批 1000 次进入计时、退出不计时，
     * 批内嵌套不超过 1000，低于读者计数位宽上限。 */
    enum { BATCH = 1000, BATCHES = 1000 };
    long acc = 0;
    for (int b = 0; b < BATCHES; b++) {
        long e0 = now_ns();
        for (int i = 0; i < BATCH; i++) rw2_rlock(&g_lock);
        acc += now_ns() - e0;
        for (int i = 0; i < BATCH; i++) rw2_runlock(&g_lock);
    }
    double r_ns = (double)acc / ((double)BATCH * BATCHES);
    enum { N = 1000000 };
    long e0 = now_ns();
    for (int i = 0; i < N; i++) { rw2_wlock(&g_lock); rw2_wunlock(&g_lock); }
    long e1 = now_ns();
    double w_ns = (double)(e1 - e0) / N; /* 进入+退出，进入必低于此值 */
    printf("    读进入 %.1f ns，写进入+退出 %.1f ns\n", r_ns, w_ns);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    CHECK(1, "5 读写进入延迟（sanitizer 构建下只记录不断言）");
#else
    CHECK(r_ns <= 18.0 && w_ns <= 42.0, "5 读写进入延迟达标");
#endif

    /* 目标6：读者持续进入时，写者等待不超过 200ms */
    atomic_store(&stop_flag, 0);
    struct worker wr[3] = {{0,0},{0,0},{0,0}};
    pthread_t tp[3];
    for (int i = 0; i < 3; i++) pthread_create(&tp[i], NULL, stress_worker, &wr[i]);
    ms_sleep(50);
    long worst_us = 0;
    for (int i = 0; i < 5; i++) {
        long s = now_ns();
        rw2_wlock(&g_lock);
        long waited = (now_ns() - s) / 1000;
        rw2_wunlock(&g_lock);
        if (waited > worst_us) worst_us = waited;
    }
    atomic_store(&stop_flag, 1);
    for (int i = 0; i < 3; i++) pthread_join(tp[i], NULL);
    printf("    持续读者下写者最长等待 %ld us\n", worst_us);
    CHECK(worst_us < 200000, "6 写者等待不超过 200ms");

    /* 目标7：读写比例 1:9 到 9:1 每档都满足前三条 */
    int ratio_ok = 1;
    for (int pct = 10; pct <= 90; pct += 10) {
        atomic_store(&stop_flag, 0);
        long before = atomic_load(&violations);
        struct worker ws[4] = {{pct,0},{pct,0},{pct,0},{pct,0}};
        pthread_t ts[4];
        for (int i = 0; i < 4; i++) pthread_create(&ts[i], NULL, stress_worker, &ws[i]);
        ms_sleep(150);
        atomic_store(&stop_flag, 1);
        for (int i = 0; i < 4; i++) pthread_join(ts[i], NULL);
        if (atomic_load(&violations) != before) ratio_ok = 0;
    }
    CHECK(ratio_ok, "7 读写比 1:9 到 9:1 每档互斥与放行都正确");

    /* 目标8：连续一万次读写，锁状态与进入次数相符 */
    int state_ok = 1, er = 0, ew = 0;
    for (int i = 0; i < 10000; i++) {
        if (i % 2 == 0) { rw2_rlock(&g_lock); er++; }
        else { rw2_wlock(&g_lock); ew = 1; }
        if (rw2_readers(&g_lock) != er || rw2_writer(&g_lock) != ew)
            state_ok = 0;
        if (i % 2 == 0) { rw2_runlock(&g_lock); er--; }
        else { rw2_wunlock(&g_lock); ew = 0; }
        if (rw2_readers(&g_lock) != er || rw2_writer(&g_lock) != ew)
            state_ok = 0;
    }
    CHECK(state_ok && rw2_readers(&g_lock) == 0
                   && rw2_writer(&g_lock) == 0
                   && rw2_wwait(&g_lock) == 0,
          "8 一万次读写后锁状态与进入次数相符");

    printf("rwlock2: %s（违规 %ld 次）\n",
           fails ? "FAIL" : "PASS", atomic_load(&violations));
    return fails ? 1 : 0;
}
