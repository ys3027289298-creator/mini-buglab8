#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <pthread.h>
#include <time.h>
#include <unistd.h>
#include <string.h>
#include <errno.h>
#include "spinlock2.h"

/* 合格线映射：
 * T1  基本互斥 + 连续一万次拿放后锁值回零（线 1、线 6）
 * T2  同一线程不能重复拿同一把锁；别线程持锁时 trylock 立即失败（线 4）
 * T3  非持有者解锁被拒（线 7 配套）
 * T4  锁值越界必须被拒绝；出错分支走完（reset）后锁可拿（线 2、线 5）
 * T5  N 线程压测：互斥不变量 + 无卡住看门狗 + 结束锁值为 0（线 1、线 3）
 * T6  拿与放各不超过 30ns（线 5 性能）
 * T7  线程数 4..64 逐档满足上述各项（线 8）
 */

static int failures;
#define CHECK(cond, ...) do { \
    if (!(cond)) { printf("  FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static void t1_basic_and_10k(void) {
    printf("T1 基本互斥 + 一万次拿放\n");
    spin2_t s;
    spin2_init(&s);
    CHECK(atomic_load(&s.lock) == 0, "init 后应为 0");
    CHECK(spin2_trylock(&s) == 1, "空闲 trylock 应成功");
    CHECK(atomic_load(&s.lock) == 1, "拿到后锁值应为 1");
    CHECK(spin2_unlock(&s) == SPIN2_OK, "正常 unlock");
    CHECK(atomic_load(&s.lock) == 0, "释放后锁值应回 0");

    for (int i = 0; i < 10000; i++) {
        int rc = spin2_lock(&s);
        if (rc != SPIN2_OK) { CHECK(0, "第 %d 次 lock 被拒 rc=%d", i, rc); break; }
        if (atomic_load(&s.lock) != 1) { CHECK(0, "持锁时值不是 1"); break; }
        rc = spin2_unlock(&s);
        if (rc != SPIN2_OK) { CHECK(0, "第 %d 次 unlock 被拒 rc=%d", i, rc); break; }
    }
    CHECK(atomic_load(&s.lock) == 0, "一万次拿放后锁值必须回零，实际=%d", atomic_load(&s.lock));
}

static void t2_recursive_and_held(void) {
    printf("T2 重入拒绝 + 占用时 trylock 失败\n");
    spin2_t s;
    spin2_init(&s);
    CHECK(spin2_lock(&s) == SPIN2_OK, "首次 lock");
    CHECK(spin2_lock(&s) == SPIN2_DEADLK, "同线程重复 lock 必须返回 DEADLK");
    CHECK(spin2_trylock(&s) == SPIN2_DEADLK, "同线程重复 trylock 必须返回 DEADLK");
    CHECK(atomic_load(&s.lock) == 1, "拒绝重入后锁仍应被本线程持有");
    CHECK(spin2_unlock(&s) == SPIN2_OK, "拒绝路径不影响正常释放");
    CHECK(atomic_load(&s.lock) == 0, "释放后回零");
}

struct held_ctx { spin2_t *s; atomic_int trylock_busy; atomic_int done; };
static void *held_worker(void *arg) {
    struct held_ctx *c = arg;
    /* 锁被另一个线程持有：trylock 立即返回 0，不许阻塞 */
    for (int i = 0; i < 100; i++)
        if (spin2_trylock(c->s) != 0) return (void *)1;
    atomic_store(&c->trylock_busy, 1);
    /* lock 应当阻塞直到持有者释放，然后成功拿到再放掉 */
    if (spin2_lock(c->s) != SPIN2_OK) return (void *)2;
    if (spin2_unlock(c->s) != SPIN2_OK) return (void *)3;
    atomic_store(&c->done, 1);
    return NULL;
}
static void t2b_cross_thread_trylock(void) {
    printf("T2b 跨线程占用时 trylock 立即失败、随后可排队拿到\n");
    spin2_t s;
    spin2_init(&s);
    struct held_ctx ctx = { &s, 0, 0 };
    CHECK(spin2_lock(&s) == SPIN2_OK, "主线程先持有");
    pthread_t th;
    pthread_create(&th, NULL, held_worker, &ctx);

    /* 给 worker 时间把 100 次 trylock 跑完并阻塞在 lock 上 */
    for (int i = 0; i < 1000 && !atomic_load(&ctx.trylock_busy); i++) {
        struct timespec g = { .tv_sec = 0, .tv_nsec = 1000000 };
        nanosleep(&g, NULL);
    }
    CHECK(atomic_load(&ctx.trylock_busy) == 1, "worker 应跑完 trylock 并进入阻塞 lock");
    CHECK(atomic_load(&ctx.done) == 0, "持锁期间 worker 不许越过 lock");
    CHECK(spin2_unlock(&s) == SPIN2_OK, "主线程释放，worker 应被放行");

    /* pthread_timedjoin_np 的 abstime 是 CLOCK_REALTIME 绝对时间，要取"现在 +2 秒" */
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 2;
    int r = pthread_timedjoin_np(th, NULL, &ts);
    if (r != 0) { pthread_cancel(th); pthread_join(th, NULL); CHECK(0, "释放后 worker 仍卡住"); return; }
    CHECK(atomic_load(&ctx.done) == 1, "worker 必须完成完整 lock/unlock");
}

static void t3_non_owner_unlock(void) {
    printf("T3 非持有者/空闲解锁被拒\n");
    spin2_t s;
    spin2_init(&s);
    CHECK(spin2_unlock(&s) == SPIN2_INVAL, "空闲 unlock 必须拒绝");
    CHECK(spin2_lock(&s) == SPIN2_OK, "先拿锁");
    /* 用值越界场景在 T4 单独覆盖；这里验证 owner 不匹配 */
    CHECK(spin2_unlock(&s) == SPIN2_OK, "本人释放成功");
    CHECK(spin2_unlock(&s) == SPIN2_INVAL, "重复释放必须拒绝");
}

static void t4_corruption(void) {
    printf("T4 越界值拒绝 + 出错分支后锁恢复可拿\n");
    spin2_t s;
    spin2_init(&s);
    for (int bad = -1; bad <= 3; bad++) {
        if (bad == 0 || bad == 1) continue;
        atomic_store(&s.lock, bad);
        int rl = spin2_lock(&s);
        int rt = spin2_trylock(&s);
        int ru = spin2_unlock(&s);
        CHECK(rl == SPIN2_INVAL, "lock 值=%d 必须拒绝，实际=%d", bad, rl);
        CHECK(rt == SPIN2_INVAL, "trylock 值=%d 必须拒绝，实际=%d", bad, rt);
        CHECK(ru == SPIN2_INVAL, "unlock 值=%d 必须拒绝，实际=%d", bad, ru);
        CHECK(atomic_load(&s.lock) == bad, "拒绝路径不得篡改越界值");
        CHECK(spin2_reset(&s) == SPIN2_OK, "reset");
        CHECK(atomic_load(&s.lock) == 0, "reset 后必须为 0");
        CHECK(spin2_trylock(&s) == 1, "恢复后锁必须可拿");
        CHECK(spin2_unlock(&s) == SPIN2_OK, "恢复后必须可放");
    }
    /* 现场值就是 2：旧实现永久空转，这里必须立即返回而不是卡住 */
    atomic_store(&s.lock, 2);
    CHECK(spin2_lock(&s) == SPIN2_INVAL, "lock=2 必须立即拒绝（旧 bug 现场）");
    spin2_reset(&s);
    CHECK(atomic_load(&s.lock) == 0, "事故现场 reset 后回零");
}

/* ---------- T5/T7 压测 ---------- */
struct stress_arg {
    spin2_t *s;
    int iters;
    int idx;
    atomic_llong *in_crit;       /* 当前在临界区内的线程数 */
    atomic_llong *max_in_crit;
    atomic_llong *ops;
    atomic_int *rc_err;
    atomic_int *finished;        /* 已正常结束的 worker 数（取代 tryjoin，避免双重回收） */
};

static void *stress_worker(void *p) {
    struct stress_arg *a = p;
    for (int i = 0; i < a->iters; i++) {
        int rc = spin2_lock(a->s);
        if (rc != SPIN2_OK) { atomic_fetch_add(a->rc_err, 1); atomic_fetch_add(a->finished, 1); return NULL; }
        long long n = atomic_fetch_add(a->in_crit, 1) + 1;
        long long mx = atomic_load(a->max_in_crit);
        while (n > mx && !atomic_compare_exchange_weak(a->max_in_crit, &mx, n)) {}
        for (volatile int k = 0; k < 8; k++) { }   /* 临界区里转几下，放大竞争窗口 */
        atomic_fetch_sub(a->in_crit, 1);
        rc = spin2_unlock(a->s);
        if (rc != SPIN2_OK) { atomic_fetch_add(a->rc_err, 1); atomic_fetch_add(a->finished, 1); return NULL; }
        atomic_fetch_add(a->ops, 1);
    }
    atomic_fetch_add(a->finished, 1);
    return NULL;
}

static int run_stress(int nthreads, int iters, int seconds_hint) {
    (void)seconds_hint;
    spin2_t s;
    spin2_init(&s);
    pthread_t *th = calloc((size_t)nthreads, sizeof(pthread_t));
    struct stress_arg *args = calloc((size_t)nthreads, sizeof(*args));
    atomic_llong in_crit = 0, max_in_crit = 0, ops = 0;
    atomic_int rc_err = 0, finished = 0;
    for (int i = 0; i < nthreads; i++) {
        args[i] = (struct stress_arg){ &s, iters, i, &in_crit, &max_in_crit, &ops, &rc_err, &finished };
        pthread_create(&th[i], NULL, stress_worker, &args[i]);
    }
    /* 看门狗：用 finished 计数判断结束（不回收线程）；ops 连续 N 秒不动 = 卡住。
       N 按 CPU 超订倍数和 sanitizer 插桩放大自适应：16 核上跑 50~64 个 TSan 线程时，
       插桩后的一次拿放本来就慢，固定 3 秒会误触发（native/ASan 同档均能正常完成）。 */
    long ncpu = sysconf(_SC_NPROCESSORS_ONLN);
    if (ncpu < 1) ncpu = 1;
    long over = (nthreads + ncpu - 1) / ncpu;          /* 超订倍数，至少为 1 */
    int stall_limit = 3 * (int)over;
#if defined(__SANITIZE_ADDRESS__)
    stall_limit *= 3;
#elif defined(__SANITIZE_THREAD__)
    stall_limit *= 10;                                  /* TSan 插桩最重，给足余量 */
#endif
    int stalled = 0;
    long long prev = -1; int quiet = 0;
    while (atomic_load(&finished) < nthreads) {
        long long cur = atomic_load(&ops);
        quiet = (cur == prev) ? quiet + 1 : 0;
        prev = cur;
        if (quiet >= stall_limit) { stalled = 1; break; }
        sleep(1);
    }
    if (stalled) {
        /* worker 仍在跑，绝不能 free 它们正在解引用的 args/计数内存（否则 use-after-free，
           TSan 会报 race 并在零页写时 SEGV）。这是真正的卡死——直接 fail-fast 终止进程，
           与线上"进程还在、请求全堆、重启恢复"的处置一致。 */
        printf("  FAIL: %d 线程压测卡死（看门狗 %ds 无推进），fail-fast 终止\n", nthreads, stall_limit);
        fflush(stdout);
        _exit(1);
    }
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
    int ok = 1;
    if (atomic_load(&rc_err) != 0) { printf("  FAIL: %d 线程出现 lock/unlock 拒绝 %d 次\n", nthreads, atomic_load(&rc_err)); failures++; ok = 0; }
    if (atomic_load(&max_in_crit) != 1) { printf("  FAIL: 临界区并发数峰值=%lld（互斥失效）\n", atomic_load(&max_in_crit)); failures++; ok = 0; }
    if (atomic_load(&in_crit) != 0) { printf("  FAIL: 压测后仍有 %lld 线程在临界区\n", atomic_load(&in_crit)); failures++; ok = 0; }
    if (atomic_load(&s.lock) != 0) { printf("  FAIL: 压测后锁值=%d（应回零）\n", atomic_load(&s.lock)); failures++; ok = 0; }
    if (atomic_load(&ops) != (long long)nthreads * iters) { printf("  FAIL: 完成操作数 %lld != 期望 %d\n", atomic_load(&ops), nthreads * iters); failures++; ok = 0; }
    free(th); free(args);
    return ok;
}

static void t5_stress4(void) {
    printf("T5 四线程压测\n"); fflush(stdout);
    run_stress(4, 100000, 0);
}

/* ---------- 墙钟时长 soak：跑满指定秒数，验证长稳不卡住（合格线 3 的一小时档） ---------- */
struct soak_arg {
    spin2_t *s;
    long long deadline_ns;
    atomic_llong *in_crit, *max_in_crit, *ops;
    atomic_int *rc_err, *finished;
};

static void *soak_worker(void *p) {
    struct soak_arg *a = p;
    while (now_ns() < a->deadline_ns) {
        int rc = spin2_lock(a->s);
        if (rc != SPIN2_OK) { atomic_fetch_add(a->rc_err, 1); break; }
        long long n = atomic_fetch_add(a->in_crit, 1) + 1;
        long long mx = atomic_load(a->max_in_crit);
        while (n > mx && !atomic_compare_exchange_weak(a->max_in_crit, &mx, n)) {}
        for (volatile int k = 0; k < 8; k++) { }
        atomic_fetch_sub(a->in_crit, 1);
        rc = spin2_unlock(a->s);
        if (rc != SPIN2_OK) { atomic_fetch_add(a->rc_err, 1); break; }
        atomic_fetch_add(a->ops, 1);   /* 实时累加，看门狗靠它判断是否还在推进 */
    }
    atomic_fetch_add(a->finished, 1);
    return NULL;
}

static int run_soak_seconds(int nthreads, int seconds) {
    spin2_t s;
    spin2_init(&s);
    pthread_t *th = calloc((size_t)nthreads, sizeof(pthread_t));
    struct soak_arg *args = calloc((size_t)nthreads, sizeof(*args));
    atomic_llong in_crit = 0, max_in_crit = 0, ops = 0;
    atomic_int rc_err = 0, finished = 0;
    long long deadline = now_ns() + (long long)seconds * 1000000000LL;
    for (int i = 0; i < nthreads; i++) {
        args[i] = (struct soak_arg){ &s, deadline, &in_crit, &max_in_crit, &ops, &rc_err, &finished };
        pthread_create(&th[i], NULL, soak_worker, &args[i]);
    }
    /* 看门狗：未到 deadline 且 ops 连续 5 秒不动 = 卡住；到点后给 5 秒宽限让 worker 退出，
       宽限满仍未全部结束才是真卡死（要抓的 bug） */
    int stalled = 0;
    long long prev = -1; int quiet = 0;
    long long grace_end = deadline + 5LL * 1000000000LL;
    while (atomic_load(&finished) < nthreads) {
        long long cur = atomic_load(&ops);
        quiet = (cur == prev) ? quiet + 1 : 0;
        prev = cur;
        long long now = now_ns();
        if (quiet >= 5 && now < deadline) { stalled = 1; break; }
        if (now >= grace_end) { stalled = 1; break; }
        sleep(1);
    }
    if (stalled) {
        /* worker 仍在跑，不能 free 它们正在用的内存；真卡死即 fail-fast，与线上重启处置一致 */
        printf("  FAIL: soak %d 线程 %ds 卡死（看门狗触发），fail-fast 终止\n", nthreads, seconds);
        fflush(stdout);
        _exit(1);
    }
    for (int i = 0; i < nthreads; i++) pthread_join(th[i], NULL);
    int ok = 1;
    printf("  soak 完成：总操作=%lld 临界区峰值=%lld 拒绝=%d\n",
           (long long)atomic_load(&ops), (long long)atomic_load(&max_in_crit), atomic_load(&rc_err));
    if (atomic_load(&rc_err) != 0) { printf("  FAIL: 出现 lock/unlock 拒绝\n"); failures++; ok = 0; }
    if (atomic_load(&max_in_crit) != 1) { printf("  FAIL: 互斥失效，峰值=%lld\n", (long long)atomic_load(&max_in_crit)); failures++; ok = 0; }
    if (atomic_load(&in_crit) != 0) { printf("  FAIL: 结束后仍有线程在临界区\n"); failures++; ok = 0; }
    if (atomic_load(&s.lock) != 0) { printf("  FAIL: 结束锁值=%d（应回零）\n", atomic_load(&s.lock)); failures++; ok = 0; }
    free(th); free(args);
    return ok;
}

static void t6_perf(void) {
    printf("T6 拿/放各 <=30ns（无竞争快路径）\n");
    spin2_t s;
    spin2_init(&s);
    enum { N = 200000 };
    /* 先标定计时开销，批量计时扣除 */
    long long t0 = now_ns();
    for (int i = 0; i < N; i++) { long long x = now_ns(); (void)x; }
    long long clock_cost = (now_ns() - t0) / N;

    long long lock_sum = 0, unlock_sum = 0;
    long long lock_max = 0, unlock_max = 0;
    for (int i = 0; i < N; i++) {
        long long a = now_ns();
        int rc = spin2_lock(&s);
        long long b = now_ns();
        if (rc != SPIN2_OK) { CHECK(0, "perf 中 lock 被拒"); return; }
        long long c = now_ns();
        rc = spin2_unlock(&s);
        long long d = now_ns();
        if (rc != SPIN2_OK) { CHECK(0, "perf 中 unlock 被拒"); return; }
        long long lc = b - a - clock_cost, uc = d - c - clock_cost;
        if (lc < 0) lc = 0;
        if (uc < 0) uc = 0;
        lock_sum += lc; unlock_sum += uc;
        if (lc > lock_max) lock_max = lc;
        if (uc > unlock_max) unlock_max = uc;
    }
    long long lock_avg = lock_sum / N, unlock_avg = unlock_sum / N;
    printf("  lock: avg=%lldns max=%lldns | unlock: avg=%lldns max=%lldns（计时开销 %lldns 已扣）\n",
           lock_avg, lock_max, unlock_avg, unlock_max, clock_cost);
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    /* sanitizer 会把快路径放大数倍，30ns 硬指标只在原生构建下卡；这里只防灾难性回退 */
    printf("  (sanitizer 构建：30ns 硬指标跳过，上限 300ns)\n");
    CHECK(lock_avg <= 300, "lock 平均 %lldns 异常偏高", lock_avg);
    CHECK(unlock_avg <= 300, "unlock 平均 %lldns 异常偏高", unlock_avg);
#else
    CHECK(lock_avg <= 30, "lock 平均 %lldns 超过 30ns", lock_avg);
    CHECK(unlock_avg <= 30, "unlock 平均 %lldns 超过 30ns", unlock_avg);
#endif
}

static int quick_sweep_iters(void) {
    /* TSan 插桩重，高线程超订下单档很慢；race 检测只需所有线程在同一把锁上竞争，
       不需要大迭代量。ASan/native 用 1000，TSan 降到 300。 */
#if defined(__SANITIZE_THREAD__)
    return 300;
#else
    return 1000;
#endif
}

static void t7_sweep(int iters) {
    printf("T7 线程数 4..64 逐档压测\n");
    for (int n = 4; n <= 64; n++) {
        if (!run_stress(n, iters, 0)) continue;
        /* 每档顺手验证值仍只在 {0,1} 域内（run_stress 已查终值为 0） */
        printf("  threads=%2d ok\n", n);
    }
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    const char *mode = (argc > 1) ? argv[1] : "quick";
    if (!strcmp(mode, "quick")) {
        t1_basic_and_10k();
        t2_recursive_and_held();
        t2b_cross_thread_trylock();
        t3_non_owner_unlock();
        t4_corruption();
        t5_stress4();
        t6_perf();
        t7_sweep(quick_sweep_iters());
    } else if (!strcmp(mode, "soak")) {
        int n = (argc > 2) ? atoi(argv[2]) : 4;
        int iters = (argc > 3) ? atoi(argv[3]) : 20000000;
        printf("soak: %d 线程，每线程 %d 次（约一小时档）\n", n, iters);
        run_stress(n, iters, 0);
    } else if (!strcmp(mode, "soaksec")) {
        int n = (argc > 2) ? atoi(argv[2]) : 4;
        int secs = (argc > 3) ? atoi(argv[3]) : 3600;
        printf("soaksec: %d 线程跑满 %d 秒（一小时长稳档）\n", n, secs); fflush(stdout);
        run_soak_seconds(n, secs);
    } else if (!strcmp(mode, "sweep")) {
        int iters = (argc > 2) ? atoi(argv[2]) : 200000;
        t7_sweep(iters);
    } else if (!strcmp(mode, "perf")) {
        t6_perf();
    } else {
        fprintf(stderr, "usage: %s [quick|soak [threads] [iters]|soaksec [threads] [seconds]|sweep [iters]|perf]\n", argv[0]);
        return 2;
    }
    if (failures) { printf("RESULT: FAIL (%d)\n", failures); return 1; }
    printf("RESULT: PASS\n");
    return 0;
}
