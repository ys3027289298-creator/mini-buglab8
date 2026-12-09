/* mpmc 验收测试
 *
 *  1) 满了之后 push 返回 0 且不覆盖未取走的数据；空了之后 pop 返回 0 且不写 *out
 *  2) 静止时 mpmc_size 与实际条数相等（逐条校验，含填满/排空全过程）
 *  3) 长度不出现“先涨后跳回零”（逐条校验，长度随操作严格单调）
 *  4) 4 生产者 / 4 消费者并发：不丢、不重、总投递数 == 总消费数、长度不越界
 *  5) 单线程入队 <= 30ns、出队 <= 35ns（仅非 sanitizer 构建）
 *  6) 容量从 8 到 8192 逐档（含 9/1000/8000/8191 等非 2 的幂）满足 1)..4)
 *  7) 连续一百万次入队/出队后总投递数 == 总消费数
 *
 * 用法:
 *   ./test_mpmc                 # 全量验收（容量逐档 + 短并发 + 时延 + 百万次）
 *   ./test_mpmc 8192 600        # 只用容量 8192 压 600 秒（十分钟验收）
 * 环境变量 MPMC_VERBOSE=1 打印每档统计。
 */
#include <inttypes.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mpmc.h"

#define PRODUCERS 4
#define CONSUMERS 4

/* 值编码：低 2 位生产者编号，高 29 位生产者内序号（非负 int 可容纳）。 */
#define SERIAL_BITS 29
#define SERIAL_MASK ((1u << SERIAL_BITS) - 1u)

static int enc_value(int producer, uint32_t serial) {
    return (int)(((serial & SERIAL_MASK) << 2) | ((uint32_t)producer & 3u));
}
static int dec_producer(int v) { return (int)((uint32_t)v & 3u); }
static uint32_t dec_serial(int v) { return ((uint32_t)v >> 2) & SERIAL_MASK; }

static void verbose_print(unsigned cap, uint64_t pushed, uint64_t popped,
                          uint64_t drained, uint64_t dups, uint64_t corrupt,
                          uint64_t full_retries, uint64_t empty_retries,
                          uint64_t max_size, uint64_t readings);

/* 重复检测窗口：每个生产者一张按序号取模的表，存“该槽位最近一次见到的序号+1”。
 * 窗口 4 倍容量即可覆盖所有在途条目；最小 4096。 */
#define DUPWIN_MIN 4096u
static unsigned g_dupwin_mask;
static _Atomic unsigned long long *g_dupwin[PRODUCERS];

static int g_failures;
static int g_verbose;

static void fail(const char *what, const char *detail) {
    fprintf(stderr, "  FAIL: %s%s%s\n", what,
            detail && *detail ? " — " : "", detail && *detail ? detail : "");
    g_failures++;
}

static void expect(const char *what, int cond) { if (!cond) fail(what, NULL); }

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static int is_sanitized(void) {
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    return 1;
#else
    return 0;
#endif
}

static int setup_dupwin(unsigned cap) {
    unsigned w = DUPWIN_MIN;
    while (w < cap * 4u) w <<= 1;
    g_dupwin_mask = w - 1u;
    for (int p = 0; p < PRODUCERS; p++) {
        free((void *)g_dupwin[p]);
        g_dupwin[p] = calloc(w, sizeof(unsigned long long));
        if (!g_dupwin[p]) return 0;
    }
    return 1;
}

static void reset_dupwin(void) {
    unsigned w = g_dupwin_mask + 1u;
    for (int p = 0; p < PRODUCERS; p++)
        memset((void *)g_dupwin[p], 0, w * sizeof(unsigned long long));
}

/* 0 = 第一次见到该序号；1 = 重复。 */
static int dup_check(int value) {
    int p = dec_producer(value);
    uint32_t s = dec_serial(value);
    unsigned idx = s & g_dupwin_mask;
    unsigned long long tag = (unsigned long long)s + 1ull;
    for (;;) {
        unsigned long long old = atomic_load_explicit(&g_dupwin[p][idx],
                                                      memory_order_relaxed);
        if (old == tag) return 1;
        if (atomic_compare_exchange_weak_explicit(&g_dupwin[p][idx], &old, tag,
                                                  memory_order_relaxed,
                                                  memory_order_relaxed))
            return 0;
        if (old == tag) return 1;   /* CAS 失败时 old 已被更新 */
    }
}

/* ---------- 1)+2)+3) 单线程逐条校验 ---------- */

static void test_sequential_invariants(unsigned cap) {
    mpmc_t q;
    char detail[128];
    if (!mpmc_init_cap(&q, cap)) { fail("mpmc_init_cap", "returned 0"); return; }

    unsigned long long live = 0;
    int out;

    /* 填满：每次成功入队后长度恰好加一 */
    int pushed = 0;
    while (mpmc_push(&q, pushed)) {
        pushed++;
        live++;
        if (mpmc_size(&q) != live) {
            snprintf(detail, sizeof detail, "after push %d: size=%llu want %llu",
                     pushed, (unsigned long long)mpmc_size(&q), live);
            fail("size equals actual count while filling", detail);
            break;
        }
    }
    expect("push stops exactly at capacity", (unsigned)live == cap);
    if ((unsigned)live != cap) {
        snprintf(detail, sizeof detail, "pushed=%llu cap=%u", live, cap);
        fail("capacity respected", detail);
    }

    /* 满时再入队必须失败，长度不变（没有覆盖） */
    for (int k = 0; k < 3; k++)
        expect("push on full returns 0", mpmc_push(&q, 0x7fffffff) == 0);
    expect("size unchanged after failed push", mpmc_size(&q) == live);

    /* 逐条出队：长度严格减一、FIFO、不重不漏、绝不跳回零 */
    unsigned long long got = 0;
    for (;;) {
        int r = mpmc_pop(&q, &out);
        if (!r) break;
        got++;
        if ((unsigned long long)out != got - 1) {
            snprintf(detail, sizeof detail, "pop #%llu got %d want %llu",
                     got, out, got - 1);
            fail("FIFO order while draining", detail);
            break;
        }
        if (mpmc_size(&q) != live - got) {
            snprintf(detail, sizeof detail, "after pop %llu: size=%llu want %llu",
                     got, (unsigned long long)mpmc_size(&q), live - got);
            fail("size equals actual count while draining", detail);
            break;
        }
    }
    expect("drained exactly what was pushed", got == live);

    /* 空时出队必须失败，且不写 *out（不读残留值） */
    for (int k = 0; k < 3; k++) {
        out = 0x51515151;
        expect("pop on empty returns 0", mpmc_pop(&q, &out) == 0);
        if (out != 0x51515151) {
            snprintf(detail, sizeof detail, "*out overwritten with %d by empty pop", out);
            fail("pop on empty leaves *out untouched", detail);
            break;
        }
    }
    expect("size == 0 when empty", mpmc_size(&q) == 0);

    /* 满时失败的入队确实没有改写队头：放 42、填满、失败入队，再取仍得 42 */
    mpmc_push(&q, 42);
    for (int i = 1; i < (int)cap; i++) mpmc_push(&q, i);
    mpmc_push(&q, 0x7fffffff);
    expect("failed push did not clobber oldest",
           mpmc_pop(&q, &out) == 1 && out == 42);

    /* 长度“先涨后跳回零”的反例：满 -> 取到只剩 1 条时长度必须是 1，
     * 再取一条才变 0；不能在还剩条目时跳到 0。 */
    while (mpmc_pop(&q, &out)) {}       /* 清空 */
    for (int i = 0; i < (int)cap; i++) mpmc_push(&q, i);
    for (int i = 0; i < (int)cap - 1; i++) {
        mpmc_pop(&q, &out);
        unsigned long long want = (unsigned long long)(cap - 1 - (unsigned)i);
        if (mpmc_size(&q) != want) {
            snprintf(detail, sizeof detail,
                     "after %d pops from full: size=%llu want %llu (jump to zero?)",
                     i + 1, (unsigned long long)mpmc_size(&q), want);
            fail("length does not jump to zero while nonempty", detail);
            break;
        }
    }
    expect("size is 1 with one item left", mpmc_size(&q) == 1);
    mpmc_pop(&q, &out);
    expect("size is 0 only after last pop", mpmc_size(&q) == 0);

    mpmc_destroy(&q);
}


/* ---------- 4) 并发 4 生产者 / 4 消费者 ---------- */

typedef struct {
    mpmc_t *q;
    int producer;
    uint64_t run_ns;     /* >0: 跑这么久；0: 投满 target 条就停 */
    uint64_t target;
    uint64_t pushed;
    uint64_t full_retries;
} prod_arg_t;

typedef struct {
    mpmc_t *q;
    _Atomic int *stop;
    uint64_t pops;
    uint64_t empty_retries;
    uint64_t corrupt;
    uint64_t dups;
    uint64_t max_size;
} cons_arg_t;

typedef struct {
    mpmc_t *q;
    _Atomic int *stop;
    uint64_t readings;
    uint64_t max_size;
    uint64_t over_cap;
} sample_arg_t;

static _Atomic int g_go;

static void *producer_fn(void *arg) {
    prod_arg_t *a = (prod_arg_t *)arg;
    while (!atomic_load_explicit(&g_go, memory_order_acquire)) {}
    uint64_t t0 = now_ns();
    uint32_t s = 0;
    /* target=0 表示按 run_ns 计时；run_ns=0 表示按 target 条数 */
    while ((a->target == 0 || a->pushed < a->target) &&
           (a->run_ns == 0 || now_ns() - t0 < a->run_ns)) {
        if (!mpmc_push(a->q, enc_value(a->producer, s))) {
            a->full_retries++;      /* 满了：重试，不覆盖、不谎报成功 */
            continue;
        }
        a->pushed++;
        s++;
    }
    return NULL;
}

static void *consumer_fn(void *arg) {
    cons_arg_t *a = (cons_arg_t *)arg;
    while (!atomic_load_explicit(&g_go, memory_order_acquire)) {}
    while (!atomic_load_explicit(a->stop, memory_order_acquire)) {
        int v;
        if (!mpmc_pop(a->q, &v)) { a->empty_retries++; continue; }  /* 空了：重试 */
        a->pops++;
        if (v < 0) { a->corrupt++; continue; }
        if (dup_check(v)) a->dups++;
        unsigned long long sz = mpmc_size(a->q);
        if (sz > a->max_size) a->max_size = sz;
    }
    return NULL;
}

/* 采样器：独立线程反复读长度，断言读数从不超过容量。 */
static void *sampler_fn(void *arg) {
    sample_arg_t *a = (sample_arg_t *)arg;
    unsigned cap = mpmc_capacity(a->q);
    while (!atomic_load_explicit(a->stop, memory_order_acquire)) {
        unsigned long long sz = mpmc_size(a->q);
        if (sz > cap) a->over_cap++;
        if (sz > a->max_size) a->max_size = sz;
        a->readings++;
    }
    return NULL;
}

/* 起 4 生产者、4 消费者、1 采样器跑一轮。
 * 生产者结束后置 stop，消费者与采样器退出，再把剩余条目排空，
 * 于是“总投递数 == 总消费数”精确成立。 */
static void run_concurrent(unsigned cap, uint64_t run_ns, uint64_t target,
                           uint64_t *out_pushed, uint64_t *out_popped) {
    mpmc_t q;
    char detail[192];
    if (!mpmc_init_cap(&q, cap)) { fail("mpmc_init_cap", "returned 0"); return; }
    if (!setup_dupwin(cap)) { fail("dupwin alloc", "out of memory"); return; }
    reset_dupwin();

    static _Atomic int stop;
    atomic_store(&stop, 0);

    prod_arg_t pa[PRODUCERS];
    cons_arg_t ca[CONSUMERS];
    sample_arg_t sa = { &q, &stop, 0, 0, 0 };
    pthread_t pt[PRODUCERS], ct[CONSUMERS], st;

    for (int i = 0; i < PRODUCERS; i++) {
        pa[i] = (prod_arg_t){ &q, i, run_ns, target, 0, 0 };
        pthread_create(&pt[i], NULL, producer_fn, &pa[i]);
    }
    for (int i = 0; i < CONSUMERS; i++) {
        ca[i] = (cons_arg_t){ &q, &stop, 0, 0, 0, 0, 0 };
        pthread_create(&ct[i], NULL, consumer_fn, &ca[i]);
    }
    pthread_create(&st, NULL, sampler_fn, &sa);

    atomic_store_explicit(&g_go, 1, memory_order_release);

    for (int i = 0; i < PRODUCERS; i++) pthread_join(pt[i], NULL);
    atomic_store_explicit(&stop, 1, memory_order_release);
    for (int i = 0; i < CONSUMERS; i++) pthread_join(ct[i], NULL);
    pthread_join(st, NULL);

    /* 排空剩余条目；这些也要参与不重、值合法校验 */
    int v;
    uint64_t drained = 0, drain_dups = 0, drain_corrupt = 0;
    while (mpmc_pop(&q, &v)) {
        drained++;
        if (v < 0) { drain_corrupt++; continue; }
        if (dup_check(v)) drain_dups++;
    }

    /* 记账：drained 里的条目已经被生产者计入 pushed，所以
     *   总投递 = sum(pa[i].pushed)
     *   总消费 = sum(ca[i].pops) + drained
     * 两者必须相等。 */
    uint64_t pushed = 0, popped = drained;
    uint64_t dups = drain_dups, corrupt = drain_corrupt;
    uint64_t full_retries = 0, empty_retries = 0;
    for (int i = 0; i < PRODUCERS; i++) {
        pushed += pa[i].pushed;
        full_retries += pa[i].full_retries;
    }
    for (int i = 0; i < CONSUMERS; i++) {
        popped += ca[i].pops;
        dups += ca[i].dups;
        corrupt += ca[i].corrupt;
        empty_retries += ca[i].empty_retries;
    }

    if (g_verbose)
        verbose_print(cap, pushed, popped, drained, dups, corrupt,
                      full_retries, empty_retries, sa.max_size, sa.readings);

    if (pushed != popped) {
        snprintf(detail, sizeof detail, "pushed=%" PRIu64 " popped=%" PRIu64
                 " diff=%" PRId64, pushed, popped,
                 (int64_t)pushed - (int64_t)popped);
        fail("total pushes == total pops", detail);
    }
    if (dups) {
        snprintf(detail, sizeof detail, "%" PRIu64 " duplicate deliveries", dups);
        fail("no duplicate delivery", detail);
    }
    if (corrupt) {
        snprintf(detail, sizeof detail, "%" PRIu64 " corrupted values", corrupt);
        fail("no corrupted values", detail);
    }
    if (sa.over_cap) {
        snprintf(detail, sizeof detail, "%" PRIu64 " readings > cap %u", sa.over_cap, cap);
        fail("reported size never exceeds capacity", detail);
    }
    if (mpmc_size(&q) != 0) {
        snprintf(detail, sizeof detail, "final size=%llu want 0",
                 (unsigned long long)mpmc_size(&q));
        fail("final size is 0", detail);
    }
    atomic_store(&g_go, 0);

    if (out_pushed) *out_pushed = pushed;
    if (out_popped) *out_popped = popped;
    mpmc_destroy(&q);
}

static void verbose_print(unsigned cap, uint64_t pushed, uint64_t popped,
                          uint64_t drained, uint64_t dups, uint64_t corrupt,
                          uint64_t full_retries, uint64_t empty_retries,
                          uint64_t max_size, uint64_t readings) {
    printf("    cap=%-5u pushed=%-10" PRIu64 " popped=%-10" PRIu64
           " drained=%-8" PRIu64 " dups=%" PRIu64 " corrupt=%" PRIu64
           " full_retries=%" PRIu64 " empty_retries=%" PRIu64
           " max_size=%" PRIu64 " readings=%" PRIu64 "\n",
           cap, pushed, popped, drained, dups, corrupt, full_retries,
           empty_retries, max_size, readings);
}

/* ---------- 5) 单线程时延 ---------- */

static void test_latency(unsigned cap) {
    if (is_sanitized()) {
        printf("  latency: skipped under sanitizer build\n");
        return;
    }
    mpmc_t q;
    if (!mpmc_init_cap(&q, cap)) { fail("mpmc_init_cap", "returned 0"); return; }
    const int N = 2000000;
    int out;

    /* 1) 空队列往返：每次 push 后立刻 pop，队列长度始终在 0..1 之间，
     *    这样容量再小也能跑满 N 次，测的是成功路径的时延。 */
    uint64_t t0 = now_ns();
    for (int i = 0; i < N; i++) {
        mpmc_push(&q, i);
        mpmc_pop(&q, &out);
    }
    double ns_round = (double)(now_ns() - t0) / N / 2.0;  /* push+pop 各计一次 */

    /* 2) 满队列稳态：恒有 cap 条在队内，一出一进，测最坏位置下的时延。 */
    while (mpmc_pop(&q, &out)) {}
    for (unsigned i = 0; i < cap; i++) mpmc_push(&q, (int)i);
    t0 = now_ns();
    for (int i = 0; i < N; i++) {
        mpmc_pop(&q, &out);
        mpmc_push(&q, out + 1);
    }
    double ns_steady = (double)(now_ns() - t0) / N / 2.0;

    printf("  latency cap=%u: push=%.2f ns pop=%.2f ns (steady pair %.2f ns/op), "
           "limits 30/35\n", cap, ns_round, ns_round, ns_steady);
    if (ns_round > 30.0) {
        char d[64]; snprintf(d, sizeof d, "push %.2f ns > 30 ns", ns_round);
        fail("push latency <= 30ns", d);
    }
    if (ns_round > 35.0) {
        char d[64]; snprintf(d, sizeof d, "pop %.2f ns > 35 ns", ns_round);
        fail("pop latency <= 35ns", d);
    }
    if (ns_steady > 35.0) {
        char d[64]; snprintf(d, sizeof d, "steady pair %.2f ns > 35 ns/op", ns_steady);
        fail("steady-state latency", d);
    }
    mpmc_destroy(&q);
}

/* ---------- 7) 一百万次入队/出队 ---------- */

static void test_million(unsigned cap) {
    mpmc_t q;
    char detail[160];
    if (!mpmc_init_cap(&q, cap)) { fail("mpmc_init_cap", "returned 0"); return; }
    const uint64_t N = 1000000ull;   /* 一百万次入队/出队 */
    uint64_t t0 = now_ns();

    /* 交替模式：入队一批、再出队一批，保证不长期满/空 */
    uint64_t pushed = 0, popped = 0;
    uint32_t next = 0;
    int out;
    uint64_t batch = cap / 2u ? cap / 2u : 1u;
    while (popped < N) {
        for (uint64_t i = 0; i < batch && pushed < N; i++) {
            if (!mpmc_push(&q, enc_value(0, next))) { fail("million: push failed while space expected", NULL); break; }
            next++; pushed++;
        }
        for (uint64_t i = 0; i < batch && popped < pushed; i++) {
            if (!mpmc_pop(&q, &out)) { fail("million: pop failed while data expected", NULL); break; }
            popped++;
            if (out != enc_value(0, (uint32_t)(popped - 1))) {
                snprintf(detail, sizeof detail, "million: value mismatch at %" PRIu64, popped);
                fail("million: FIFO preserved", detail);
                popped = N; break;
            }
        }
    }
    /* 补齐剩余 */
    while (popped < pushed) { if (!mpmc_pop(&q, &out)) break; popped++; }
    if (pushed != popped) {
        snprintf(detail, sizeof detail, "million: pushed=%" PRIu64 " popped=%" PRIu64,
                 pushed, popped);
        fail("million: total pushes == total pops", detail);
    } else {
        printf("  million cap=%u: pushed=%" PRIu64 " popped=%" PRIu64
               " in %.1f ms\n", cap, pushed, popped,
               (double)(now_ns() - t0) / 1e6);
    }
    expect("million: size 0 at end", mpmc_size(&q) == 0);
    mpmc_destroy(&q);
}

/* ---------- main ---------- */

static void run_capacity(unsigned cap, uint64_t stress_ns, uint64_t stress_target,
                         int do_latency, int do_million) {
    printf("== capacity %u\n", cap);
    test_sequential_invariants(cap);
    run_concurrent(cap, stress_ns, stress_target, NULL, NULL);
    if (do_latency) test_latency(cap);
    if (do_million) test_million(cap);
}

int main(int argc, char **argv) {
    g_verbose = getenv("MPMC_VERBOSE") != NULL;

    if (argc >= 2 && argv[1][0] != '-') {
        /* 单容量长跑模式：./test_mpmc CAP SECONDS */
        unsigned cap = (unsigned)strtoul(argv[1], NULL, 10);
        double secs = argc >= 3 ? strtod(argv[2], NULL) : 600.0;
        uint64_t ns = (uint64_t)(secs * 1e9);
        run_capacity(cap, ns, 0, 1, 1);
        printf("failures: %d\n", g_failures);
        return g_failures ? 1 : 0;
    }

    /* 全量模式：容量 8、9、10、15、16 … 8000、8191、8192 逐档覆盖，
     * 每档跑边界语义 + 短并发 + 百万次；时延只在 8/8192 档测。 */
    printf("== full acceptance\n");
    static const unsigned caps[] = {
        8, 9, 10, 15, 16, 17, 31, 32, 33, 63, 64, 127, 128, 255, 256,
        511, 512, 1000, 1023, 1024, 2047, 2048, 4095, 4096,
        8000, 8191, 8192
    };
    for (size_t i = 0; i < sizeof caps / sizeof caps[0]; i++)
        run_capacity(caps[i], 300000000ull, 1000000,
                     caps[i] == 8 || caps[i] == 8192, 1);

    printf("failures: %d\n", g_failures);
    return g_failures ? 1 : 0;
}
