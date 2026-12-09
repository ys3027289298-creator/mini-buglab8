#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <limits.h>
#include "eventfd2.h"

static int failures;

#define CHECK(cond, fmt, ...)                                   \
    do {                                                        \
        if (!(cond)) {                                          \
            printf("FAIL: " fmt "\n", ##__VA_ARGS__);           \
            failures++;                                         \
        }                                                       \
    } while (0)

static unsigned long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ULL + (unsigned long long)ts.tv_nsec;
}

/* 1. 计数任何时刻不超过上界；2. 会超过上界时必须拒绝写。 */
static void test_bounds(void) {
    static const unsigned long long caps[] = {100ULL, 1000ULL, 10000ULL,
                                              100000ULL, 1000000ULL};
    for (size_t i = 0; i < sizeof(caps) / sizeof(caps[0]); i++) {
        unsigned long long max = caps[i];
        ev2_t e;
        ev2_init(&e, max);

        CHECK(ev2_write(&e, max) == 1, "max=%llu write(full) rejected", max);
        CHECK(atomic_load_explicit(&e.v, memory_order_relaxed) == max,
              "max=%llu count=%llu", max,
              atomic_load_explicit(&e.v, memory_order_relaxed));
        /* 已在上界，再写 1 必然超过，应被拒。 */
        CHECK(ev2_write(&e, 1) == 0, "max=%llu write past bound accepted", max);
        CHECK(atomic_load_explicit(&e.v, memory_order_relaxed) == max,
              "max=%llu count changed on rejected write", max);

        /* 任意大的一次写入也不得越界：先清零，再加超过剩余额度。 */
        CHECK(ev2_read(&e) == max, "max=%llu read did not drain", max);
        CHECK(ev2_write(&e, max - 1) == 1, "max=%llu write(max-1) rejected", max);
        CHECK(ev2_write(&e, 2) == 0, "max=%llu write(max-1)+2 accepted", max);
        CHECK(atomic_load_explicit(&e.v, memory_order_relaxed) == max - 1,
              "max=%llu rejected write leaked", max);
    }
    printf("eventfd2: bound/reject over %zu caps ok\n",
           sizeof(caps) / sizeof(caps[0]));
}

/* 3. 一次读走的是上次读之后写入的总和；
 * 4. 两次写之间若有一次读，读走的是第一次写的量。 */
static void test_read_semantics(void) {
    ev2_t e;
    ev2_init(&e, 100);

    CHECK(ev2_write(&e, 3) == 1, "write 3");
    CHECK(ev2_read(&e) == 3, "read after single write should be 3");
    CHECK(ev2_read(&e) == 0, "second read with no write should be 0");

    CHECK(ev2_write(&e, 4) == 1, "write 4");
    CHECK(ev2_write(&e, 5) == 1, "write 5");
    CHECK(ev2_read(&e) == 9, "read should be sum 4+5");

    /* 写 -> 读 -> 写 -> 读：两次读各拿各的，不合并。 */
    CHECK(ev2_write(&e, 7) == 1, "write 7");
    CHECK(ev2_read(&e) == 7, "read between writes should be 7");
    CHECK(ev2_write(&e, 2) == 1, "write 2");
    CHECK(ev2_read(&e) == 2, "read should be only the second write (2)");

    printf("eventfd2: read semantics ok\n");
}

/* 5. 每百万轮写读后计数与实际差为零。 */
static void test_million_cycles(void) {
    ev2_t e;
    ev2_init(&e, 2000000ULL);
    unsigned long long total = 0;
    int bad = 0;
    for (long i = 0; i < 1000000L; i++) {
        if (ev2_write(&e, 1) != 1) bad++;
        unsigned long long r = ev2_read(&e);
        total += r;
        if (r != 1) bad++;
    }
    CHECK(bad == 0, "1M cycles had %d bad ops", bad);
    CHECK(total == 1000000ULL, "1M reads summed %llu", total);
    CHECK(atomic_load_explicit(&e.v, memory_order_relaxed) == 0,
          "counter residual non-zero after 1M cycles");
    printf("eventfd2: 1e6 write/read cycles, residual=0\n");
}

typedef struct {
    ev2_t *e;
    long iters;
    _Atomic int *go;
    unsigned long long accepted;
} producer_t;

typedef struct {
    ev2_t *e;
    _Atomic int *done;
    unsigned long long seen;
} consumer_t;

typedef struct {
    ev2_t *e;
    _Atomic int *done;
    _Atomic int *go;
    unsigned long long max_seen;
    unsigned long long samples;
} observer_t;

static void *producer_fn(void *arg) {
    producer_t *p = arg;
    while (!atomic_load_explicit(p->go, memory_order_acquire)) sched_yield();
    unsigned long long acc = 0;
    for (long i = 0; i < p->iters; i++) {
        if (ev2_write(p->e, 1) == 1) acc++;
        /* 让出时间片，使观察者能在生产过程中采样。 */
        if ((i & 63) == 0) sched_yield();
    }
    p->accepted = acc;
    return NULL;
}

static void *consumer_fn(void *arg) {
    consumer_t *c = arg;
    unsigned long long sum = 0;
    while (!atomic_load_explicit(c->done, memory_order_acquire))
        sum += ev2_read(c->e);
    sum += ev2_read(c->e);
    c->seen = sum;
    return NULL;
}

static void *observer_fn(void *arg) {
    observer_t *o = arg;
    unsigned long long m = 0, n = 0;
    while (!atomic_load_explicit(o->go, memory_order_acquire)) sched_yield();
    while (!atomic_load_explicit(o->done, memory_order_acquire)) {
        unsigned long long x =
            atomic_load_explicit(&o->e->v, memory_order_relaxed);
        if (x > m) m = x;
        n++;
    }
    o->max_seen = m;
    o->samples = n;
    return NULL;
}

/* 并发下：1/2 上界与拒绝、3 读走上次读之后的总和、7 差为零。 */
static void test_concurrent_accounting(void) {
    enum { NT = 4 };
    const long iters = 100000;
    ev2_t e;
    ev2_init(&e, (unsigned long long)NT * (unsigned long long)iters);

    pthread_t prods[NT], cons;
    producer_t pa[NT];
    _Atomic int done = 0;
    _Atomic int go = 0;
    consumer_t c = {&e, &done, 0};

    for (int i = 0; i < NT; i++) {
        pa[i] = (producer_t){&e, iters, &go, 0};
        pthread_create(&prods[i], NULL, producer_fn, &pa[i]);
    }
    pthread_create(&cons, NULL, consumer_fn, &c);
    atomic_store_explicit(&go, 1, memory_order_release);
    for (int i = 0; i < NT; i++) pthread_join(prods[i], NULL);
    atomic_store_explicit(&done, 1, memory_order_release);
    pthread_join(cons, NULL);

    unsigned long long accepted = 0;
    for (int i = 0; i < NT; i++) accepted += pa[i].accepted;
    CHECK(accepted == (unsigned long long)NT * (unsigned long long)iters,
          "concurrent accepted=%llu", accepted);
    CHECK(c.seen == accepted, "read sum=%llu accepted=%llu", c.seen, accepted);
    CHECK(atomic_load_explicit(&e.v, memory_order_relaxed) == 0,
          "residual=%llu after drain",
          atomic_load_explicit(&e.v, memory_order_relaxed));
    printf("eventfd2: concurrent accounting accepted=%llu sum=%llu\n",
           accepted, c.seen);
}

static void test_concurrent_bound(void) {
    enum { NT = 4 };
    const unsigned long long max = 1000;
    ev2_t e;
    ev2_init(&e, max);

    pthread_t prods[NT], obs;
    producer_t pa[NT];
    _Atomic int done = 0;
    _Atomic int go = 0;
    observer_t o = {&e, &done, &go, 0, 0};

    for (int i = 0; i < NT; i++) {
        pa[i] = (producer_t){&e, 5000, &go, 0};
        pthread_create(&prods[i], NULL, producer_fn, &pa[i]);
    }
    pthread_create(&obs, NULL, observer_fn, &o);
    atomic_store_explicit(&go, 1, memory_order_release);
    for (int i = 0; i < NT; i++) pthread_join(prods[i], NULL);
    atomic_store_explicit(&done, 1, memory_order_release);
    pthread_join(obs, NULL);

    unsigned long long accepted = 0;
    for (int i = 0; i < NT; i++) accepted += pa[i].accepted;
    CHECK(o.max_seen <= max, "observed %llu > max %llu", o.max_seen, max);
    CHECK(o.samples > 0, "observer never sampled a live count");
    CHECK(accepted == max, "accepted=%llu, expected exactly max=%llu",
          accepted, max);
    CHECK(atomic_load_explicit(&e.v, memory_order_relaxed) == max,
          "counter=%llu, expected max",
          atomic_load_explicit(&e.v, memory_order_relaxed));
    printf("eventfd2: concurrent bound observed_max=%llu samples=%llu accepted=%llu\n",
           o.max_seen, o.samples, accepted);
}

/* 6. 写入速率 1e4/s..1e7/s 每档都满足计数不越界、拒绝写、读语义。 */
static void test_rate_levels(void) {
    static const unsigned long long rates[] = {10000ULL, 100000ULL, 1000000ULL,
                                               10000000ULL};
    for (size_t r = 0; r < sizeof(rates) / sizeof(rates[0]); r++) {
        unsigned long long rate = rates[r];
        const unsigned long long dur_ms = 10;
        unsigned long long target = rate * dur_ms / 1000;
        if (target < 10) target = 10;
        unsigned long long max = target * 2 + 100;

        ev2_t e;
        ev2_init(&e, max);

        unsigned long long accepted = 0, seen = 0;
        unsigned long long start = now_ns();
        unsigned long long every = target / 10 ? target / 10 : 1;
        int over = 0;

        for (unsigned long long i = 0; i < target; i++) {
            /* 按目标速率铺开；跟不上就直接继续，不阻塞正确性。 */
            unsigned long long due =
                start + (i + 1) * 1000000000ULL / rate;
            while (now_ns() < due) { }
            if (ev2_write(&e, 1) == 1) accepted++;
            if (atomic_load_explicit(&e.v, memory_order_relaxed) > max) over = 1;
            if (i % every == 0) seen += ev2_read(&e);
        }
        seen += ev2_read(&e);

        CHECK(over == 0, "rate=%llu exceeded bound", rate);
        CHECK(accepted == target, "rate=%llu accepted=%llu target=%llu",
              rate, accepted, target);
        CHECK(seen == accepted, "rate=%llu read sum=%llu accepted=%llu",
              rate, seen, accepted);
        CHECK(atomic_load_explicit(&e.v, memory_order_relaxed) == 0,
              "rate=%llu residual non-zero", rate);

        /* 该速率下装到上界后必须拒绝下一次写。 */
        CHECK(ev2_write(&e, max) == 1, "rate=%llu fill to max failed", rate);
        CHECK(ev2_write(&e, 1) == 0, "rate=%llu exceeded/wrote past max", rate);
    }
    printf("eventfd2: rate levels 1e4..1e7/s ok\n");
}

static double bench_write_ns(long iters) {
    double best = 1e18;
    for (int t = 0; t < 5; t++) {
        ev2_t e;
        ev2_init(&e, (unsigned long long)iters + 16);
        unsigned long long a = now_ns();
        for (long i = 0; i < iters; i++) ev2_write(&e, 1);
        unsigned long long b = now_ns();
        double ns = (double)(b - a) / (double)iters;
        if (ns < best) best = ns;
    }
    return best;
}

static double bench_read_ns(long iters) {
    double best = 1e18;
    for (int t = 0; t < 5; t++) {
        ev2_t e;
        ev2_init(&e, 1000);
        ev2_write(&e, 1);
        unsigned long long a = now_ns();
        for (long i = 0; i < iters; i++) ev2_read(&e);
        unsigned long long b = now_ns();
        double ns = (double)(b - a) / (double)iters;
        if (ns < best) best = ns;
    }
    return best;
}

/* 5. 写 <= 15ns，读 <= 20ns（无插桩构建下强制；插桩构建只报告）。 */
static void test_latency(void) {
    const long iters = 1000000;
    double w = bench_write_ns(iters);
    double rd = bench_read_ns(iters);

    int instrumented = 0;
#if defined(__SANITIZE_ADDRESS__)
    instrumented = 1;
#endif
#if defined(__SANITIZE_THREAD__)
    instrumented = 1;
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
    instrumented = 1;
#endif
#endif

    printf("eventfd2: latency write=%.2fns read=%.2fns%s\n", w, rd,
           instrumented ? " (instrumented, not enforced)" : "");
    if (!instrumented) {
        CHECK(w <= 15.0, "write latency %.2fns > 15ns", w);
        CHECK(rd <= 20.0, "read latency %.2fns > 20ns", rd);
    }
}

int main(void) {
    test_bounds();
    test_read_semantics();
    test_million_cycles();
    test_concurrent_accounting();
    test_concurrent_bound();
    test_rate_levels();
    test_latency();

    if (failures == 0) printf("eventfd2: all checks passed\n");
    else printf("eventfd2: %d check(s) failed\n", failures);
    return failures == 0 ? 0 : 1;
}
