/*
 * test_seqlock4 —— 顺序锁全指标验收
 *
 * 验收项（对应需求 1~8）：
 *   1. 每次成功读到的多个字段属于同一个版本；
 *   2. 多写者并发下仍然同版本；
 *   3. 读端一致性判据能捕获每一次与读窗口交叠的中间写（统计重试次数）；
 *   4. 写者之间存在全序：提交版本号恰好是 1..N，每个版本只属于一个写者；
 *   5. 读/写（持锁临界区）p99 ≤ 50ns；
 *   6. 一千万次读写中零"历史不存在的组合"；
 *   7. 字段数 2/3/4/5 每档都过；
 *   8. 写者 2/4/8/16 每档都过。
 *
 * 版本编码：版本 v 的第 i 个字段恒为 v*100+i。读到一组字段后，
 * 若它们不能还原出同一个 v，就是跨版本拼接；若 v>N 则历史上从未存在。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <stdint.h>
#include <stdatomic.h>

#include "seqlock4.h"
#include "cfgsnap.h"

/* ---------------- 计时：x86 用带栅栏的 TSC，其它平台回退 clock_gettime ---------------- */

static double   g_ns_per_cycle = 1.0;  /* 周期 -> 纳秒 */
static uint64_t g_timer_overhead;      /* 两次采样本身的开销 */

#if defined(__x86_64__) || defined(__i386__)
static inline uint64_t now_ticks(void) {
    unsigned aux;
    __builtin_ia32_lfence();
    return (uint64_t)__builtin_ia32_rdtscp(&aux);
}
#else
static inline uint64_t now_ticks(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
#endif

static void calibrate_timer(void) {
#if defined(__x86_64__) || defined(__i386__)
    struct timespec t0, t1;
    uint64_t c0 = now_ticks();
    clock_gettime(CLOCK_MONOTONIC, &t0);
    do { clock_gettime(CLOCK_MONOTONIC, &t1); }
    while ((t1.tv_sec - t0.tv_sec) * 1000000000ll +
           (t1.tv_nsec - t0.tv_nsec) < 40000000); /* 校准窗口 40ms */
    uint64_t c1 = now_ticks();
    uint64_t wall_ns = (uint64_t)((t1.tv_sec - t0.tv_sec) * 1000000000ll +
                                  (t1.tv_nsec - t0.tv_nsec));
    g_ns_per_cycle = (double)wall_ns / (double)(c1 - c0);
#endif
    uint64_t best = UINT64_MAX;
    for (int i = 0; i < 1000; i++) {
        uint64_t a = now_ticks(), b = now_ticks();
        if (b - a < best) best = b - a;
    }
    g_timer_overhead = best;
    printf("timer: %.3f ns/cycle, 采样开销 %llu (%.1f ns)\n",
           g_ns_per_cycle, (unsigned long long)g_timer_overhead,
           g_timer_overhead * g_ns_per_cycle);
}

static inline double ticks_to_ns(uint64_t cyc) {
    return (double)cyc * g_ns_per_cycle;
}

/* ---------------- 采样缓冲与百分位 ---------------- */

#define SAMP_CAP (1u << 16)
typedef struct { uint32_t *buf; size_t n; } samp_t;

static void samp_init(samp_t *s) {
    s->buf = malloc(SAMP_CAP * sizeof(uint32_t));
    s->n = 0;
}
static inline void samp_push(samp_t *s, uint64_t ticks) {
    if (s->n < SAMP_CAP) s->buf[s->n++] = (uint32_t)ticks;
}
static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}
static double samp_ns_at(samp_t *s, double q) {
    if (!s->n) return 0.0;
    qsort(s->buf, s->n, sizeof(uint32_t), cmp_u32);
    size_t i = (size_t)(q * (s->n - 1));
    return ticks_to_ns(s->buf[i]);
}

/* ---------------- 压测上下文 ---------------- */

#define MAX_THREADS 16
#define MAX_F       CFG_MAX_FIELDS

typedef struct {
    sq4_t            lock;
    int              nfields;
    _Atomic int64_t  field[MAX_F];
    int              nwriters, nreaders;
    long             per_writer;
    long             total_writes;
    _Atomic int      stop;
    atomic_ullong    bad_cross;      /* 字段跨版本 */
    atomic_ullong    bad_version;    /* 版本号超出已提交范围 */
    atomic_ullong    reads_ok;
    atomic_ullong    retries;        /* 一致性判据触发的重试 */
    uint64_t        *commit[MAX_THREADS];
    uint64_t        *observed;       /* 读者实际观察到的版本位图 */
    samp_t           read_samp[MAX_THREADS];
    samp_t           held_samp[MAX_THREADS];  /* 持锁临界区（不含排队） */
    samp_t           e2e_samp[MAX_THREADS];   /* 端到端（含排队等锁） */
} stress_t;

static void pin_cpu(int id) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(id % 16, &set);
    sched_setaffinity(0, sizeof(set), &set); /* 绑不上不影响正确性 */
}

typedef struct { stress_t *c; int id; } targ_t;

static void *writer_real(void *p) {
    targ_t *t = p;
    stress_t *c = t->c;
    int id = t->id;
    pin_cpu(id);
    int64_t tmp[MAX_F];
    c->commit[id] = malloc((size_t)c->per_writer * sizeof(uint64_t));
    for (long k = 0; k < c->per_writer; k++) {
        uint64_t t0 = now_ticks();
        sq4_write_begin(&c->lock);
        uint64_t t_enter = now_ticks();
        uint64_t ver = sq4_next_version(&c->lock);
        c->commit[id][k] = ver;
        for (int i = 0; i < c->nfields; i++) {
            tmp[i] = (int64_t)ver * 100 + i;
            atomic_store_explicit(&c->field[i], tmp[i], memory_order_relaxed);
        }
        sq4_write_end(&c->lock);
        uint64_t t1 = now_ticks();
        samp_push(&c->held_samp[id], t1 - t_enter - g_timer_overhead);
        samp_push(&c->e2e_samp[id],  t1 - t0      - g_timer_overhead);
    }
    return NULL;
}

static void *reader_real(void *p) {
    targ_t *t = p;
    stress_t *c = t->c;
    int id = t->id;
    pin_cpu(c->nwriters + id);
    int64_t out[MAX_F];
    while (!atomic_load_explicit(&c->stop, memory_order_relaxed)) {
        uint64_t t0 = now_ticks();
        uint64_t v;
        unsigned attempts = 0;
        do {
            v = sq4_read_begin(&c->lock);
            for (int i = 0; i < c->nfields; i++)
                out[i] = atomic_load_explicit(&c->field[i], memory_order_relaxed);
            attempts++;
        } while (!sq4_read_retry(&c->lock, v));
        uint64_t t1 = now_ticks();
        samp_push(&c->read_samp[id], t1 - t0 - g_timer_overhead);

        int64_t ver = (int64_t)(v / 2);
        bool cross = false;
        for (int i = 0; i < c->nfields; i++)
            if (out[i] != ver * 100 + i) { cross = true; break; }
        if (cross)
            atomic_fetch_add_explicit(&c->bad_cross, 1, memory_order_relaxed);
        if (ver < 0 || (uint64_t)ver > (uint64_t)c->total_writes)
            atomic_fetch_add_explicit(&c->bad_version, 1, memory_order_relaxed);
        else if (ver > 0)
            atomic_fetch_or_explicit(&c->observed[ver >> 6],
                                     1ull << (ver & 63), memory_order_relaxed);
        atomic_fetch_add_explicit(&c->reads_ok, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&c->retries, attempts - 1, memory_order_relaxed);
    }
    return NULL;
}

static void merge_samples(const samp_t *parts, int n, samp_t *out) {
    out->n = 0;
    for (int i = 0; i < n; i++)
        for (size_t k = 0; k < parts[i].n; k++)
            out->buf[out->n++] = parts[i].buf[k];
    qsort(out->buf, out->n, sizeof(uint32_t), cmp_u32);
}

static int run_stress(int W, int R, int F, long total, const char *tag) {
    (void)tag;
    stress_t c;
    memset(&c, 0, sizeof c);
    sq4_init(&c.lock);
    c.nfields = F;
    c.nwriters = W;
    c.nreaders = R;
    c.total_writes = total;
    c.per_writer = total / W;
    atomic_init(&c.stop, 0);
    atomic_init(&c.bad_cross, 0);
    atomic_init(&c.bad_version, 0);
    atomic_init(&c.reads_ok, 0);
    atomic_init(&c.retries, 0);
    for (int i = 0; i < MAX_F; i++)
        atomic_init(&c.field[i], i); /* 版本 0 编码：0*100+i = i */
    c.observed = calloc((size_t)(total >> 6) + 2, sizeof(uint64_t));
    for (int i = 0; i < MAX_THREADS; i++) {
        samp_init(&c.read_samp[i]);
        samp_init(&c.held_samp[i]);
        samp_init(&c.e2e_samp[i]);
    }

    pthread_t rd[MAX_THREADS], wr[MAX_THREADS];
    targ_t   rta[MAX_THREADS], wta[MAX_THREADS];
    for (int i = 0; i < R; i++) { rta[i] = (targ_t){&c, i}; pthread_create(&rd[i], NULL, reader_real, &rta[i]); }
    for (int i = 0; i < W; i++) { wta[i] = (targ_t){&c, i}; pthread_create(&wr[i], NULL, writer_real, &wta[i]); }
    for (int i = 0; i < W; i++) pthread_join(wr[i], NULL);
    atomic_store_explicit(&c.stop, 1, memory_order_relaxed);
    for (int i = 0; i < R; i++) pthread_join(rd[i], NULL);

    /* 全序验证：所有写者提交的版本恰好是 1..N，无重复无空洞 */
    unsigned char *seen = calloc((size_t)total + 1, 1);
    bool order_ok = true;
    for (int i = 0; i < W; i++)
        for (long k = 0; k < c.per_writer; k++) {
            uint64_t v = c.commit[i][k];
            if (v < 1 || v > (uint64_t)total || seen[v]) order_ok = false;
            seen[v] = 1;
        }
    for (long v = 1; v <= total; v++)
        if (!seen[v]) { order_ok = false; break; }

    /* 历史存在性：读者观察到的版本都落在 1..N（位图天然按位标记） */
    unsigned long distinct = 0, max_obs = 0;
    for (long v = 1; v <= total; v++)
        if (c.observed[v >> 6] & (1ull << (v & 63))) { distinct++; max_obs = (unsigned long)v; }

    unsigned long long cross = atomic_load(&c.bad_cross);
    unsigned long long badv  = atomic_load(&c.bad_version);
    unsigned long long rok   = atomic_load(&c.reads_ok);
    unsigned long long rty   = atomic_load(&c.retries);

    samp_t merged;
    merged.buf = malloc((size_t)SAMP_CAP * MAX_THREADS * sizeof(uint32_t));
    double ns[3][5];
    const samp_t *src[3] = { c.read_samp, c.held_samp, c.e2e_samp };
    int parts[3] = { R, W, W };
    for (int kind = 0; kind < 3; kind++) {
        merge_samples(src[kind], parts[kind], &merged);
        ns[kind][0] = ticks_to_ns(merged.buf[0]);
        ns[kind][1] = samp_ns_at(&merged, 0.50);
        ns[kind][2] = samp_ns_at(&merged, 0.99);
        ns[kind][3] = samp_ns_at(&merged, 0.999);
        ns[kind][4] = ticks_to_ns(merged.buf[merged.n - 1]);
    }
    free(merged.buf);

    bool ok = order_ok && cross == 0 && badv == 0;
    printf("[%s] W=%2d R=%d F=%d 写=%ld 读成功=%llu 重试=%llu 观察到版本=%lu(最大%lu)\n",
           ok ? "PASS" : "FAIL", W, R, F, total, rok, rty, distinct, max_obs);
    printf("        跨版本拼接=%llu 不存在版本=%llu 写全序(1..N无重复)=%s\n",
           cross, badv, order_ok ? "是" : "否");
    printf("        读延迟   min/p50/p99/p999/max = %5.1f / %5.1f / %5.1f / %5.1f / %6.1f ns\n",
           ns[0][0], ns[0][1], ns[0][2], ns[0][3], ns[0][4]);
    printf("        写持锁区 min/p50/p99/p999/max = %5.1f / %5.1f / %5.1f / %5.1f / %6.1f ns\n",
           ns[1][0], ns[1][1], ns[1][2], ns[1][3], ns[1][4]);
    printf("        写端到端 min/p50/p99/p999/max = %5.1f / %5.1f / %5.1f / %5.1f / %6.1f ns (含排队)\n",
           ns[2][0], ns[2][1], ns[2][2], ns[2][3], ns[2][4]);

    for (int i = 0; i < W; i++) free(c.commit[i]);
    free(c.observed);
    free(seen);
    for (int i = 0; i < MAX_THREADS; i++) {
        free(c.read_samp[i].buf); free(c.held_samp[i].buf); free(c.e2e_samp[i].buf);
    }
    return ok ? 0 : 1;
}

/* ---------------- 无竞争单线程基准：50ns 硬指标 ---------------- */

static int run_uncontended(void) {
    cfgsnap_t snap;
    cfgsnap_init(&snap, CFG_MAX_FIELDS);
    int64_t in[CFG_MAX_FIELDS], out[CFG_MAX_FIELDS];
    const long N = 1000000;
    samp_t rs, ws;
    samp_init(&rs); samp_init(&ws);

    for (long k = 0; k < N; k++) {
        for (int i = 0; i < CFG_MAX_FIELDS; i++) in[i] = (int64_t)k * 100 + i;
        sq4_write_begin(&snap.lock);
        uint64_t te = now_ticks();
        for (int i = 0; i < snap.nfields; i++)
            atomic_store_explicit(&snap.field[i], in[i], memory_order_relaxed);
        sq4_write_end(&snap.lock);
        uint64_t t1 = now_ticks();
        samp_push(&ws, t1 - te - g_timer_overhead);

        uint64_t t0 = now_ticks();
        uint64_t v;
        do {
            v = sq4_read_begin(&snap.lock);
            for (int i = 0; i < snap.nfields; i++)
                out[i] = atomic_load_explicit(&snap.field[i], memory_order_relaxed);
        } while (!sq4_read_retry(&snap.lock, v));
        t1 = now_ticks();
        samp_push(&rs, t1 - t0 - g_timer_overhead);
        if (out[0] != in[0]) { printf("FAIL: 无竞争基准数据不一致\n"); return 1; }
    }
    double rp99 = samp_ns_at(&rs, 0.99), wp99 = samp_ns_at(&ws, 0.99);
    bool ok = rp99 <= 50.0 && wp99 <= 50.0;
    printf("[%s] 无竞争基准（%d 字段，%ld 次）\n", ok ? "PASS" : "FAIL", CFG_MAX_FIELDS, N);
    printf("        读 min/p50/p99/p999/max = %.1f / %.1f / %.1f / %.1f / %.1f ns\n",
           ticks_to_ns(rs.buf[0]), samp_ns_at(&rs, .5), rp99, samp_ns_at(&rs, .999),
           ticks_to_ns(rs.buf[rs.n - 1]));
    printf("        写 min/p50/p99/p999/max = %.1f / %.1f / %.1f / %.1f / %.1f ns\n",
           ticks_to_ns(ws.buf[0]), samp_ns_at(&ws, .5), wp99, samp_ns_at(&ws, .999),
           ticks_to_ns(ws.buf[ws.n - 1]));
    free(rs.buf); free(ws.buf);
    return ok ? 0 : 1;
}

/* ---------------- 封装层 cfgsnap 正确性（5 字段 / 2 写者 / 100 万写） ---------------- */

typedef struct {
    cfgsnap_t      *s;
    int             id;
    long            n;
    atomic_ullong  *bad;
    atomic_ullong  *reads;
    _Atomic int    *stop;
} carg_t;

static void *wrap_writer(void *p) {
    carg_t *g = p;
    pin_cpu(g->id);
    int64_t f[CFG_MAX_FIELDS];
    for (long k = 0; k < g->n; k++) {
        /* 用写者本地编号做编码基，读者只校验"所有字段同属一版"与版本单调 */
        for (int i = 0; i < g->s->nfields; i++) f[i] = k * 100 + i;
        cfgsnap_update(g->s, f);
    }
    return NULL;
}

static void *wrap_reader(void *p) {
    carg_t *g = p;
    pin_cpu(2 + g->id);
    int64_t out[CFG_MAX_FIELDS];
    uint64_t last = 0;
    while (!atomic_load_explicit(g->stop, memory_order_relaxed)) {
        uint64_t ver = cfgsnap_snapshot(g->s, out);
        int64_t base = out[0] / 100;
        bool cross = false;
        for (int i = 0; i < g->s->nfields; i++)
            if (out[i] != base * 100 + i) { cross = true; break; }
        if (cross) atomic_fetch_add_explicit(g->bad, 1, memory_order_relaxed);
        if (ver < last) atomic_fetch_add_explicit(g->bad, 1, memory_order_relaxed);
        last = ver;
        atomic_fetch_add_explicit(g->reads, 1, memory_order_relaxed);
    }
    return NULL;
}

static int run_wrapper(void) {
    cfgsnap_t snap;
    const int F = 5, W = 2, R = 2;
    const long N = 1000000;
    cfgsnap_init(&snap, F);
    atomic_ullong bad = 0, reads = 0;
    _Atomic int stop = 0;

    pthread_t wr[W], rd[R];
    carg_t wa[W], ra[R];
    for (int i = 0; i < R; i++) {
        ra[i] = (carg_t){&snap, i, N, &bad, &reads, &stop};
        pthread_create(&rd[i], NULL, wrap_reader, &ra[i]);
    }
    for (int i = 0; i < W; i++) {
        wa[i] = (carg_t){&snap, i, N, &bad, &reads, &stop};
        pthread_create(&wr[i], NULL, wrap_writer, &wa[i]);
    }
    for (int i = 0; i < W; i++) pthread_join(wr[i], NULL);
    atomic_store_explicit(&stop, 1, memory_order_relaxed);
    for (int i = 0; i < R; i++) pthread_join(rd[i], NULL);

    unsigned long long b = atomic_load(&bad), r = atomic_load(&reads);
    bool ok = b == 0 && cfgsnap_version(&snap) == (uint64_t)(W * N);
    printf("[%s] cfgsnap 封装：%d 字段 %d 写者 %ld 写/人，读 %llu 次，坏读 %llu，最终版本 %llu（期望 %ld）\n",
           ok ? "PASS" : "FAIL", F, W, N, r, b,
           (unsigned long long)cfgsnap_version(&snap), W * N);
    return ok ? 0 : 1;
}

int main(int argc, char **argv) {
    calibrate_timer();
    int fails = 0;

    if (argc == 4) /* 快速自定义：./test_seqlock4 <写者> <字段> <总写次> */
        return run_stress(atoi(argv[1]), 2, atoi(argv[2]), atol(argv[3]), "custom");

    fails += run_uncontended();

    puts("---- 一千万次头条验收：复现现场（2 写者 2 字段）与最重组态（16 写者 5 字段）----");
    fails += run_stress(2, 2, 2, 10000000, "headline");
    fails += run_stress(16, 2, 5, 10000000, "headline");

    puts("---- 指标 7：字段数 2/3/4/5 每档，2 写者各一千万 ----");
    for (int f = 2; f <= 5; f++)
        fails += run_stress(2, 2, f, 10000000, "fields");

    puts("---- 指标 8：写者 2/4/8/16 每档 ----");
    int ws[] = {2, 4, 8, 16};
    for (size_t i = 0; i < sizeof(ws) / sizeof(ws[0]); i++)
        fails += run_stress(ws[i], 2, 2, 4000000, "writers");

    puts("---- 补充矩阵：单写单读基线与混合档位 ----");
    fails += run_stress(1, 1, 2, 2000000, "baseline");
    fails += run_stress(4, 4, 3, 4000000, "mix");
    fails += run_stress(8, 2, 4, 4000000, "mix");
    fails += run_wrapper();

    printf("\n==== 总结：%s（失败场景 %d）====\n", fails ? "存在失败项" : "全部通过", fails);
    return fails ? 1 : 0;
}
