/*
 * rwspin 读写自旋锁 —— 题面八条的独立验收套件 + 服务端配置路径场景。
 *
 * 只依赖修复后的 include/rwspin.h 与 src/rwspin.c（C11 + GCC 原子）。
 *
 * 用法：
 *   ./rwspin_accept fast       秒级~分钟级：八条全部严格判定（原生 -O2）
 *   ./rwspin_accept full       完整规格：读者 1..64、比例九档、
 *                              四线程混合压测 RWS_STRESS_SEC 秒（默认 600），
 *                              写者 >=100，等待统计按批汇总
 *   ./rwspin_accept latency    只做 20ns/50ns 延迟标定（可用
 *                              RWS_R_NS_LIMIT / RWS_W_NS_LIMIT 覆盖阈值）
 *   ./rwspin_accept scenario    配置服务 + 数据库锁表落盘 + 持有者 JSON 接口
 *                              + 定时任务批量汇总（约 3 秒）
 *
 * 退出码：0 全部通过；1 有验收失败；2 用法/构建问题。
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <sched.h>
#include "rwspin.h"

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

/* ---------------- 基础工具 ---------------- */

static int g_fail;
static int g_verbose = 1;

#define OK(cond, name) do {                                                        \
    if (cond) { printf("[PASS] %s\n", name); }                                     \
    else { printf("[FAIL] %s\n", name); g_fail++; }                                \
} while (0)

static long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long)ts.tv_sec * 1000000000L + ts.tv_nsec;
}
static void sleep_ms(long ms) {
    struct timespec ts = { ms / 1000, (ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
static void sleep_us(long us) {
    struct timespec ts = { 0, us * 1000L };
    nanosleep(&ts, NULL);
}
static int env_int(const char *k, int d) { const char *s = getenv(k); return s ? atoi(s) : d; }
static double env_dbl(const char *k, double d) { const char *s = getenv(k); return s ? atof(s) : d; }

#if defined(__x86_64__) || defined(__i386__)
static inline uint64_t tsc(void) { unsigned aux; return __rdtscp(&aux); }
static double tsc_ns_per_cyc(void) {
    uint64_t c0 = tsc(); long n0 = now_ns(); sleep_ms(20);
    uint64_t c1 = tsc(); long n1 = now_ns();
    return (double)(n1 - n0) / (double)(c1 - c0);
}
static int cmp_u64(const void *a, const void *b) {
    uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
    return (x > y) - (x < y);
}
#endif

/* ---------------- 不变量预言机与配置模型 ---------------- */

static rws_t g_lk;
static unsigned long g_cache, g_db;          /* 受 rwspin 保护：配置缓存 / 库表值 */
static atomic_long g_violations;
static atomic_int g_in_readers, g_in_writer;
static atomic_long g_writer_count;
static atomic_long g_wait_max_ns;            /* 压测中观测到的写者最长等待 */

static void note_wait(long ns) {
    long cur = atomic_load(&g_wait_max_ns);
    while (ns > cur && !atomic_compare_exchange_weak(&g_wait_max_ns, &cur, ns)) { }
}

/* ---------------- 探针/流线程（与 tests/test_rwspin.c 同构） ---------------- */

struct probe_arg { rws_t *lk; atomic_int started, entered, done; };
static void *probe_reader(void *p) {
    struct probe_arg *a = p;
    atomic_store(&a->started, 1);
    rws_rlock(a->lk);
    atomic_store(&a->entered, 1);
    rws_unlock(a->lk);
    atomic_store(&a->done, 1);
    return NULL;
}
static void probe_init(struct probe_arg *a, rws_t *l) {
    a->lk = l;
    atomic_init(&a->started, 0); atomic_init(&a->entered, 0); atomic_init(&a->done, 0);
}
static int wait_started(struct probe_arg *a) {
    for (int i = 0; i < 3000 && !atomic_load(&a->started); i++) sleep_ms(1);
    return atomic_load(&a->started) != 0;
}

struct stream_arg { rws_t *lk; atomic_int *stop; atomic_long *reads; };
static void *stream_reader(void *p) {
    struct stream_arg *a = p;
    while (!atomic_load(a->stop)) {
        rws_rlock(a->lk);
        atomic_fetch_add(a->reads, 1);
        for (volatile int i = 0; i < 8; i++) { }
        rws_unlock(a->lk);
    }
    return NULL;
}

struct wonce_arg { rws_t *lk; atomic_int got; atomic_long wait_ns; };
static void *writer_once(void *p) {
    struct wonce_arg *a = p;
    long t = now_ns();
    rws_wlock(a->lk);
    atomic_store(&a->wait_ns, now_ns() - t);
    atomic_store(&a->got, 1);
    rws_unlock(a->lk);
    return NULL;
}

struct whold_arg { rws_t *lk; atomic_int held, release; };
static void *writer_hold(void *p) {
    struct whold_arg *a = p;
    rws_wlock(a->lk);
    atomic_store(&a->held, 1);
    while (!atomic_load(&a->release)) sleep_ms(1);
    rws_unlock(a->lk);
    return NULL;
}

/*
 * 单档门禁，返回失败掩码（0 通过）。n = 该档持续读者数。
 * C3 的 200ms 判定始终严格（本套件只在原生构建运行）。
 */
enum { E_PEND=1<<0, E_DRAIN=1<<1, E_C1SAMP=1<<2, E_C1JOIN=1<<3,
       E_WACT=1<<4, E_C2WIN=1<<5, E_C2JOIN=1<<6, E_WAIT=1<<7, E_CLEAN=1<<8,
       E_START=1<<9 };

static int tier_gate(int n, int c3_rounds, long *worst_out) {
    rws_t L; rws_init(&L);
    atomic_int stop; atomic_init(&stop, 0);
    atomic_long reads; atomic_init(&reads, 0);
    pthread_t st[64]; struct stream_arg sa[64];
    for (int i = 0; i < n; i++) {
        sa[i].lk = &L; sa[i].stop = &stop; sa[i].reads = &reads;
        pthread_create(&st[i], NULL, stream_reader, &sa[i]);
    }
    sleep_ms(5);
    int err = 0;

    /* C1 */
    rws_rlock(&L);
    struct wonce_arg wo; wo.lk = &L;
    atomic_init(&wo.got, 0); atomic_init(&wo.wait_ns, 0);
    pthread_t wt; pthread_create(&wt, NULL, writer_once, &wo);
    for (int i = 0; i < 3000 && rws_wpending(&L) == 0; i++) sleep_ms(1);
    if (rws_wpending(&L) == 0) err |= E_PEND;
    for (int i = 0; i < 3000 && rws_readers(&L) != 1; i++) sleep_ms(1);
    if (rws_readers(&L) != 1) err |= E_DRAIN;

    struct probe_arg pa; probe_init(&pa, &L);
    pthread_t pt; pthread_create(&pt, NULL, probe_reader, &pa);
    if (!wait_started(&pa)) err |= E_START;
    int samp = 1; long rb = atomic_load(&reads);
    for (int k = 0; k < 4; k++) { sleep_ms(2);
        if (atomic_load(&pa.entered) || rws_readers(&L) != 1) samp = 0; }
    if (atomic_load(&reads) != rb) samp = 0;
    if (!samp) err |= E_C1SAMP;

    rws_unlock(&L);
    pthread_join(wt, NULL); pthread_join(pt, NULL);
    if (!atomic_load(&wo.got) || !atomic_load(&pa.entered)) err |= E_C1JOIN;

    /* C2 */
    struct whold_arg wh; wh.lk = &L;
    atomic_init(&wh.held, 0); atomic_init(&wh.release, 0);
    pthread_t wht; pthread_create(&wht, NULL, writer_hold, &wh);
    for (int i = 0; i < 3000 && !rws_writer_active(&L); i++) sleep_ms(1);
    if (!rws_writer_active(&L)) err |= E_WACT;
    struct probe_arg pb; probe_init(&pb, &L);
    pthread_t pbt; pthread_create(&pbt, NULL, probe_reader, &pb);
    if (!wait_started(&pb)) err |= E_START;
    sleep_ms(8);
    if (atomic_load(&pb.entered) || !rws_writer_active(&L) || rws_readers(&L) != 0)
        err |= E_C2WIN;
    atomic_store(&wh.release, 1);
    pthread_join(wht, NULL); pthread_join(pbt, NULL);
    if (!atomic_load(&pb.entered)) err |= E_C2JOIN;

    /* C3 */
    long worst = 0;
    for (int r = 0; r < c3_rounds; r++) {
        long t = now_ns();
        rws_wlock(&L);
        long w = now_ns() - t;
        rws_unlock(&L);
        if (w > worst) worst = w;
        note_wait(w);
    }
    if (worst > 200000000L) err |= E_WAIT;
    if (worst > *worst_out) *worst_out = worst;

    atomic_store(&stop, 1);
    for (int i = 0; i < n; i++) pthread_join(st[i], NULL);
    rws_snapshot_t sn; rws_snapshot(&L, &sn);
    if (sn.readers || sn.writer_active || sn.wpending) err |= E_CLEAN;
    return err;
}

/* ---------------- 四线程混合压测（C4/C6） ---------------- */

struct worker_arg {
    int id, write_pct;
    atomic_int *stop;
    atomic_long *wcount;
};

static void *mixed_worker(void *p) {
    struct worker_arg *w = p;
    unsigned seed = (unsigned)(uintptr_t)pthread_self() ^ (unsigned)(w->id * 0x9e3779b9u);
    while (!atomic_load(w->stop)) {
        if ((int)(rand_r(&seed) % 100) < w->write_pct) {
            long t = now_ns();
            rws_wlock(&g_lk);
            long waited = now_ns() - t;
            note_wait(waited);
            if (atomic_load(&g_in_readers) || atomic_load(&g_in_writer))
                atomic_fetch_add(&g_violations, 1);
            atomic_fetch_add(&g_in_writer, 1);
            unsigned long v = g_cache + 1;
            g_cache = v;
            for (volatile int i = 0; i < 16; i++) { }
            g_db = v; /* 配置发布：缓存与库表同值（锁内完成，读者看不到中间态） */
            atomic_fetch_sub(&g_in_writer, 1);
            rws_unlock(&g_lk);
            atomic_fetch_add(w->wcount, 1);
            atomic_fetch_add(&g_writer_count, 1);
        } else {
            rws_rlock(&g_lk);
            if (atomic_load(&g_in_writer)) atomic_fetch_add(&g_violations, 1);
            atomic_fetch_add(&g_in_readers, 1);
            unsigned long a = g_cache, b = g_db;
            if (a != b) atomic_fetch_add(&g_violations, 1);
            atomic_fetch_sub(&g_in_readers, 1);
            rws_unlock(&g_lk);
        }
    }
    return NULL;
}

static long run_mixed_seconds(int secs, int pct) {
    atomic_store(&g_violations, 0);
    atomic_store(&g_writer_count, 0);
    atomic_store(&g_wait_max_ns, 0);
    g_cache = g_db = 0;
    atomic_int stop; atomic_init(&stop, 0);
    atomic_long wc; atomic_init(&wc, 0);
    pthread_t th[4]; struct worker_arg wa[4];
    for (int i = 0; i < 4; i++) {
        wa[i].id = i; wa[i].write_pct = pct; wa[i].stop = &stop; wa[i].wcount = &wc;
        pthread_create(&th[i], NULL, mixed_worker, &wa[i]);
    }
    sleep_ms((long)secs * 1000);
    atomic_store(&stop, 1);
    for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
    return atomic_load(&g_writer_count);
}

/* ---------------- 延迟标定（C5） ---------------- */

static int run_latency(double r_limit, double w_limit) {
    rws_t L; rws_init(&L);
    int ok = 1;
    double r_best = 1e18, wpair_best = 1e18, wmed_best = 1e18;
    for (int round = 0; round < 7; round++) {
        enum { RB = 1000, RBATCH = 2000 };
        long acc = 0;
        for (int b = 0; b < RBATCH; b++) {
            long e0 = now_ns();
            for (int i = 0; i < RB; i++) rws_rlock(&L);
            long e1 = now_ns(); acc += e1 - e0;
            for (int i = 0; i < RB; i++) rws_unlock(&L);
        }
        double r_ns = (double)acc / ((double)RB * RBATCH);
        enum { WN = 1000000 };
        long e0 = now_ns();
        for (int i = 0; i < WN; i++) { rws_wlock(&L); rws_unlock(&L); }
        long e1 = now_ns();
        double wpair = (double)(e1 - e0) / WN;
        if (r_ns < r_best) r_best = r_ns;
        if (wpair < wpair_best) wpair_best = wpair;
#if defined(__x86_64__) || defined(__i386__)
        enum { LN = 100001 };
        static uint64_t cyc[LN];
        for (int i = 0; i < LN; i++) {
            uint64_t t0 = tsc(); rws_wlock(&L); uint64_t t1 = tsc();
            cyc[i] = t1 - t0; rws_unlock(&L);
        }
        qsort(cyc, LN, sizeof(uint64_t), cmp_u64);
        double wmed = (double)cyc[LN / 2] * tsc_ns_per_cyc();
        if (wmed < wmed_best) wmed_best = wmed;
#endif
        printf("    latency round %d: read %.2f ns  write+unlock %.2f ns/pair"
#if defined(__x86_64__) || defined(__i386__)
               "  write-entry median %.2f ns"
#endif
               "\n", round + 1, r_ns, wpair
#if defined(__x86_64__) || defined(__i386__)
               , wmed
#endif
        );
    }
    printf("    best: read %.2f ns (limit %.0f)；write+unlock %.2f ns/pair (entry limit %.0f)；"
           "write-entry median best %.2f ns\n", r_best, r_limit, wpair_best, w_limit, wmed_best);
    if (!(r_best <= r_limit)) { printf("[FAIL] C5 读进入 %.2f > %.0f ns\n", r_best, r_limit); g_fail++; ok = 0; }
    /* 写进入 <= 阈值：进入+退出的对均值是更保守的上界 */
    if (!(wpair_best <= w_limit)) { printf("[FAIL] C5 写进入(保守按对) %.2f > %.0f ns\n", wpair_best, w_limit); g_fail++; ok = 0; }
#if defined(__x86_64__) || defined(__i386__)
    if (!(wmed_best <= w_limit)) { printf("[FAIL] C5 写进入 rdtsc 中位 %.2f > %.0f ns\n", wmed_best, w_limit); g_fail++; ok = 0; }
#endif
    if (ok) printf("[PASS] C5 读进入<=%.0fns、写进入<=%.0fns（多轮最优/中位）\n", r_limit, w_limit);
    return ok;
}

/* ---------------- 服务端场景：配置路径 / 锁表落库 / 持有者接口 / 批量统计 ---------------- */

#define STAT_CAP 65536
struct batch_stats {
    pthread_mutex_t mu;
    atomic_int stop;
    long samples; long sum_ns; long max_ns;      /* 自上次批汇总以来的累计 */
    long ring[STAT_CAP];                        /* 简单环形样本（ns） */
    int ring_head, ring_len;
    long batches;
    long total_samples;
    long report_max;
};

static void stat_record(struct batch_stats *s, long ns) {
    pthread_mutex_lock(&s->mu);
    s->samples++; s->sum_ns += ns; if (ns > s->max_ns) s->max_ns = ns;
    s->ring[s->ring_head] = ns;
    s->ring_head = (s->ring_head + 1) % STAT_CAP;
    if (s->ring_len < STAT_CAP) s->ring_len++;
    pthread_mutex_unlock(&s->mu);
}

static void *batch_scheduler(void *p) {
    struct batch_stats *s = p;
    while (!atomic_load(&s->stop)) {
        sleep_ms(100); /* 定时任务：每 100ms 按批汇总一次 */
        pthread_mutex_lock(&s->mu);
        if (s->samples == 0) { pthread_mutex_unlock(&s->mu); continue; }
        long n = s->samples, sum = s->sum_ns, mx = s->max_ns;
        s->total_samples += n; s->batches++;
        if (mx > s->report_max) s->report_max = mx;
        s->samples = 0; s->sum_ns = 0; s->max_ns = 0;
        pthread_mutex_unlock(&s->mu);
        if (g_verbose)
            printf("    [batch] 第 %ld 批：%ld 个等待样本，平均 %.1f ns，最大 %ld ns\n",
                   s->batches, n, (double)sum / (double)n, mx);
    }
    return NULL;
}

struct lock_db {
    pthread_mutex_t mu;   /* 模拟数据库锁表的写入串行化 */
    FILE *csv;            /* 可选落盘 CSV */
    long rows;
};

static void lockdb_grant(struct lock_db *db, char mode, unsigned long tid,
                         long req_id, long wait_ns) {
    pthread_mutex_lock(&db->mu);
    db->rows++;
    if (db->csv)
        fprintf(db->csv, "%ld,%c,%lu,%ld,%ld\n", db->rows, mode, tid, req_id, wait_ns);
    pthread_mutex_unlock(&db->mu);
}

struct scenario_ctx {
    rws_t *lk;
    struct lock_db *db;
    struct batch_stats *st;
    atomic_int stop;
    atomic_long req_seq;
    atomic_long api_polls;
    atomic_long api_bad;
    atomic_ulong writer_tid;   /* 当前写持有者线程 id，供前端接口展示 */
};

static void *config_writer(void *p) {
    struct scenario_ctx *c = p;
    unsigned long tid = (unsigned long)pthread_self();
    while (!atomic_load(&c->stop)) {
        long req = atomic_fetch_add(&c->req_seq, 1) + 1;
        /* 先发布持有者 tid 再加锁：快照一旦看到 WACTIVE，tid 必然已就绪 */
        atomic_store(&c->writer_tid, tid);
        long t = now_ns();
        rws_wlock(c->lk);
        long w = now_ns() - t;
        stat_record(c->st, w);
        g_cache++; g_db = g_cache; /* 配置发布：缓存与锁表/配置库同事务语义 */
        lockdb_grant(c->db, 'W', tid, req, w);
        rws_unlock(c->lk);
        atomic_store(&c->writer_tid, 0);
        sleep_us(300); /* 模拟一次配置发布 + 落库的真实耗时，给锁表限速 */
    }
    return NULL;
}

static void *config_reader(void *p) {
    struct scenario_ctx *c = p;
    while (!atomic_load(&c->stop)) {
        long t = now_ns();
        rws_rlock(c->lk);
        long w = now_ns() - t;
        stat_record(c->st, w);
        unsigned long a = g_cache, b = g_db;
        if (a != b) atomic_fetch_add(&g_violations, 1);
        rws_unlock(c->lk);
        (void)w;
        sleep_us(20); /* 模拟一次配置查询的业务间隔 */
    }
    return NULL;
}

/* 前端接口：基于“同一次”快照渲染当前持有者 JSON，避免两次采样之间状态变化 */
static void render_holder_json(const rws_snapshot_t *s, unsigned long writer_tid,
                               char *buf, size_t cap) {
    if (s->writer_active) {
        if (writer_tid)
            snprintf(buf, cap,
                     "{\"lock\":\"server-config\",\"mode\":\"writer\","
                     "\"readers\":%d,\"pending_writers\":%d,\"holder\":\"tid=%lu\"}",
                     s->readers, s->wpending, writer_tid);
        else
            snprintf(buf, cap,
                     "{\"lock\":\"server-config\",\"mode\":\"writer\","
                     "\"readers\":%d,\"pending_writers\":%d,\"holder\":\"writer\"}",
                     s->readers, s->wpending);
    } else {
        snprintf(buf, cap,
                 "{\"lock\":\"server-config\",\"mode\":\"%s\","
                 "\"readers\":%d,\"pending_writers\":%d,\"holder\":null}",
                 s->readers ? "readers" : "free", s->readers, s->wpending);
    }
}

static void *frontend_poller(void *p) {
    struct scenario_ctx *c = p;
    char json[256];
    while (!atomic_load(&c->stop)) {
        rws_snapshot_t s;
        rws_snapshot(c->lk, &s); /* 接口展示与校验共用这一次快照 */
        unsigned long holder = atomic_load(&c->writer_tid);
        render_holder_json(&s, holder, json, sizeof json);
        atomic_fetch_add(&c->api_polls, 1);
        /* 接口不变量：写者位与读者数互斥；JSON 的 mode 必须与快照一致 */
        if (s.writer_active && s.readers != 0) atomic_fetch_add(&c->api_bad, 1);
        const char *expect = s.writer_active ? "\"mode\":\"writer\""
                           : s.readers > 0  ? "\"mode\":\"readers\""
                                            : "\"mode\":\"free\"";
        if (!strstr(json, expect)) atomic_fetch_add(&c->api_bad, 1);
        sleep_ms(2); /* 前端 2ms 轮询一次 */
    }
    return NULL;
}

static int run_scenario(long ms) {
    printf("---- 服务端配置路径场景（%ld ms）----\n", ms);
    rws_t lk; rws_init(&lk);
    atomic_store(&g_violations, 0);
    g_cache = g_db = 0;

    struct lock_db db;
    memset(&db, 0, sizeof db);
    pthread_mutex_init(&db.mu, NULL);
    const char *path = getenv("RWS_LOCKTABLE_PATH");
    if (path && *path) {
        db.csv = fopen(path, "w");
        if (db.csv) fprintf(db.csv, "seq,mode,holder_tid,req_id,wait_ns\n");
        printf("    锁表落盘：%s（csv=%s）\n", path, db.csv ? "已打开" : "打开失败");
    }

    struct batch_stats bs;
    memset(&bs, 0, sizeof bs);
    pthread_mutex_init(&bs.mu, NULL);
    atomic_init(&bs.stop, 0);

    struct scenario_ctx c;
    c.lk = &lk; c.db = &db; c.st = &bs;
    atomic_init(&c.stop, 0);
    atomic_init(&c.req_seq, 0);
    atomic_init(&c.api_polls, 0);
    atomic_init(&c.api_bad, 0);
    atomic_init(&c.writer_tid, 0);

    pthread_t sched;
    pthread_create(&sched, NULL, batch_scheduler, &bs);
    pthread_t tw, tr[2], tf;
    pthread_create(&tw, NULL, config_writer, &c);
    for (int i = 0; i < 2; i++) pthread_create(&tr[i], NULL, config_reader, &c);
    pthread_create(&tf, NULL, frontend_poller, &c);

    sleep_ms(ms);
    atomic_store(&c.stop, 1);
    atomic_store(&bs.stop, 1); /* 通知批汇总定时任务退出 */
    pthread_join(tw, NULL);
    for (int i = 0; i < 2; i++) pthread_join(tr[i], NULL);
    pthread_join(tf, NULL);
    pthread_join(sched, NULL);

    pthread_mutex_destroy(&bs.mu);
    pthread_mutex_destroy(&db.mu);
    if (db.csv) fclose(db.csv);

    long polls = atomic_load(&c.api_polls), bad = atomic_load(&c.api_bad);
    long violations = atomic_load(&g_violations);
    printf("    前端接口轮询 %ld 次，自相矛盾 %ld；锁表落库 %ld 行；"
           "批汇总 %ld 批 / 样本 %ld / 批内最大等待 %ld ns\n",
           polls, bad, db.rows, bs.batches, bs.total_samples, bs.report_max);
    char demo[256];
    rws_snapshot_t end_snap;
    rws_snapshot(&lk, &end_snap);
    render_holder_json(&end_snap, 0, demo, sizeof demo);
    printf("    持有者接口样例：%s\n", demo);

    int ok = polls > 100 && bad == 0 && violations == 0 && db.rows > 0
             && bs.batches >= 2 && bs.total_samples > 0;
    OK(ok, "S1 配置路径读写互斥、锁表落库、持有者接口自洽、等待统计按批汇总");
    return ok;
}

/* ---------------- 各模式入口 ---------------- */

static int mode_fast(void) {
    long worst = 0;
    int rc = 0;

    /* C1/C2 确定性门禁（轻量独立探针，各跑一次完整协议） */
    {
        rws_t L; rws_init(&L);
        rws_rlock(&L);
        struct wonce_arg wo; wo.lk = &L;
        atomic_init(&wo.got, 0); atomic_init(&wo.wait_ns, 0);
        pthread_t wt; pthread_create(&wt, NULL, writer_once, &wo);
        for (int i = 0; i < 2000 && rws_wpending(&L) == 0; i++) sleep_ms(1);
        struct probe_arg pa; probe_init(&pa, &L);
        pthread_t pt; pthread_create(&pt, NULL, probe_reader, &pa);
        wait_started(&pa); sleep_ms(12);
        int blocked = !atomic_load(&pa.entered) && rws_wpending(&L) >= 1
                      && rws_readers(&L) == 1;
        rws_unlock(&L);
        pthread_join(wt, NULL); pthread_join(pt, NULL);
        OK(blocked && atomic_load(&wo.got) && atomic_load(&pa.entered),
           "C1 写者等待时新读者不能进");
        if (!(blocked && atomic_load(&wo.got) && atomic_load(&pa.entered))) rc = 1;
    }
    {
        rws_t L; rws_init(&L);
        struct whold_arg wh; wh.lk = &L;
        atomic_init(&wh.held, 0); atomic_init(&wh.release, 0);
        pthread_t wht; pthread_create(&wht, NULL, writer_hold, &wh);
        for (int i = 0; i < 2000 && !rws_writer_active(&L); i++) sleep_ms(1);
        struct probe_arg pb; probe_init(&pb, &L);
        pthread_t pbt; pthread_create(&pbt, NULL, probe_reader, &pb);
        wait_started(&pb); sleep_ms(12);
        int blocked = !atomic_load(&pb.entered) && rws_writer_active(&L)
                      && rws_readers(&L) == 0;
        atomic_store(&wh.release, 1);
        pthread_join(wht, NULL); pthread_join(pbt, NULL);
        OK(blocked && atomic_load(&pb.entered), "C2 写者进入后新读者要等");
        if (!(blocked && atomic_load(&pb.entered))) rc = 1;
    }

    /* C3：8 持续读者下 11 轮写者等待 */
    {
        rws_t L; rws_init(&L);
        atomic_int stop; atomic_init(&stop, 0);
        atomic_long reads; atomic_init(&reads, 0);
        pthread_t st[8]; struct stream_arg sa[8];
        for (int i = 0; i < 8; i++) { sa[i].lk=&L; sa[i].stop=&stop; sa[i].reads=&reads;
            pthread_create(&st[i], NULL, stream_reader, &sa[i]); }
        sleep_ms(100);
        long wmax = 0;
        for (int i = 0; i < 11; i++) { long t=now_ns(); rws_wlock(&L); long w=now_ns()-t; rws_unlock(&L);
            if (w > wmax) wmax = w; }
        atomic_store(&stop, 1);
        for (int i = 0; i < 8; i++) pthread_join(st[i], NULL);
        printf("    C3 8 读者写者最长等待 %.3f ms\n", wmax / 1e6);
        OK(wmax <= 200000000L, "C3 写者等待不超过 200ms");
        if (wmax > worst) worst = wmax;
        if (wmax > 200000000L) rc = 1;
    }

    /* C5 延迟（先于长压测，机器状态干净） */
    if (!run_latency(env_dbl("RWS_R_NS_LIMIT", 20.0), env_dbl("RWS_W_NS_LIMIT", 50.0))) rc = 1;

    /* C4+C6 快速混合压测 5s，写者配额 >=100 */
    rws_init(&g_lk);
    long wn = run_mixed_seconds(env_int("RWS_FAST_STRESS_SEC", 5), 50);
    long viol = atomic_load(&g_violations);
    printf("    C4/C6 快速混合 5s：写者 %ld 次，违规 %ld，观测最长等待 %.3f ms\n",
           wn, viol, atomic_load(&g_wait_max_ns) / 1e6);
    OK(viol == 0 && g_cache == g_db, "C4 读者与写者不能同时进、配置值一致");
    OK(wn >= 100, "C6 四线程混合压测写者至少拿到 100 次（快速档）");
    if (viol || g_cache != g_db || wn < 100) rc = 1;

    /* C7：读者数 1..64 每档 */
    {
        long tw = 0; int all = 1, badn = -1, badmask = 0;
        for (int n = 1; n <= 64; n++) {
            int e = tier_gate(n, 3, &tw);
            if (e) { all = 0; badn = n; badmask = e; break; }
        }
        printf("    C7 读者 1..64：%s；各档 C3 最长 %.3f ms%s\n",
               all ? "64 档全部通过" : "失败", tw / 1e6,
               all ? "" : "（见掩码）");
        OK(all, "C7 读者数 1..64 每一档都满足前三条");
        if (!all) { printf("    失败档 n=%d mask=0x%x\n", badn, badmask); rc = 1; }
        if (tw > worst) worst = tw;
    }

    /* C8：比例 1:9..9:1 九档 */
    {
        long tw = 0; int all = 1, badp = -1, badmask = 0;
        for (int pct = 10; pct <= 90; pct += 10) {
            rws_init(&g_lk);
            /* 每档 120ms 该比例流量（C4 互斥/一致性） */
            atomic_store(&g_violations, 0);
            atomic_int stop; atomic_init(&stop, 0);
            atomic_long wc; atomic_init(&wc, 0);
            pthread_t th[4]; struct worker_arg wa[4];
            for (int i = 0; i < 4; i++) { wa[i].id=i; wa[i].write_pct=pct;
                wa[i].stop=&stop; wa[i].wcount=&wc; pthread_create(&th[i],NULL,mixed_worker,&wa[i]); }
            sleep_ms(120);
            atomic_store(&stop, 1);
            for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
            long v = atomic_load(&g_violations);
            long gw = 0; int e = tier_gate(4, 3, &gw);
            if (gw > tw) tw = gw;
            if (v != 0 || e || gw > 200000000L) { all = 0; badp = pct; badmask = e; break; }
        }
        printf("    C8 比例九档：%s；门禁最长 %.3f ms\n", all ? "全部通过" : "失败", tw / 1e6);
        OK(all, "C8 读写比例 1:9..9:1 每一档都满足前四条");
        if (!all) { printf("    失败比例 写占比=%d%% mask=0x%x\n", badp, badmask); rc = 1; }
        if (tw > worst) worst = tw;
    }

    /* 场景 */
    if (!run_scenario(2000)) rc = 1;

    printf("==== rwspin fast 验收：%s（全局写者最长等待 %.3f ms）====\n",
           rc ? "存在失败" : "RWS_ACCEPT_OK", worst / 1e6);
    return rc;
}

static int mode_full(void) {
    int secs = env_int("RWS_STRESS_SEC", 600);
    long worst = 0, rc = 0;

    /* 门禁与扫描（完整轮次/窗口） */
    {
        long tw = 0; int all = 1, badn = -1, mask = 0;
        for (int n = 1; n <= 64; n++) {
            int e = tier_gate(n, 5, &tw);
            if (e) { all = 0; badn = n; mask = e; break; }
        }
        OK(all, "F-C7 读者数 1..64 每档满足前三条（每档 5 轮计时）");
        if (!all) { printf("    失败 n=%d mask=0x%x\n", badn, mask); rc = 1; }
        if (tw > worst) worst = tw;
    }
    {
        long tw = 0; int all = 1, badp = -1;
        for (int pct = 10; pct <= 90; pct += 10) {
            rws_init(&g_lk);
            atomic_store(&g_violations, 0);
            atomic_int stop; atomic_init(&stop, 0);
            atomic_long wc; atomic_init(&wc, 0);
            pthread_t th[4]; struct worker_arg wa[4];
            for (int i = 0; i < 4; i++) { wa[i].id=i; wa[i].write_pct=pct;
                wa[i].stop=&stop; wa[i].wcount=&wc; pthread_create(&th[i],NULL,mixed_worker,&wa[i]); }
            sleep_ms(300);
            atomic_store(&stop, 1);
            for (int i = 0; i < 4; i++) pthread_join(th[i], NULL);
            long v = atomic_load(&g_violations);
            long gw = 0; int e = tier_gate(4, 5, &gw);
            if (gw > tw) tw = gw;
            if (v || e || gw > 200000000L) { all = 0; badp = pct; break; }
        }
        OK(all, "F-C8 比例 1:9..9:1 九档满足前四条（每档 300ms 流量）");
        if (!all) { printf("    失败比例 写占比=%d%%\n", badp); rc = 1; }
        if (tw > worst) worst = tw;
    }
    if (!run_latency(env_dbl("RWS_R_NS_LIMIT", 20.0), env_dbl("RWS_W_NS_LIMIT", 50.0))) rc = 1;
    if (!run_scenario(3000)) rc = 1;

    /* C6：四线程混合压测整整 secs 秒，写者 >=100，零违规，等待统计 */
    printf("---- F-C6 四线程混合压测 %d 秒（规格 10 分钟、写者>=100）----\n", secs);
    rws_init(&g_lk);
    long wn = run_mixed_seconds(secs, 50);
    long viol = atomic_load(&g_violations);
    long wmax = atomic_load(&g_wait_max_ns);
    printf("    结果：写者获取 %ld 次（门槛 100），违规 %ld，写者最长等待 %.3f ms\n",
           wn, viol, wmax / 1e6);
    OK(wn >= 100, "F-C6 四线程十分钟混合压测写者至少拿到 100 次");
    OK(viol == 0 && g_cache == g_db, "F-C4 长压测无读写并发/无中间态");
    OK(wmax <= 200000000L, "F-C3 长压测写者等待全程不超过 200ms");
    if (wn < 100 || viol || g_cache != g_db || wmax > 200000000L) rc = 1;

    printf("==== rwspin full 验收：%s ====\n", rc ? "存在失败" : "RWS_ACCEPT_OK");
    return rc;
}

int main(int argc, char **argv) {
    const char *mode = argc > 1 ? argv[1] : "fast";
    if (strcmp(mode, "latency") == 0)
        return run_latency(env_dbl("RWS_R_NS_LIMIT", 20.0),
                            env_dbl("RWS_W_NS_LIMIT", 50.0)) ? 0 : 1;
    if (strcmp(mode, "scenario") == 0) {
        rws_init(&g_lk);
        return run_scenario(env_int("RWS_SCENARIO_MS", 3000)) ? 0 : 1;
    }
    if (strcmp(mode, "full") == 0) return mode_full();
    if (strcmp(mode, "fast") == 0) return mode_fast();
    fprintf(stderr, "unknown mode: %s（fast|full|latency|scenario）\n", mode);
    return 2;
}
