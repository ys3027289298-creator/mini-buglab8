#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "signalfd2.h"

static int fails;
#define CHECK(cond, ...) do { \
    if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); putchar('\n'); } \
} while (0)

static double now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

/* 参照模型：数组 + memmove，慢但显然正确 */
typedef struct { int v[SF_MAX]; int n; } model_t;
static void m_push(model_t *m, int x, unsigned cap) {
    if ((unsigned)m->n == cap) { memmove(m->v, m->v + 1, (cap - 1) * sizeof(int)); m->n--; }
    m->v[m->n++] = x;
}
static int m_pop(model_t *m, int *x) {
    if (m->n == 0) return 0;
    *x = m->v[0];
    memmove(m->v, m->v + 1, (m->n - 1) * sizeof(int));
    m->n--;
    return 1;
}

/* 某一档容量下验证：满时挤最旧、FIFO、pop 长度减一 */
static void check_cap(unsigned cap) {
    sf_t s;
    sf_init(&s, cap);
    CHECK(sf_len(&s) == 0, "cap=%u: init len != 0", cap);
    int v = -1;
    CHECK(sf_pop(&s, &v) == 0, "cap=%u: pop on empty", cap);

    /* 未填满：顺序完全正确 */
    for (unsigned i = 1; i <= cap; i++) sf_push(&s, (int)i);
    CHECK(sf_len(&s) == cap, "cap=%u: len after fill != cap", cap);
    for (unsigned i = 1; i <= cap; i++) {
        unsigned before = sf_len(&s);
        CHECK(sf_pop(&s, &v) == 1 && v == (int)i,
              "cap=%u: FIFO pop %u got %d", cap, i, v);
        CHECK(sf_len(&s) == before - 1, "cap=%u: len not decremented", cap);
    }

    /* 填满后再发 4 条：挤掉最旧的 4 条，留下最新 cap 条，顺序不乱 */
    for (unsigned i = 1; i <= cap + 4; i++) sf_push(&s, (int)i);
    CHECK(sf_len(&s) == cap, "cap=%u: len after overflow != cap", cap);
    for (unsigned i = 5; i <= cap + 4; i++) {
        CHECK(sf_pop(&s, &v) == 1 && v == (int)i,
              "cap=%u: overflow pop %u got %d", cap, i, v);
    }
    CHECK(sf_len(&s) == 0, "cap=%u: len after drain != 0", cap);

    /* 队列满时再发一条：第一条变成原第二条 */
    for (unsigned i = 1; i <= cap; i++) sf_push(&s, (int)i);
    sf_push(&s, (int)cap + 1);
    CHECK(sf_pop(&s, &v) == 1 && v == 2,
          "cap=%u: full+1 first pop = %d, want 2", cap, v);
}

int main(void) {
    sf_t s;
    int v;

    /* 发八条以内顺序完全正确 */
    sf_init(&s, 8);
    for (int i = 1; i <= 8; i++) sf_push(&s, i);
    for (int i = 1; i <= 8; i++) {
        sf_pop(&s, &v);
        CHECK(v == i, "cap8 in-order: pop %d got %d", i, v);
    }

    /* 连发十二条：挤掉 4 次，条数还是 8，留下 5..12，第一条是 5 */
    sf_init(&s, 8);
    for (int i = 1; i <= 12; i++) sf_push(&s, i);
    CHECK(sf_len(&s) == 8, "cap8 push12: len = %u, want 8", sf_len(&s));
    sf_pop(&s, &v);
    CHECK(v == 5, "cap8 push12: first pop = %d, want 5", v);
    for (int i = 6; i <= 12; i++) {
        sf_pop(&s, &v);
        CHECK(v == i, "cap8 push12: pop %d got %d", i, v);
    }

    /* 发十二条取第一条必须是第二条（容量 11 的情形） */
    sf_init(&s, 11);
    for (int i = 1; i <= 12; i++) sf_push(&s, i);
    sf_pop(&s, &v);
    CHECK(v == 2, "cap11 push12: first pop = %d, want 2", v);

    /* 队列长度为八时再发一条，第一条变成原第二条 */
    sf_init(&s, 8);
    for (int i = 1; i <= 8; i++) sf_push(&s, i);
    sf_push(&s, 9);
    sf_pop(&s, &v);
    CHECK(v == 2, "cap8 full+1: first pop = %d, want 2", v);

    /* 连续发一万条之后读到的是最近八条 */
    sf_init(&s, 8);
    for (int i = 1; i <= 10000; i++) sf_push(&s, i);
    CHECK(sf_len(&s) == 8, "push10000: len = %u, want 8", sf_len(&s));
    for (int i = 9993; i <= 10000; i++) {
        sf_pop(&s, &v);
        CHECK(v == i, "push10000: pop %d got %d", i, v);
    }

    /* 容量从 8 到 1024 每一档都满足前四条 */
    for (unsigned cap = 8; cap <= SF_MAX; cap++) check_cap(cap);

    /* 压测：随机 push/pop 对照参照模型 */
    sf_init(&s, 8);
    model_t m = {{0}, 0};
    srand(20261210);
    for (int i = 0; i < 200000; i++) {
        if (rand() % 2) {
            int x = rand();
            sf_push(&s, x);
            m_push(&m, x, 8);
        } else {
            int a = -1, b = -1;
            int ra = sf_pop(&s, &a), rb = m_pop(&m, &b);
            CHECK(ra == rb && a == b, "stress: pop mismatch sf=(%d,%d) model=(%d,%d)", ra, a, rb, b);
        }
        CHECK(sf_len(&s) == (unsigned)m.n, "stress: len %u != model %d", sf_len(&s), m.n);
        if (fails > 10) break;
    }

    /* 性能：入队不超过 25ns，出队不超过 30ns（挤掉路径/满载路径） */
    enum { N = 1000000 };
    volatile int sink = 0;
    sf_init(&s, 8);
    for (int i = 0; i < 8; i++) sf_push(&s, i);
    double t0 = now_ns();
    for (int i = 0; i < N; i++) sf_push(&s, i);
    double push_ns = (now_ns() - t0) / N;

    double pop_total = 0;
    long pop_cnt = 0;
    while (pop_cnt < N) {
        for (int i = 0; i < 8; i++) sf_push(&s, i);
        t0 = now_ns();
        while (sf_pop(&s, &v)) sink += v;
        pop_total += now_ns() - t0;
        pop_cnt += 8;
    }
    double pop_ns = pop_total / pop_cnt;
    printf("perf: push %.2f ns/op (limit 25), pop %.2f ns/op (limit 30)\n",
           push_ns, pop_ns);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    printf("perf: sanitizer build, limits not enforced\n");
#else
    CHECK(push_ns <= 25.0, "perf: push %.2f ns > 25 ns", push_ns);
    CHECK(pop_ns <= 30.0, "perf: pop %.2f ns > 30 ns", pop_ns);
#endif
    (void)sink;

    if (fails) {
        printf("signalfd2: %d check(s) FAILED\n", fails);
        return 1;
    }
    printf("signalfd2: all checks passed (cap 8..%d sweep, 10000-push, stress, perf)\n",
           SF_MAX);
    return 0;
}
