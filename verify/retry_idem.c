/*
 * 验收项 F —— 重试路径与幂等前提（对应题面最后的概念问题，并用可执行模型验证）。
 *
 * 场景映射（服务端限流路径）：
 *   - sem2 是进程内限流闸门；计数对应数据库计数表，sem2_value 对应前端接口；
 *   - 限流记录落对象存储；
 *   - 一次请求因超时触发重试，重试路径本不该再走“释放”，却多调了 post
 *     （题面：多出来的释放来自一条原本不该走到的重试路径）。
 *
 * 本程序验证两件事：
 *   1) 组件层：带界 post 把重试路径的多余释放全部拒绝，计数永远 == cap，
 *      不可能再出现“计数涨过初始值 -> 放出一百多个等待”；
 *   2) 前提层：若临界区内的操作非幂等（同一次执行被重放会改两次数据），
 *      计数正确也不够 —— 先演示朴素扣款在两次重放下确实加了两次；
 *      再演示“幂等键 + 去重表（等价于数据库唯一约束/事务）”让同一逻辑
 *      请求无论串行重放还是 16 线程并发重放都只生效一次。
 *
 * 结论（详见最终报告）：数据生效的唯一性以幂等去重为准（优先），
 * 信号量计数只保证并发容量，是第二道防线。
 */
#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include "sema2.h"

static int g_fail;
#define CHECK(cond, ...) do {                                              \
    if (!(cond)) {                                                         \
        g_fail++;                                                          \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                     \
        printf(__VA_ARGS__);                                               \
        printf("\n");                                                     \
    }                                                                      \
} while (0)

/* ---------- 1) 重试路径的多余释放被带界 post 挡住 ---------- */

static void retry_release_contained(void) {
    printf("[F1] buggy retry path calls extra post 1000 times on cap=1\n");
    sem2_t lim;
    sem2_init(&lim, 1);

    /* 正常请求闭环：wait -> 受保护操作 -> post。 */
    CHECK(sem2_wait(&lim) == 1, "normal request acquires");
    /* ... 临界区业务 ... */
    CHECK(sem2_post_checked(&lim) == 1, "normal request releases");
    CHECK(sem2_value(&lim) == 1, "count back at cap");

    /* 重试路径缺陷：响应丢失后重试，且错误地又释放了一次（还可能反复）。 */
    int rejected = 0;
    for (int i = 0; i < 1000; i++) {
        if (sem2_post_checked(&lim) == 0)
            rejected++;
        sem2_post(&lim); /* void 版本同样被限制 */
        int v = sem2_value(&lim);
        CHECK(v == 1, "extra release #%d inflated count to %d", i, v);
        CHECK(v <= sem2_cap(&lim), "hard upper bound broken");
    }
    printf("    extra releases rejected by component: %d/1000 "
           "(checked) + 1000 void calls, value stayed %d\n",
           rejected, sem2_value(&lim));
    CHECK(rejected == 1000, "all checked extra posts must be rejected");

    /* 即便计数没被污染，后续 20 个超量等待依然全部失败。 */
    int admitted = 0;
    for (int i = 0; i < 20; i++)
        admitted += sem2_wait(&lim) == 1;
    CHECK(admitted == 1, "only the one real token can be acquired, got %d",
          admitted);
    CHECK(sem2_value(&lim) == 0, "drained to exactly 0");
    sem2_post(&lim);
}

/* ---------- 2) 非幂等操作：计数正确，重放仍双写 ---------- */

static void non_idempotent_replay_hazard(void) {
    printf("[F2] non-idempotent charge under correct semaphore + replay\n");
    sem2_t lim;
    sem2_init(&lim, 1);
    int balance = 0;
    const int amount = 100;

    /* 同一逻辑执行（request-id=42）因超时被重放两次，每次都完整走 P/V。 */
    for (int attempt = 0; attempt < 2; attempt++) {
        CHECK(sem2_wait(&lim) == 1, "attempt %d acquires", attempt);
        balance += amount; /* 非幂等：每次执行都改一次数据 */
        CHECK(sem2_post_checked(&lim) == 1, "attempt %d releases", attempt);
    }
    CHECK(sem2_value(&lim) == 1, "semaphore accounting is perfect");
    CHECK(balance == 200, "demonstrate double effect: balance=%d (expected 200)",
          balance);
    printf("    naive non-idempotent replay: balance=%d although semaphore "
           "was correct — count alone cannot prevent double application\n",
           balance);
}

/* ---------- 3) 幂等键去重：同一请求只生效一次 ---------- */

#define IDEM_KEY_MAX 40
#define IDEM_TABLE_CAP 4096

struct idem_record {
    char key[IDEM_KEY_MAX];
    int result;       /* 首次执行产生的结果（此处用余额快照表示） */
    int used;
};

struct idem_table {
    pthread_mutex_t lock;
    struct idem_record rec[IDEM_TABLE_CAP];
    int n;
    long applications; /* 真正产生副作用的次数 */
    int balance;       /* 受保护的业务数据（如账户余额） */
};

static void idem_init(struct idem_table *t) {
    pthread_mutex_init(&t->lock, NULL);
    t->n = 0;
    t->applications = 0;
    t->balance = 0;
}

/*
 * 幂等执行：以 key 标识“同一次逻辑执行”。
 * 锁内完成“查去重记录 -> 未见过则施加副作用并落记录”，
 * 等价于生产中 去重表/计数表 的唯一约束 + 同一事务提交
 * （或对象存储记录以幂等键去重）。返回 1=首次执行，0=重放。
 */
static int idem_execute(struct idem_table *t, const char *key, int amount) {
    pthread_mutex_lock(&t->lock);
    for (int i = 0; i < t->n; i++) {
        if (t->rec[i].used && strcmp(t->rec[i].key, key) == 0) {
            pthread_mutex_unlock(&t->lock);
            return 0; /* 重放：返回首次结果，不再改数据 */
        }
    }
    CHECK(t->n < IDEM_TABLE_CAP, "idem table full");
    t->balance += amount;              /* 唯一一次副作用 */
    t->applications++;
    struct idem_record *r = &t->rec[t->n++];
    r->used = 1;
    snprintf(r->key, sizeof(r->key), "%s", key);
    r->result = t->balance;
    pthread_mutex_unlock(&t->lock);
    return 1;
}

static void idempotent_serial_replays(void) {
    printf("[F3a] idempotency key: same key replayed 100 times serially\n");
    struct idem_table t;
    idem_init(&t);
    int first = 0, replays = 0;
    for (int i = 0; i < 100; i++) {
        if (idem_execute(&t, "request-42", 100)) first++;
        else replays++;
    }
    CHECK(first == 1, "exactly one first execution, got %d", first);
    CHECK(replays == 99, "99 replays, got %d", replays);
    CHECK(t.applications == 1, "side effect applied once, got %ld",
          t.applications);
    CHECK(t.balance == 100, "balance=%d must be 100", t.balance);
    pthread_mutex_destroy(&t.lock);
}

struct idem_race_arg {
    struct idem_table *t;
    sem2_t *lim;
    const char *key;
    int calls;
    long firsts;
};

static void *idem_race_worker(void *p) {
    struct idem_race_arg *a = p;
    long local_first = 0;
    for (int i = 0; i < a->calls; i++) {
        /* 外层信号量负责并发容量（cap=4），幂等表负责生效唯一性。 */
        if (sem2_wait(a->lim) == 1) {
            if (idem_execute(a->t, a->key, 100))
                local_first++;
            sem2_post(a->lim);
        }
    }
    /* 用 firsts 累计需加锁？这里每个线程写自己的槽更简单：
     * 借助 arg->firsts 不合适，改为返回值不可行；用全局原子。 */
    __sync_fetch_and_add(&a->firsts, local_first);
    return NULL;
}

static void idempotent_concurrent_replays(void) {
    printf("[F3b] 16 threads x 100 concurrent replays of the SAME key\n");
    struct idem_table t;
    idem_init(&t);
    sem2_t lim;
    sem2_init(&lim, 4); /* 容量层：最多 4 个在途 */

    enum { NT = 16, CALLS = 100 };
    pthread_t th[NT];
    struct idem_race_arg args[NT];
    for (int i = 0; i < NT; i++) {
        args[i].t = &t;
        args[i].lim = &lim;
        args[i].key = "race-key-7";
        args[i].calls = CALLS;
        args[i].firsts = 0;
        pthread_create(&th[i], NULL, idem_race_worker, &args[i]);
    }
    long total_first = 0;
    for (int i = 0; i < NT; i++) {
        pthread_join(th[i], NULL);
        total_first += args[i].firsts;
    }
    CHECK(total_first == 1, "exactly one concurrent first execution, got %ld",
          total_first);
    CHECK(t.applications == 1, "exactly one side effect under concurrency, got %ld",
          t.applications);
    CHECK(t.balance == 100, "balance=%d must be 100", t.balance);
    CHECK(sem2_value(&lim) == 4, "semaphore returned to cap 4, got %d",
          sem2_value(&lim));
    pthread_mutex_destroy(&t.lock);
}

int main(void) {
    retry_release_contained();
    non_idempotent_replay_hazard();
    idempotent_serial_replays();
    idempotent_concurrent_replays();

    printf("\nDesign rule: admission-by-count is a concurrency-capacity "
           "guard;\n");
    printf("effect uniqueness for non-idempotent operations is decided by the\n");
    printf("idempotency/dedup gate (unique key + atomic claim), which takes\n");
    printf("precedence because double application is irreversible data corruption.\n");

    if (g_fail == 0) {
        printf("RETRY-IDEM: PASS (bounded post contains retry releases; "
               "idempotency guarantees one effect)\n");
        return 0;
    }
    printf("RETRY-IDEM: FAIL (%d checks)\n", g_fail);
    return 1;
}
