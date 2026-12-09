#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "epoll3.h"

static int failures;
#define CHECK(cond, ...) do { \
    if (!(cond)) { \
        failures++; \
        fprintf(stderr, "FAIL [cap=%d] line %d: ", EP3_CAP, __LINE__); \
        fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); \
    } \
} while (0)

static long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000000000L + ts.tv_nsec;
}

int main(void) {
    ep3_t *ep = malloc(sizeof *ep);
    int *fds = malloc((size_t)EP3_CAP * sizeof(int));
    int *seen = calloc((size_t)EP3_CAP, sizeof(int));
    if (!ep || !fds || !seen) { fputs("alloc failed\n", stderr); return 1; }

    /* 1. 注册不等于就绪；就绪一次只派发一次；派发后 pending 回 0。 */
    ep3_init(ep);
    CHECK(ep3_add(ep, 100, 1u) == 1, "add fd100");
    CHECK(ep3_pending(ep) == 0, "registered fd must not be ready");
    CHECK(ep3_ready(ep, fds, 4) == 0, "no dispatch before notify");
    CHECK(ep3_notify(ep, 100) == 1, "notify fd100");
    CHECK(ep3_notify(ep, EP3_CAP + 7) == 0, "notify unregistered fd rejected");
    CHECK(ep3_pending(ep) == 1, "pending == 1 after one notify");
    CHECK(ep3_ready(ep, fds, 4) == 1 && fds[0] == 100, "dispatch exactly once");
    CHECK(ep3_pending(ep) == 0, "pending back to 0 after dispatch");
    CHECK(ep3_ready(ep, fds, 4) == 0, "no redispatch without new event");

    /* 连续取一万次：同一描述符最多出现一次（这里一次都不该再出现）。 */
    int extra = 0;
    for (int i = 0; i < 10000; i++) extra += ep3_ready(ep, fds, 4);
    CHECK(extra == 0, "10000 polls redelivered %d times", extra);

    /* 再次就绪后重新派发，且仍然只派发一次。 */
    CHECK(ep3_notify(ep, 100) == 1, "re-notify");
    CHECK(ep3_ready(ep, fds, 4) == 1 && fds[0] == 100, "redeliver on new event");
    CHECK(ep3_ready(ep, fds, 4) == 0, "drained after redelivery");

    /* 2. 注册数量不超过容量时全部可注册；超容量被拒。 */
    ep3_init(ep);
    for (int i = 0; i < EP3_CAP; i++) CHECK(ep3_add(ep, i, 1u) == 1, "add fd %d", i);
    /* 已注册 fd 区间是 [0, EP3_CAP)，未注册 fd 必须取在区间外。 */
    CHECK(ep3_add(ep, EP3_CAP + 1, 1u) == 0, "add beyond capacity must fail");
    CHECK(ep3_notify(ep, EP3_CAP + 1) == 0, "notify unregistered fd on full table must return");
    CHECK(ep3_pending(ep) == 0, "failed notify must not enqueue");

    /* 3. 同一时刻全部就绪：一次派发全部，每个恰好一次。 */
    for (int i = 0; i < EP3_CAP; i++) CHECK(ep3_notify(ep, i) == 1, "notify fd %d", i);
    CHECK(ep3_pending(ep) == EP3_CAP, "all fds pending");
    int got = ep3_ready(ep, fds, EP3_CAP);
    CHECK(got == EP3_CAP, "simultaneous ready: got %d want %d", got, EP3_CAP);
    memset(seen, 0, (size_t)EP3_CAP * sizeof(int));
    for (int i = 0; i < got; i++) {
        CHECK(fds[i] >= 0 && fds[i] < EP3_CAP, "fd %d out of range", fds[i]);
        seen[fds[i]]++;
    }
    for (int i = 0; i < EP3_CAP; i++) CHECK(seen[i] == 1, "fd %d dispatched %d times", i, seen[i]);
    CHECK(ep3_pending(ep) == 0, "pending 0 after full dispatch");

    /* 4. 重复通知在派发前合并；cap 截断后剩余条目下次继续；
     *    多轮循环同时压环形队列下标回绕。 */
    for (int round = 0; round < 4; round++) {
        for (int i = 0; i < EP3_CAP; i++) {
            CHECK(ep3_notify(ep, i) == 1, "notify round %d fd %d", round, i);
            CHECK(ep3_notify(ep, i) == 1, "duplicate notify round %d fd %d", round, i);
        }
        CHECK(ep3_pending(ep) == EP3_CAP, "coalesced pending round %d", round);
        memset(seen, 0, (size_t)EP3_CAP * sizeof(int));
        int total = 0, r;
        do {
            r = ep3_ready(ep, fds, 7);   /* 故意截断，留余量给下一次 */
            for (int i = 0; i < r; i++) {
                CHECK(fds[i] >= 0 && fds[i] < EP3_CAP, "bad fd in chunk");
                seen[fds[i]]++;
            }
            total += r;
        } while (r);
        CHECK(total == EP3_CAP, "round %d total %d want %d", round, total, EP3_CAP);
        for (int i = 0; i < EP3_CAP; i++) CHECK(seen[i] == 1, "round %d fd %d seen %d", round, i, seen[i]);
        CHECK(ep3_pending(ep) == 0, "round %d pending not zero", round);
    }

    /* 5. 性能：单次派发不超过 15ns（取多轮最小值压调度噪声）。
     *    插桩构建（asan/tsan/-O0）只打印数据不设阈值。 */
    double best = 1e18;
    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < EP3_CAP; i++) ep3_notify(ep, i);
        int chunk = (round == 3) ? 1 : 64;   /* 一轮单条派发，其余批量 */
        long t0 = now_ns();
        long total = 0;
        int r;
        do {
            r = ep3_ready(ep, fds, chunk);
            total += r;
        } while (r);
        long t1 = now_ns();
        CHECK(total == EP3_CAP, "timing round %d lost fds", round);
        double per = (double)(t1 - t0) / (double)total;
        if (per < best) best = per;
    }
    printf("epoll3 [cap=%d]: per-dispatch %.2f ns (best of 5, full-capacity drain)\n", EP3_CAP, best);
#if defined(__OPTIMIZE__) && !defined(__SANITIZE_ADDRESS__) && !defined(__SANITIZE_THREAD__)
    CHECK(best <= 15.0, "per-dispatch %.2f ns exceeds 15 ns", best);
#endif

    free(seen);
    free(fds);
    free(ep);
    if (failures == 0) {
        printf("epoll3 [cap=%d]: PASS (all one-shot/coalesce/capacity checks)\n", EP3_CAP);
        return 0;
    }
    fprintf(stderr, "epoll3 [cap=%d]: %d failure(s)\n", EP3_CAP, failures);
    return 1;
}
