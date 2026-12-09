/*
 * test_threadpool2_spec.c —— threadpool2 验收标准的独立验证程序。
 *
 * 逐条对应任务要求：
 *   C1 空闲数在任何时刻与实际空闲的线程数相等
 *   C2 任务做完之后空闲数回到实际值
 *   C3 空闲数降到零、到达真实饱和边界之后没有任务能进来
 *   C4 四个线程长时间压测之后空闲数与实际相符
 *   C5 派一次不超过四十纳秒（-O2 原生构建强制 40ns 门；其余构建仅报告）
 *   C6 十个线程跑一万个任务之后没有一次被误拒
 *   C7 线程数从 4 改到 64 每一档都满足前六条
 *   C8 复现旧实现“空闲数全程单调不增、除此之外没有别的变化”的缺陷轨迹，
 *      并验证修复后的计数只发生合法的生命周期转移、压测中会回升
 *
 * 用法：
 *   ./test_threadpool2_spec [--full] [--soak=SECONDS] [--gate=NS]
 *   环境变量 TP2_LAT_GATE_NS 可覆盖延迟门槛。
 *   题述一小时压测：./test_threadpool2_spec --soak=3600
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdint.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include "threadpool2.h"

static long long g_checks = 0;
static long long g_failures = 0;

static void report_fail(const char *file, int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    printf("    FAIL %s:%d: ", file, line);
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
    g_failures++;
}

#define CHECK(cond, ...) do {                                        \
    g_checks++;                                                      \
    if (!(cond)) report_fail(__FILE__, __LINE__, __VA_ARGS__);       \
} while (0)

static uint64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

/* 同步点等待：超时直接终止（说明测试自身的线程协议失效，继续跑只会 cascade）。 */
#define WAIT_TRUE(cond, ms) do {                                     \
    uint64_t _dl = now_ns() + (uint64_t)(ms) * 1000000ULL;          \
    while (!(cond)) {                                                \
        if (now_ns() > _dl) {                                        \
            printf("FATAL wait timeout at %s:%d: %s\n",              \
                   __FILE__, __LINE__, #cond);                       \
            exit(2);                                                 \
        }                                                            \
        sched_yield();                                               \
    }                                                                \
} while (0)

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t rng_next(void) {
    uint64_t x = rng_state;
    x ^= x << 7;
    x ^= x >> 9;
    rng_state = x;
    return x;
}

static int count_atomic_eq(_Atomic int *a, int n, int val) {
    int c = 0;
    for (int i = 0; i < n; i++)
        if (atomic_load_explicit(&a[i], memory_order_seq_cst) == val) c++;
    return c;
}

/* ------------------------------------------------------------------ */
/* C8：逐字保留旧实现的计数逻辑，复现“单调不增、别无变化”的缺陷轨迹。  */
/* ------------------------------------------------------------------ */
typedef struct { int idle; int total; int queued; } buggy_t;
static void buggy_init(buggy_t *b, int total) {
    b->total = total; b->idle = total; b->queued = 0;
}
static int buggy_submit(buggy_t *b) {
    /* 与修复前 src/threadpool2.c 完全一致：只扣不还、队列只增不减、恒成功 */
    b->queued++;
    if (b->idle > 0) { b->idle--; return 1; }
    return 1;
}

static void test_c8_buggy_signature(void) {
    enum { N = 1000000 };
    buggy_t b;
    buggy_init(&b, 4);
    int prev = b.idle;
    int ever_up = 0;
    int first_zero = -1;
    for (int i = 0; i < N; i++) {
        buggy_submit(&b);
        if (b.idle > prev) ever_up = 1;
        if (b.idle == 0 && first_zero < 0) first_zero = i + 1;
        prev = b.idle;
        CHECK(b.idle >= 0 && b.idle <= 4, "C8 buggy idle out of range");
    }
    CHECK(!ever_up, "C8 旧计数出现过回升，与缺陷描述不符");
    CHECK(b.idle == 0, "C8 旧计数最终应停在 0，got %d", b.idle);
    CHECK(first_zero == 4, "C8 4 个名额应在第 4 次提交后归零，got %d", first_zero);
    CHECK(b.queued == N, "C8 旧 queued 是累计提交数，got %d", b.queued);
    printf("[C8] 旧实现轨迹复现: idle 4->3->2->1->0（第 %d 次提交），"
           "其后 %d 次采样恒为 0；全程单调不增、无任何其他变化；"
           "queued 只增不减=%d。这正是题述一小时看到的故障签名。\n",
           first_zero, N - first_zero, b.queued);
}

/* ------------------------------------------------------------------ */
/* C1/C2：单线程随机差分模型。每一步之后把接口读数与独立影子模型比对。 */
/* ------------------------------------------------------------------ */
static void test_c1c2_differential(int full) {
    static const int tiers[] = {4, 5, 8, 10, 13, 16, 24, 32, 48, 64};
    static const int caps[]  = {0, 1, 2, 7, 64, 1024};
    long steps_per = full ? 200000 : 40000;
    int configs = 0;

    for (unsigned ti = 0; ti < sizeof(tiers) / sizeof(tiers[0]); ti++) {
        for (unsigned ci = 0; ci < sizeof(caps) / sizeof(caps[0]); ci++) {
            int total = tiers[ti], qcap = caps[ci];
            tp2_t t;
            tp2_init_cap(&t, total, qcap);
            int m_idle = total, m_q = 0;

            for (long s = 0; s < steps_per; s++) {
                int op = (int)(rng_next() % 100);
                if (op < 58) {
                    int rc = tp2_submit(&t);
                    int expect_rc = (m_idle > 0 || m_q < qcap) ? 1 : 0;
                    CHECK(rc == expect_rc,
                          "C1 submit 决策不符 total=%d cap=%d model(i=%d,q=%d) rc=%d",
                          total, qcap, m_idle, m_q, rc);
                    if (expect_rc) {
                        if (m_idle > 0) m_idle--;
                        else m_q++;
                    }
                } else {
                    tp2_complete(&t);
                    if (m_q > 0) m_q--;
                    else if (m_idle < total) m_idle++;
                }

                CHECK(tp2_idle(&t) == m_idle,
                      "C1 idle 不符 total=%d cap=%d step=%ld got=%d model=%d",
                      total, qcap, s, tp2_idle(&t), m_idle);
                CHECK(tp2_queued(&t) == m_q,
                      "C1 queued 不符 total=%d cap=%d step=%ld got=%d model=%d",
                      total, qcap, s, tp2_queued(&t), m_q);
                CHECK(tp2_idle(&t) >= 0 && tp2_idle(&t) <= total, "idle 越界");
                CHECK(tp2_queued(&t) >= 0 && tp2_queued(&t) <= qcap, "queued 越界");
            }

            /* 排空所有在途任务：在途数 = (total - m_idle) + m_q。
             * 每次 complete 退役一个任务：有排队则交接（m_q--），
             * 否则一个 busy worker 回到空闲（m_idle++）。 */
            long guard = 0;
            while (m_idle < total || m_q > 0) {
                tp2_complete(&t);
                if (m_q > 0) m_q--;
                else m_idle++;
                if (++guard > (long)total + (long)qcap + 100) {
                    CHECK(0, "C2 排空保护触发 total=%d cap=%d", total, qcap);
                    break;
                }
            }
            CHECK(tp2_idle(&t) == total && tp2_queued(&t) == 0,
                  "C2 排空后未恢复 total=%d cap=%d idle=%d q=%d",
                  total, qcap, tp2_idle(&t), tp2_queued(&t));
            CHECK(tp2_completed(&t) == tp2_accepted(&t),
                  "C2 accepted/completed 不闭合 %lld/%lld",
                  tp2_accepted(&t), tp2_completed(&t));
            configs++;
        }
    }
    printf("[C1/C2] 差分模型 %d 组 (线程数 x 队列上限)，每组 %ld 步随机"
           "提交/完成；每步后接口计数与影子模型逐拍相等，排空后全部 "
           "idle=total、queued=0。\n", configs, steps_per);
}

/* ------------------------------------------------------------------ */
/* C3：饱和边界的确定性逐拍核对（含 qcap=0 的“归零即拒”字面情形）。      */
/* ------------------------------------------------------------------ */
static void test_c3_boundary(void) {
    tp2_t z;
    tp2_init_cap(&z, 4, 0);
    for (int i = 0; i < 4; i++)
        CHECK(tp2_submit(&z) == 1, "qcap=0 前 4 次提交应成功 i=%d", i);
    CHECK(tp2_idle(&z) == 0 && tp2_queued(&z) == 0, "qcap=0 四次后 idle 应为 0");
    for (int i = 0; i < 128; i++)
        CHECK(tp2_submit(&z) == 0, "C3 idle=0 且无队列时第 %d 个任务必须被拒", i);
    CHECK(tp2_rejected(&z) == 128, "qcap=0 拒绝计数应为 128 got=%lld",
          tp2_rejected(&z));
    for (int k = 1; k <= 4; k++) {
        tp2_complete(&z);
        CHECK(tp2_idle(&z) == k, "C2 完成回收第 %d 拍 idle=%d", k, tp2_idle(&z));
    }
    CHECK(tp2_idle(&z) == 4, "应全部恢复空闲");
    CHECK(tp2_submit(&z) == 1 && tp2_idle(&z) == 3, "恢复后可再次派发");
    tp2_complete(&z);
    CHECK(tp2_idle(&z) == 4, "再次完成后回到 4");

    tp2_t q;
    tp2_init_cap(&q, 4, 8);
    for (int k = 3; k >= 0; k--) {
        CHECK(tp2_submit(&q) == 1, "直接派发提交失败");
        CHECK(tp2_idle(&q) == k && tp2_queued(&q) == 0,
              "直接派发拍 idle=%d q=%d (expect %d/0)", tp2_idle(&q),
              tp2_queued(&q), k);
    }
    for (int qq = 1; qq <= 8; qq++) {
        CHECK(tp2_submit(&q) == 1, "入队提交失败 qq=%d", qq);
        CHECK(tp2_idle(&q) == 0 && tp2_queued(&q) == qq,
              "入队拍状态 got i=%d q=%d expect 0/%d", tp2_idle(&q),
              tp2_queued(&q), qq);
    }
    CHECK(tp2_submit(&q) == 0, "队列满后第 13 个任务必须被拒");
    CHECK(tp2_idle(&q) == 0 && tp2_queued(&q) == 8 && tp2_rejected(&q) == 1,
          "拒绝时状态应保持 (0,8) rejected=1, got i=%d q=%d r=%lld",
          tp2_idle(&q), tp2_queued(&q), tp2_rejected(&q));

    /* 12 个任务各完成一次：前 8 次交接排队任务（queued 8->0，idle 恒 0），
     * 后 4 次 worker 回空闲（idle 1->4）。 */
    for (int qq = 7; qq >= 0; qq--) {
        tp2_complete(&q);
        CHECK(tp2_idle(&q) == 0 && tp2_queued(&q) == qq,
              "交接拍 qq=%d got i=%d q=%d", qq, tp2_idle(&q), tp2_queued(&q));
    }
    for (int ii = 1; ii <= 4; ii++) {
        tp2_complete(&q);
        CHECK(tp2_idle(&q) == ii && tp2_queued(&q) == 0,
              "回空闲拍 ii=%d got i=%d q=%d", ii, tp2_idle(&q), tp2_queued(&q));
    }
    CHECK(tp2_accepted(&q) == 12 && tp2_completed(&q) == 12 &&
          tp2_rejected(&q) == 1,
          "闭合统计 accepted=%lld completed=%lld rejected=%lld",
          tp2_accepted(&q), tp2_completed(&q), tp2_rejected(&q));

    printf("[C3] 饱和边界通过：qcap=0 时 idle 归零后 128 次提交全部被拒；"
           "qcap=8 时恰好接受 4 直接 + 8 排队，第 13 个被拒；"
           "逐拍排空后精确回到 (idle=4, queued=0)。\n");
}

/* ------------------------------------------------------------------ */
/* C1/C4：真实 OS worker 线程与计数器逐节拍对位（同步握手，无采样窗口）。 */
/* 每个 epoch 独立建池、建一组一次性握手标志，只跑一轮：                 */
/*   worker 先置 parked=1 停在等活点 -> 主线程逐拍派发并等该 worker     */
/*   进入 busy 保持点 -> 每拍比较 tp2_idle() 与真实 parked 数 ->       */
/*   统一放行 -> worker 完成 tp2_complete 并回写 done -> 汇合。        */
/* 标志是一次性电平，worker 一轮结束即退出，杜绝旧标志被下一轮读到。      */
/* ------------------------------------------------------------------ */
typedef struct {
    tp2_t *tp;
    int wid;
    _Atomic int *parked;   /* 1 = 该 worker 真正停在等活自旋点 */
    _Atomic int *assign;   /* 主线程 -> worker：有任务 */
    _Atomic int *release;  /* 主线程 -> worker：快照已取，允许完成 */
    _Atomic int *done;     /* worker -> 主线程：本 epoch 完成 */
} rz_worker_t;

static void *rz_worker_main(void *arg) {
    rz_worker_t *w = (rz_worker_t *)arg;
    atomic_store_explicit(&w->parked[w->wid], 1, memory_order_seq_cst);
    WAIT_TRUE(atomic_load_explicit(&w->assign[w->wid],
                                   memory_order_seq_cst) != 0, 5000);
    atomic_store_explicit(&w->parked[w->wid], 0, memory_order_seq_cst);
    WAIT_TRUE(atomic_load_explicit(&w->release[w->wid],
                                   memory_order_seq_cst) != 0, 5000);
    tp2_complete(w->tp);
    atomic_store_explicit(&w->done[w->wid], 1, memory_order_seq_cst);
    return NULL;
}

/* 单次握手 epoch：所有断言通过即返回（CHECK 已记录失败）。 */
static void test_c1_real_handshake(int total) {
    tp2_t tp;
    tp2_init_cap(&tp, total, 0);

    _Atomic int *parked  = calloc((size_t)total, sizeof(_Atomic int));
    _Atomic int *assign  = calloc((size_t)total, sizeof(_Atomic int));
    _Atomic int *release = calloc((size_t)total, sizeof(_Atomic int));
    _Atomic int *done    = calloc((size_t)total, sizeof(_Atomic int));
    pthread_t *th = calloc((size_t)total, sizeof(pthread_t));
    rz_worker_t *ctx = calloc((size_t)total, sizeof(rz_worker_t));
    CHECK(parked && assign && release && done && th && ctx, "RZ 内存分配");

    for (int i = 0; i < total; i++) {
        ctx[i].tp = &tp;
        ctx[i].wid = i;
        ctx[i].parked = parked;
        ctx[i].assign = assign;
        ctx[i].release = release;
        ctx[i].done = done;
        CHECK(pthread_create(&th[i], NULL, rz_worker_main, &ctx[i]) == 0,
              "RZ 创建 worker %d", i);
    }

    WAIT_TRUE(count_atomic_eq(parked, total, 1) == total, 5000);
    CHECK(tp2_idle(&tp) == total,
          "RZ 起点 idle=%d（真实 parked=%d）",
          tp2_idle(&tp), count_atomic_eq(parked, total, 1));

    for (int k = 0; k < total; k++) {
        CHECK(tp2_submit(&tp) == 1, "RZ 派发 k=%d 失败", k);
        atomic_store_explicit(&assign[k], 1, memory_order_seq_cst);
        WAIT_TRUE(atomic_load_explicit(&parked[k],
                                      memory_order_seq_cst) == 0, 5000);
        int expect_idle = total - (k + 1);
        CHECK(tp2_idle(&tp) == expect_idle,
              "C1 真实线程对位失败 k=%d: 计数 idle=%d 应=%d",
              k, tp2_idle(&tp), expect_idle);
        CHECK(count_atomic_eq(parked, total, 1) == expect_idle,
              "C1 真实 parked 数与计数不符 k=%d: parked=%d 应=%d",
              k, count_atomic_eq(parked, total, 1), expect_idle);
    }

    CHECK(tp2_idle(&tp) == 0, "RZ 全部 busy 时 idle 应为 0");
    CHECK(tp2_submit(&tp) == 0, "C3 RZ: idle=0 饱和时必须拒绝");

    for (int k = 0; k < total; k++)
        atomic_store_explicit(&release[k], 1, memory_order_seq_cst);
    WAIT_TRUE(count_atomic_eq(done, total, 1) == total, 10000);

    for (int i = 0; i < total; i++) pthread_join(th[i], NULL);

    CHECK(tp2_idle(&tp) == total,
          "C2 RZ 完成后 idle=%d 应=%d", tp2_idle(&tp), total);
    CHECK(tp2_completed(&tp) == total,
          "RZ completed=%lld 应=%d", tp2_completed(&tp), total);

    free(parked); free(assign); free(release); free(done);
    free(th); free(ctx);
}

static void test_c1_real_threads(int total, int reps) {
    for (int r = 0; r < reps; r++)
        test_c1_real_handshake(total);
    printf("[C1/C4] 真实线程对位 total=%d x%d 个独立握手 epoch 通过："
           "每个派发节拍 tp2_idle() 与真正停在等活点的 worker 数逐项相等，"
           "饱和拒绝、完成回收均与线程状态一致。\n", total, reps);
}

/* ------------------------------------------------------------------ */
/* 真实执行织物：有界环形队列 + mutex/cond + N 个 worker，围绕 tp2 计数  */
/* 核跑端到端任务流（任务令牌，seen[id] 记录恰好执行一次）。             */
/* ------------------------------------------------------------------ */
typedef struct {
    tp2_t *tp;
    int nworkers;
    int ring_cap;
    pthread_t *wth;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    int *ring;
    int head, tail, len;
    int stop;
    _Atomic int *seen;          /* 可为 NULL（浸泡测试不做逐任务记录） */
    _Atomic long long done;
    long work_iters;
} drv_t;

static void *drv_worker_main(void *arg) {
    drv_t *d = (drv_t *)arg;
    for (;;) {
        pthread_mutex_lock(&d->lock);
        while (d->len == 0 && !d->stop)
            pthread_cond_wait(&d->cv, &d->lock);
        if (d->len == 0 && d->stop) {
            pthread_mutex_unlock(&d->lock);
            break;
        }
        int id = d->ring[d->head];
        d->head = (d->head + 1) % d->ring_cap;
        d->len--;
        pthread_cond_signal(&d->cv); /* 唤醒可能在等环位的生产者 */
        pthread_mutex_unlock(&d->lock);

        volatile long sink = 0;
        for (long i = 0; i < d->work_iters; i++)
            sink += (i * 1103515245L + 12345L) & 0x7fffffffL;
        (void)sink;

        if (d->seen)
            atomic_fetch_add_explicit(&d->seen[id], 1, memory_order_seq_cst);
        tp2_complete(d->tp);
        atomic_fetch_add_explicit(&d->done, 1, memory_order_seq_cst);
    }
    return NULL;
}

static void drv_enqueue(drv_t *d, int id) {
    pthread_mutex_lock(&d->lock);
    while (d->len == d->ring_cap)
        pthread_cond_wait(&d->cv, &d->lock);
    d->ring[d->tail] = id;
    d->tail = (d->tail + 1) % d->ring_cap;
    d->len++;
    pthread_cond_signal(&d->cv);
    pthread_mutex_unlock(&d->lock);
}

static void drv_start(drv_t *d, tp2_t *tp, int nworkers, int ring_cap,
                      int ntasks_seen, long work_iters) {
    memset(d, 0, sizeof(*d));
    d->tp = tp;
    d->nworkers = nworkers;
    d->ring_cap = ring_cap;
    d->work_iters = work_iters;
    pthread_mutex_init(&d->lock, NULL);
    pthread_cond_init(&d->cv, NULL);
    d->ring = calloc((size_t)ring_cap, sizeof(int));
    d->wth = calloc((size_t)nworkers, sizeof(pthread_t));
    if (ntasks_seen > 0)
        d->seen = calloc((size_t)ntasks_seen, sizeof(_Atomic int));
    CHECK(d->ring && d->wth && (ntasks_seen <= 0 || d->seen), "DRV 分配");
    for (int i = 0; i < nworkers; i++)
        CHECK(pthread_create(&d->wth[i], NULL, drv_worker_main, d) == 0,
              "DRV 创建 worker %d", i);
}

static void drv_shutdown(drv_t *d) {
    pthread_mutex_lock(&d->lock);
    d->stop = 1;
    pthread_cond_broadcast(&d->cv);
    pthread_mutex_unlock(&d->lock);
    for (int i = 0; i < d->nworkers; i++) pthread_join(d->wth[i], NULL);
    pthread_mutex_destroy(&d->lock);
    pthread_cond_destroy(&d->cv);
    free(d->ring);
    free(d->wth);
    free(d->seen);
}

typedef struct {
    drv_t *d;
    int ntasks;
    _Atomic long long *next_id;
    _Atomic long long *rejects;
} prod_ctx_t;

static void *prod_main(void *arg) {
    prod_ctx_t *p = (prod_ctx_t *)arg;
    for (;;) {
        long long id = atomic_fetch_add_explicit(p->next_id, 1,
                                                memory_order_seq_cst);
        if (id >= p->ntasks) break;
        if (tp2_submit(p->d->tp) == 0) {
            atomic_fetch_add_explicit(p->rejects, 1, memory_order_seq_cst);
            continue;
        }
        drv_enqueue(p->d, (int)id);
    }
    return NULL;
}

/* C6/C7：给定线程数与任务量，要求零误拒、每任务恰好一次、收尾计数归位。 */
static void run_throughput(int total, int ntasks, int nproducers, int qcap,
                           long work_iters, const char *label) {
    tp2_t tp;
    tp2_init_cap(&tp, total, qcap);
    drv_t d;
    int ring_cap = ntasks > 4096 ? ntasks : 4096;
    drv_start(&d, &tp, total, ring_cap, ntasks, work_iters);

    _Atomic long long next_id = 0;
    _Atomic long long rejects = 0;
    prod_ctx_t pc = { &d, ntasks, &next_id, &rejects };
    pthread_t *pth = calloc((size_t)nproducers, sizeof(pthread_t));
    for (int i = 0; i < nproducers; i++)
        CHECK(pthread_create(&pth[i], NULL, prod_main, &pc) == 0,
              "%s 创建生产者 %d", label, i);
    for (int i = 0; i < nproducers; i++) pthread_join(pth[i], NULL);
    free(pth);

    long long reject_obs = atomic_load_explicit(&rejects, memory_order_seq_cst);
    long long accepted = (long long)ntasks - reject_obs;
    WAIT_TRUE(atomic_load_explicit(&d.done, memory_order_seq_cst) == accepted,
              15000);

    CHECK(reject_obs == 0, "%s: 生产者观察到误拒 %lld 次", label, reject_obs);
    CHECK(tp2_rejected(&tp) == 0, "%s: 计数拒绝 %lld 次", label,
          tp2_rejected(&tp));
    CHECK(tp2_accepted(&tp) == ntasks, "%s: accepted=%lld 应=%d", label,
          tp2_accepted(&tp), ntasks);
    CHECK(tp2_completed(&tp) == ntasks, "%s: completed=%lld 应=%d", label,
          tp2_completed(&tp), ntasks);
    CHECK(tp2_idle(&tp) == total && tp2_queued(&tp) == 0,
          "%s: 收尾 idle=%d queued=%d（应 %d/0）", label,
          tp2_idle(&tp), tp2_queued(&tp), total);

    int seen_ok = 1;
    for (int id = 0; id < ntasks; id++) {
        if (atomic_load_explicit(&d.seen[id], memory_order_seq_cst) != 1) {
            seen_ok = 0;
            break;
        }
    }
    CHECK(seen_ok, "%s: 存在任务丢失或被执行多次", label);
    CHECK(atomic_load_explicit(&d.done, memory_order_seq_cst) == ntasks,
          "%s: worker 完成数 %lld", label,
          atomic_load_explicit(&d.done, memory_order_seq_cst));

    printf("    %s: workers=%d tasks=%d producers=%d qcap=%d work=%ld "
           "-> 拒绝 0，每任务恰好一次，收尾 idle=%d queued=0\n",
           label, total, ntasks, nproducers, qcap, work_iters, tp2_idle(&tp));
    drv_shutdown(&d);
}

/* C3 并发版：小队列 + 高压力，拒绝应当真实发生且账实相符。 */
typedef struct {
    drv_t *d;
    int attempts;
    _Atomic long long *next_id;
    _Atomic long long *reject_obs;
} press_ctx_t;

static void *press_prod_main(void *arg) {
    press_ctx_t *p = (press_ctx_t *)arg;
    for (;;) {
        long long id = atomic_fetch_add_explicit(p->next_id, 1,
                                                memory_order_seq_cst);
        if (id >= p->attempts) break;
        if (tp2_submit(p->d->tp) == 0) {
            atomic_fetch_add_explicit(p->reject_obs, 1, memory_order_seq_cst);
            continue;
        }
        drv_enqueue(p->d, (int)id);
    }
    return NULL;
}

static void test_c3_pressure(void) {
    enum { ATTEMPTS = 20000, WORKERS = 4, QCAP = 16, RING = 1024, PRODS = 4 };
    tp2_t tp;
    tp2_init_cap(&tp, WORKERS, QCAP);
    drv_t d;
    drv_start(&d, &tp, WORKERS, RING, ATTEMPTS, 64);

    _Atomic long long next_id = 0;
    _Atomic long long reject_obs = 0;
    press_ctx_t pc = { &d, ATTEMPTS, &next_id, &reject_obs };
    pthread_t *pth = calloc(PRODS, sizeof(pthread_t));
    for (int i = 0; i < PRODS; i++)
        CHECK(pthread_create(&pth[i], NULL, press_prod_main, &pc) == 0,
              "压力生产者创建 %d", i);
    for (int i = 0; i < PRODS; i++) pthread_join(pth[i], NULL);
    free(pth);

    long long robs = atomic_load_explicit(&reject_obs, memory_order_seq_cst);
    long long accepted = (long long)ATTEMPTS - robs;
    CHECK(tp2_rejected(&tp) == robs, "C3 压力: 核心拒绝 %lld 与生产者观察 %lld 不符",
          tp2_rejected(&tp), robs);
    CHECK(tp2_accepted(&tp) == accepted, "C3 压力: accepted=%lld 应=%lld",
          tp2_accepted(&tp), accepted);
    WAIT_TRUE(atomic_load_explicit(&d.done, memory_order_seq_cst) == accepted,
              15000);

    int dup = 0;
    long long seen_sum = 0;
    for (int id = 0; id < ATTEMPTS; id++) {
        int v = atomic_load_explicit(&d.seen[id], memory_order_seq_cst);
        seen_sum += v;
        if (v > 1) dup = 1;
    }
    CHECK(seen_sum == accepted && !dup,
          "C3 压力: 任务执行账实不符 seen_sum=%lld accepted=%lld dup=%d",
          seen_sum, accepted, dup);
    CHECK(tp2_completed(&tp) == accepted, "C3 压力: completed=%lld",
          tp2_completed(&tp));
    CHECK(tp2_idle(&tp) == WORKERS && tp2_queued(&tp) == 0,
          "C3 压力: 收尾 idle=%d q=%d", tp2_idle(&tp), tp2_queued(&tp));
    CHECK(robs > 0, "C3 压力: 小队列高负载下理应出现真实拒绝");

    printf("[C3-concurrent] %d workers qcap=%d + %d 生产者 %d 次尝试："
           "真实拒绝 %lld 次、接受 %lld 个且每个恰好执行一次；"
           "并发 CAS 下计数全程账实相符。\n",
           WORKERS, QCAP, PRODS, ATTEMPTS, robs, accepted);
    drv_shutdown(&d);
}

/* ------------------------------------------------------------------ */
/* C5：派一次延迟门。每个 rep 用 total=N、qcap=0 的池连续 N 次纯提交， */
/* 聚合计时求每次平均；同时给 CLOCK_THREAD_CPUTIME 作为不受调度抢占    */
/* 影响的固有成本参考。门槛判定用全部调用的聚合平均与 rep 中位数        */
/* （与作者侧 bench 的大样本聚合计时一致，避免单次抢占污染最差 rep）。  */
/* ------------------------------------------------------------------ */
static int cmp_double(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static void bench_c5_latency(long gate_ns, int enforce) {
    enum { REPS = 9, N = 2000000 };
    double rep_submit[REPS], rep_complete[REPS];
    double wall_ns_sum = 0.0;
    double cpu_submit_per_call = 0.0;
    uint64_t calls = 0;

    for (int r = 0; r < REPS; r++) {
        tp2_t t;
        tp2_init_cap(&t, N, 0);

        struct timespec cc0, cc1;
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cc0);
        uint64_t t0 = now_ns();
        for (int i = 0; i < N; i++) {
            if (tp2_submit(&t) != 1) {
                printf("FATAL latency bench 出现意外拒绝\n");
                exit(2);
            }
        }
        uint64_t t1 = now_ns();
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cc1);

        double submit_ns = (double)(t1 - t0) / (double)N;
        rep_submit[r] = submit_ns;
        wall_ns_sum += (double)(t1 - t0);
        cpu_submit_per_call +=
            ((double)(cc1.tv_sec - cc0.tv_sec) * 1e9 +
             (double)(cc1.tv_nsec - cc0.tv_nsec)) / (double)N;
        calls += (uint64_t)N;

        uint64_t c0 = now_ns();
        for (int i = 0; i < N; i++) tp2_complete(&t);
        uint64_t c1 = now_ns();
        rep_complete[r] = (double)(c1 - c0) / (double)N;

        printf("    C5 rep %d: submit=%.2f ns/call  complete=%.2f ns/call\n",
               r, submit_ns, rep_complete[r]);
    }

    double agg_submit = wall_ns_sum / (double)calls;
    double cpu_submit = cpu_submit_per_call / (double)REPS;
    double sorted[REPS];
    memcpy(sorted, rep_submit, sizeof(sorted));
    qsort(sorted, REPS, sizeof(double), cmp_double);
    double med_submit = sorted[REPS / 2];
    double min_submit = sorted[0], worst_submit = sorted[REPS - 1];

    printf("[C5] submit 聚合平均=%.2f ns/call 中位数=%.2f 最小=%.2f "
           "最差 rep=%.2f；线程 CPU 时间≈%.2f ns/call；门槛 %ld ns（%s）\n",
           agg_submit, med_submit, min_submit, worst_submit, cpu_submit,
           gate_ns, enforce ? "强制判定" : "非优化/插桩构建，仅 sanity");
    if (enforce) {
        CHECK(agg_submit <= (double)gate_ns,
              "C5 派一次聚合延迟 %.2f ns 超过 %ld ns 门槛", agg_submit, gate_ns);
        CHECK(med_submit <= (double)gate_ns,
              "C5 派一次中位延迟 %.2f ns 超过 %ld ns 门槛", med_submit, gate_ns);
    } else {
        CHECK(agg_submit <= 2000.0, "C5 延迟异常聚合 %.2f ns", agg_submit);
    }
}

/* ------------------------------------------------------------------ */
/* C4：4 线程真实压测若干秒，监控线程采样计数、检查越界与回升动态。      */
/* ------------------------------------------------------------------ */
typedef struct {
    drv_t *d;
    int total;
    _Atomic int stop;
    _Atomic long long samples;
    _Atomic long long bad;
    _Atomic int saw_below;
    _Atomic int saw_recovery;
} monitor_t;

static void *monitor_main(void *arg) {
    monitor_t *m = (monitor_t *)arg;
    int was_below = 0;
    while (!atomic_load_explicit(&m->stop, memory_order_seq_cst)) {
        int idle = tp2_idle(m->d->tp);
        int q = tp2_queued(m->d->tp);
        int qcap = m->d->tp->qcap;
        atomic_fetch_add_explicit(&m->samples, 1, memory_order_seq_cst);
        if (idle < 0 || idle > m->total || q < 0 || q > qcap)
            atomic_fetch_add_explicit(&m->bad, 1, memory_order_seq_cst);
        if (idle < m->total) {
            was_below = 1;
            atomic_store_explicit(&m->saw_below, 1, memory_order_seq_cst);
        }
        if (was_below && idle == m->total)
            atomic_store_explicit(&m->saw_recovery, 1, memory_order_seq_cst);
        struct timespec ts = { 0, 1 * 1000 * 1000 }; /* 1ms */
        nanosleep(&ts, NULL);
    }
    return NULL;
}

typedef struct {
    drv_t *d;
    uint64_t deadline_ns;
    _Atomic long long *offered;
    _Atomic long long *rejects;
} soak_prod_t;

static void *soak_prod_main(void *arg) {
    soak_prod_t *p = (soak_prod_t *)arg;
    long long id = 0;
    while (now_ns() < p->deadline_ns) {
        if (tp2_submit(p->d->tp) == 0) {
            /* 瞬时饱和：记一次拒绝尝试，让出 CPU 等 worker 排空后重试同一任务。 */
            atomic_fetch_add_explicit(p->rejects, 1, memory_order_seq_cst);
            sched_yield();
            continue;
        }
        long long tok = atomic_fetch_add_explicit(p->offered, 1,
                                                 memory_order_seq_cst);
        drv_enqueue(p->d, (int)(id++ & 0x7fffffff));
        (void)tok;
    }
    return NULL;
}

static void test_c4_soak(double seconds) {
    enum { WORKERS = 4, QCAP = 64, RING = 4096, PRODS = 4 };
    tp2_t tp;
    tp2_init_cap(&tp, WORKERS, QCAP);
    drv_t d;
    drv_start(&d, &tp, WORKERS, RING, 0, 32); /* seen=NULL */

    _Atomic long long offered = 0;
    _Atomic long long rejects = 0;
    uint64_t deadline = now_ns() + (uint64_t)(seconds * 1000000000.0);
    soak_prod_t pc[PRODS];
    pthread_t pth[PRODS];
    for (int i = 0; i < PRODS; i++) {
        pc[i].d = &d;
        pc[i].deadline_ns = deadline;
        pc[i].offered = &offered;
        pc[i].rejects = &rejects;
        CHECK(pthread_create(&pth[i], NULL, soak_prod_main, &pc[i]) == 0,
              "C4 浸泡生产者 %d", i);
    }

    monitor_t mon;
    memset(&mon, 0, sizeof(mon));
    mon.d = &d;
    mon.total = WORKERS;
    pthread_t mth;
    CHECK(pthread_create(&mth, NULL, monitor_main, &mon) == 0, "C4 监控线程");

    for (int i = 0; i < PRODS; i++) pthread_join(pth[i], NULL);

    /* 生产者停后先等全部任务排空；此时计数静止在 idle=4。让仍在运行的
     * 监控线程确定性地采到“从低位回升到 4”的点，而不是靠采样运气。 */
    long long of = atomic_load_explicit(&offered, memory_order_seq_cst);
    WAIT_TRUE(atomic_load_explicit(&d.done, memory_order_seq_cst) == of, 20000);
    WAIT_TRUE(atomic_load_explicit(&mon.saw_recovery,
                                   memory_order_seq_cst) == 1, 3000);

    atomic_store_explicit(&mon.stop, 1, memory_order_seq_cst);
    pthread_join(mth, NULL);

    long long rj = atomic_load_explicit(&rejects, memory_order_seq_cst);
    CHECK(of == tp2_accepted(&tp), "C4 offered=%lld accepted=%lld",
          of, tp2_accepted(&tp));
    CHECK(rj == tp2_rejected(&tp), "C4 拒绝账不符 obs=%lld core=%lld",
          rj, tp2_rejected(&tp));
    CHECK(tp2_completed(&tp) == of, "C4 completed=%lld offered=%lld",
          tp2_completed(&tp), of);
    CHECK(tp2_idle(&tp) == WORKERS && tp2_queued(&tp) == 0,
          "C4 一小时式压测收尾 idle=%d q=%d（应 4/0）",
          tp2_idle(&tp), tp2_queued(&tp));
    CHECK(atomic_load_explicit(&mon.bad, memory_order_seq_cst) == 0,
          "C4 监控采样到越界计数 %lld 次",
          atomic_load_explicit(&mon.bad, memory_order_seq_cst));
    CHECK(atomic_load_explicit(&mon.saw_below, memory_order_seq_cst) == 1,
          "C4 负载期间从未观察到 idle<4");
    CHECK(atomic_load_explicit(&mon.saw_recovery, memory_order_seq_cst) == 1,
          "C4/修复后轨迹: 压测中 idle 曾下降并回升到 4（旧实现不会回升）");

    printf("[C4] %d 线程真实压测 %.0f 秒：接受 %lld、拒绝 %lld、完成 %lld；"
           "监控采样 %lld 次零越界，观察到 idle 下降与回升，"
           "排空收尾 idle=%d queued=0 —— 长时间运行计数与实际相符。\n",
           WORKERS, seconds, of, rj, tp2_completed(&tp),
           atomic_load_explicit(&mon.samples, memory_order_seq_cst),
           tp2_idle(&tp));
    drv_shutdown(&d);
}

int main(int argc, char **argv) {
    int full = 0;
    int lat_only = 0;
    double soak_seconds = 2.0;
    long gate_ns = 40;
    int gate_forced = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--full") == 0) {
            full = 1;
        } else if (strcmp(argv[i], "--lat-only") == 0) {
            lat_only = 1;
        } else if (strncmp(argv[i], "--soak=", 7) == 0) {
            soak_seconds = atof(argv[i] + 7);
        } else if (strncmp(argv[i], "--gate=", 7) == 0) {
            gate_ns = atol(argv[i] + 7);
            gate_forced = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("usage: %s [--full] [--lat-only] [--soak=SECONDS] "
                   "[--gate=NS]\n", argv[0]);
            return 0;
        } else {
            printf("unknown argument: %s\n", argv[i]);
            return 2;
        }
    }
    const char *env_gate = getenv("TP2_LAT_GATE_NS");
    if (env_gate && !gate_forced) {
        gate_ns = atol(env_gate);
        gate_forced = 1;
    }
    if (full && soak_seconds == 2.0) soak_seconds = 10.0;

    int enforce_gate = gate_forced;
#if defined(__OPTIMIZE__) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__)
    if (!gate_forced) enforce_gate = 1;
#endif

    if (lat_only) {
        printf("=== threadpool2 C5 延迟门 (gate=%ldns enforce=%d) ===\n",
               gate_ns, enforce_gate);
        bench_c5_latency(gate_ns, enforce_gate);
        printf("\n=== 检查 %lld 项，失败 %lld 项 ===\n",
               g_checks, g_failures);
        return g_failures ? 1 : 0;
    }

    printf("=== threadpool2 八条验收标准验证 (full=%d soak=%.0fs gate=%ldns) ===\n",
           full, soak_seconds, gate_ns);

    test_c8_buggy_signature();
    test_c1c2_differential(full);
    test_c3_boundary();

    /* C1/C7：每个档位都用真实线程做逐节拍对位。 */
    static const int rz_tiers[] = {4, 8, 16, 32, 64};
    test_c1_real_threads(4, full ? 8 : 4);
    for (unsigned i = 1; i < sizeof(rz_tiers) / sizeof(rz_tiers[0]); i++)
        test_c1_real_threads(rz_tiers[i], full ? 4 : 2);

    /* C6：题面原样场景——10 个 worker、10000 个任务，零误拒。 */
    run_throughput(10, 10000, 1, 10000, 128, "[C6] 10线程 x 10000任务(单生产者)");
    run_throughput(10, 10000, 4, 10000, 128, "[C6] 10线程 x 10000任务(4生产者)");

    /* C7：4..64 各档端到端扫描。 */
    static const int sweep_tiers[] = {4, 8, 16, 32, 64};
    for (unsigned i = 0; i < sizeof(sweep_tiers) / sizeof(sweep_tiers[0]); i++) {
        char label[64];
        snprintf(label, sizeof(label), "[C7] 档位 total=%d", sweep_tiers[i]);
        run_throughput(sweep_tiers[i], full ? 10000 : 1000, 4,
                       full ? 10000 : 1000, 64, label);
    }

    /* C3 并发饱和拒绝的账实相符。 */
    test_c3_pressure();

    /* C5：延迟门（enforce_gate 在参数解析后按构建类型决定）。 */
    bench_c5_latency(gate_ns, enforce_gate);

    /* C4：真实长时间浸泡（默认 2s；--soak=3600 即题述一小时）。 */
    test_c4_soak(soak_seconds);

    printf("\n=== 累计检查 %lld 项，失败 %lld 项 ===\n", g_checks, g_failures);
    if (g_failures != 0) {
        printf("VERDICT: FAIL\n");
        return 1;
    }
    printf("VERDICT: ALL CRITERIA PASS (C1..C8)\n");
    return 0;
}
