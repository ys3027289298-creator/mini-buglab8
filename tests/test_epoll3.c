/*
 * test_epoll3.c —— epoll3 一次性就绪派发的仓库内规格测试。
 *
 * 与 verify_epoll/accept_epoll.c 的分工：
 *  - 本文件由 Makefile 构建（默认 ASan+UBSan，make MODE=tsan 下跑 TSan），
 *    是 `make run` 每次都会执行的快速回归；
 *  - 严格 15ns 时延基准与三套 sanitizer 的完整验收在 verify_epoll/。
 *
 * 覆盖任务八条：一次就绪只派发一次；派发后不再出现直到下次就绪；
 * 不超容量全部可派发；连续一万次取同一描述符至多一次；
 * 容量 8..6536 逐档；多描述符同时就绪各一次；派发完就绪计数归零。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "epoll3.h"

static int g_fail;

#define CHECK(cond, ...) do {                                                \
    if (!(cond)) {                                                           \
        g_fail++;                                                            \
        printf("  FAIL %s:%d: ", __FILE__, __LINE__);                        \
        printf(__VA_ARGS__);                                                 \
        printf("\n");                                                        \
    }                                                                        \
} while (0)

/* 报告中的原始复现：注册 -> 一次就绪 -> 取一条 -> 不处理再取。 */
static void test_reported_repro(void) {
    printf("[1/7] 报告复现：取过一次后再取不得返回同一描述符\n");
    ep3_t e;
    ep3_init(&e); /* 默认容量 EP3=8 */
    CHECK(ep3_capacity(&e) == EP3_CAP_DEFAULT, "默认容量应为 %d",
          EP3_CAP_DEFAULT);
    CHECK(ep3_add(&e, 3, 1u) == 1, "注册 fd=3 应成功");
    CHECK(ep3_registered(&e) == 1, "注册数=1");
    CHECK(ep3_ready_count(&e) == 0, "注册不得自带就绪，count=%d",
          ep3_ready_count(&e));

    int fds[4];
    CHECK(ep3_ready(&e, fds, 4) == 0, "无就绪时取应为 0");

    /* 内核/事件源只报告了一次就绪。 */
    CHECK(ep3_mark(&e, 3) == 1, "mark(fd=3) 应成功");
    CHECK(ep3_ready_count(&e) == 1, "一次就绪后计数=1，实际 %d",
          ep3_ready_count(&e));

    int r1 = ep3_ready(&e, fds, 4);
    CHECK(r1 == 1 && fds[0] == 3, "第一次取应得 fd=3，r=%d fd=%d", r1,
          r1 == 1 ? fds[0] : -1);
    CHECK(ep3_ready_count(&e) == 0, "派发后就绪计数必须归零，实际 %d",
          ep3_ready_count(&e));

    /* 不处理、直接再取：旧实现这里又返回 1（同一 fd）。 */
    for (int i = 0; i < 9; i++) {
        int r = ep3_ready(&e, fds, 4);
        CHECK(r == 0, "第 %d 次重复取应返回 0，实际 %d（fd=%d）", i + 2, r,
              r > 0 ? fds[0] : -1);
    }
    ep3_destroy(&e);
}

/* 第 5 条：一次就绪后连续取一万次，同一描述符最多出现一次。 */
static void test_10k_fetches_once(void) {
    printf("[2/7] 连续 10000 次取值，同一描述符至多出现一次\n");
    ep3_t e;
    ep3_init(&e);
    ep3_add(&e, 7, 1u);
    ep3_mark(&e, 7);

    int one = -1;
    int appearances = 0;
    int zero_calls = 0;
    for (int i = 0; i < 10000; i++) {
        int r = ep3_ready(&e, &one, 1);
        if (r == 1) {
            appearances++;
            CHECK(one == 7, "出现的 fd 应为 7，实际 %d（第 %d 次取）", one, i);
        } else {
            zero_calls++;
        }
    }
    CHECK(appearances == 1, "一万次中 fd=7 出现 %d 次，必须恰好 1",
          appearances);
    CHECK(zero_calls == 9999, "空取次数应为 9999，实际 %d", zero_calls);
    CHECK(ep3_ready_count(&e) == 0, "结束就绪计数=%d", ep3_ready_count(&e));
    ep3_destroy(&e);
}

/* 第 7 条 + 报告里的三个描述符：同时就绪全部各派发一次。 */
static void test_three_simultaneous(void) {
    printf("[3/7] 三个描述符同时就绪，全部派发且各一次\n");
    ep3_t e;
    ep3_init(&e);
    const int fds[3] = { 10, 11, 12 };
    for (int i = 0; i < 3; i++)
        CHECK(ep3_add(&e, fds[i], 1u) == 1, "注册 fd=%d", fds[i]);
    for (int i = 0; i < 3; i++)
        CHECK(ep3_mark(&e, fds[i]) == 1, "mark fd=%d", fds[i]);
    CHECK(ep3_ready_count(&e) == 3, "三个就绪计数=3，实际 %d",
          ep3_ready_count(&e));
    CHECK(ep3_state(&e, 10) == EP3_ST_READY, "fd=10 应为 READY");

    int out[8];
    int r = ep3_ready(&e, out, 8);
    CHECK(r == 3, "一次批次应派发 3 条，实际 %d", r);
    int seen[3] = { 0, 0, 0 };
    for (int i = 0; i < r; i++) {
        for (int j = 0; j < 3; j++) {
            if (out[i] == fds[j]) {
                CHECK(seen[j] == 0, "fd=%d 在批次内重复", fds[j]);
                seen[j]++;
            }
        }
    }
    for (int j = 0; j < 3; j++)
        CHECK(seen[j] == 1, "fd=%d 必须恰好派发一次", fds[j]);
    CHECK(ep3_ready_count(&e) == 0, "批次后计数归零，实际 %d",
          ep3_ready_count(&e));
    CHECK(ep3_state(&e, 10) == EP3_ST_IDLE, "派发后 fd=10 应为 IDLE");

    for (int i = 0; i < 1000; i++)
        CHECK(ep3_ready(&e, out, 8) == 0, "第 %d 次后续取必须为空", i);
    ep3_destroy(&e);
}

/* 第 2 条生命周期：小缓冲逐取、部分派发、再次就绪才重现、重复 mark 合并。 */
static void test_lifecycle(void) {
    printf("[4/7] 派发消费语义：部分派发 / 下次就绪才重现 / 重复就绪合并\n");
    ep3_t e;
    ep3_init(&e);
    for (int i = 1; i <= 3; i++)
        CHECK(ep3_add(&e, i, 1u) == 1, "add fd=%d", i);
    for (int i = 1; i <= 3; i++)
        ep3_mark(&e, i);

    int fd = -1;
    const int expect[3] = { 1, 2, 3 }; /* FIFO 顺序即注册/入队顺序 */
    for (int i = 0; i < 3; i++) {
        int r = ep3_ready(&e, &fd, 1); /* 输出缓冲一次只放一条 */
        CHECK(r == 1 && fd == expect[i],
              "第 %d 条应得 fd=%d，实际 r=%d fd=%d", i + 1, expect[i], r, fd);
        CHECK(ep3_ready_count(&e) == 2 - i, "第 %d 次后计数=%d", i + 1,
              ep3_ready_count(&e));
    }
    CHECK(ep3_ready(&e, &fd, 1) == 0, "队列清空后再取为 0");

    /* 同一描述符的下一次就绪：可以再次派发。 */
    CHECK(ep3_mark(&e, 2) == 1, "fd=2 再次就绪");
    CHECK(ep3_ready(&e, &fd, 1) == 1 && fd == 2, "fd=2 第二次就绪应派发");
    CHECK(ep3_ready_count(&e) == 0, "再次派发后归零");

    /* 未消费期间重复 mark 同一 fd 多次，只合并成一条。 */
    for (int i = 0; i < 100; i++)
        CHECK(ep3_mark(&e, 1) == 1, "重复 mark fd=1 第 %d 次", i);
    CHECK(ep3_ready_count(&e) == 1, "100 次重复就绪合并为 1 条，count=%d",
          ep3_ready_count(&e));
    CHECK(ep3_ready(&e, &fd, 1) == 1 && fd == 1, "合并后只派发 fd=1 一次");
    CHECK(ep3_ready(&e, &fd, 1) == 0, "合并条目消费后无残留");

    /* 100 个“就绪-派发”来回，每轮计数都回到 0。 */
    for (int i = 0; i < 100; i++) {
        ep3_mark(&e, 3);
        CHECK(ep3_ready(&e, &fd, 1) == 1 && fd == 3,
              "来回 %d 派发 fd=3", i);
        CHECK(ep3_ready_count(&e) == 0, "来回 %d 结束计数=%d", i,
              ep3_ready_count(&e));
    }
    ep3_destroy(&e);
}

/* 第 3 条边界：容量满才拒绝、重复 fd 拒绝、满额全部可派发。 */
static void test_capacity_boundary(void) {
    printf("[5/7] 容量边界与注册去重\n");
    ep3_t e;
    CHECK(ep3_init_cap(&e, EP3_CAP_MIN) == 1, "cap=8 构造成功");
    for (int i = 0; i < EP3_CAP_MIN; i++)
        CHECK(ep3_add(&e, 200 + i, 1u) == 1, "满额注册 %d", i);
    CHECK(ep3_add(&e, 999, 1u) == 0, "超过容量必须拒绝");
    CHECK(ep3_add(&e, 200, 1u) == 0, "重复 fd 必须拒绝");
    CHECK(ep3_registered(&e) == EP3_CAP_MIN, "在册数=8");

    for (int i = 0; i < EP3_CAP_MIN; i++)
        ep3_mark_slot(&e, i);
    int out[EP3_CAP_MIN];
    int r = ep3_ready(&e, out, EP3_CAP_MIN);
    CHECK(r == EP3_CAP_MIN, "满额就绪一次派发 %d 条，实际 %d",
          EP3_CAP_MIN, r);
    CHECK(ep3_ready_count(&e) == 0, "满额派发后计数归零");
    ep3_destroy(&e);

    /* 非法容量构造失败且后续调用安全。 */
    ep3_t bad;
    CHECK(ep3_init_cap(&bad, 7) == 0, "cap=7 越下界应失败");
    CHECK(ep3_init_cap(&bad, EP3_CAP_MAX + 1) == 0, "cap=6537 越上界应失败");
    CHECK(ep3_add(&bad, 1, 1u) == 0, "失败实例 add 安全返回 0");
    CHECK(ep3_ready(&bad, out, 8) == 0, "失败实例 ready 安全返回 0");
    CHECK(ep3_ready_count(&bad) == 0, "失败实例计数 0");
    ep3_destroy(&bad); /* 未分配资源，destroy 也必须安全 */

    /* NULL 实例与空缓冲必须安全返回。 */
    int out2[4];
    ep3_status_t st[4];
    CHECK(ep3_ready(NULL, out2, 8) == 0, "NULL 实例 ready 安全");
    CHECK(ep3_ready(&e, NULL, 8) == 0, "NULL 输出缓冲安全");
    CHECK(ep3_snapshot(NULL, st, 4) == 0, "NULL 快照实例安全");
    CHECK(ep3_mark(NULL, 1) == 0, "NULL mark 安全");
}

/* 状态接口：ep3_state / ep3_snapshot 供前端按接口显示状态。 */
static void test_status_api(void) {
    printf("[6/7] 状态快照接口（前端状态来源）\n");
    ep3_t e;
    ep3_init(&e);
    ep3_add(&e, 300, 1u);
    ep3_add(&e, 301, 2u);

    ep3_status_t snap[8];
    CHECK(ep3_snapshot(&e, snap, 8) == 2, "快照返回行数 2");
    CHECK(snap[0].fd == 300 && snap[0].state == EP3_ST_IDLE &&
          snap[0].events == 1u, "行 0 初始 IDLE");
    CHECK(snap[1].fd == 301 && snap[1].state == EP3_ST_IDLE &&
          snap[1].events == 2u, "行 1 初始 IDLE");
    CHECK(ep3_snapshot(&e, NULL, 0) == 2, "NULL 缓冲只查询行数");

    ep3_mark(&e, 300);
    CHECK(ep3_state(&e, 300) == EP3_ST_READY, "mark 后 300 READY");
    CHECK(ep3_state(&e, 301) == EP3_ST_IDLE, "301 仍 IDLE");
    CHECK(ep3_state(&e, 999) == EP3_ST_UNKNOWN, "未注册 fd UNKNOWN");
    int n = ep3_snapshot(&e, snap, 8);
    CHECK(n == 2 && snap[0].state == EP3_ST_READY &&
          snap[1].state == EP3_ST_IDLE, "快照反映 READY/IDLE");

    int fds[2];
    CHECK(ep3_ready(&e, fds, 2) == 1 && fds[0] == 300, "只派发 300");
    CHECK(ep3_state(&e, 300) == EP3_ST_IDLE, "派发后 300 回 IDLE");
    ep3_destroy(&e);
}

/* 第 6 条：容量 8..6536 每一档都满足前四条（全档扫描）。 */
static void test_capacity_sweep(void) {
    printf("[7/7] 容量逐档扫描 8..%d（每档注册满、同时就绪、各派发一次）\n",
          EP3_CAP_MAX);
    enum { FD_BASE = 100000 };
    unsigned char *seen = (unsigned char *)calloc((size_t)EP3_CAP_MAX, 1);
    CHECK(seen != NULL, "seen 位图分配");

    for (int cap = EP3_CAP_MIN; cap <= EP3_CAP_MAX; cap++) {
        ep3_t e;
        if (ep3_init_cap(&e, cap) != 1) {
            printf("  FAIL %s:%d: cap=%d 构造失败\n", __FILE__, __LINE__, cap);
            g_fail++;
            continue;
        }

        for (int i = 0; i < cap; i++) {
            if (ep3_add(&e, FD_BASE + i, 1u) != 1) {
                printf("  FAIL cap=%d add slot=%d\n", cap, i);
                g_fail++;
                break;
            }
        }
        if (ep3_registered(&e) != cap) {
            printf("  FAIL cap=%d registered=%d\n", cap,
                   ep3_registered(&e));
            g_fail++;
        }
        /* 满额后再注册必须被拒（第 3 条容量侧）。 */
        if (ep3_add(&e, FD_BASE + cap, 1u) != 0) {
            printf("  FAIL cap=%d 超容量注册未拒绝\n", cap);
            g_fail++;
        }

        /* 全部就绪：走槽位快速注入（每档 O(cap)）。 */
        for (int i = 0; i < cap; i++)
            ep3_mark_slot(&e, i);
        if (ep3_ready_count(&e) != cap) {
            printf("  FAIL cap=%d 就绪计数=%d != %d\n", cap,
                   ep3_ready_count(&e), cap);
            g_fail++;
        }

        /* 主校验：分块派发，FIFO 顺序必须恰为 FD_BASE+0..cap-1，
         * 每个 fd 出现且仅出现一次，结束计数为 0。 */
        memset(seen, 0, (size_t)cap);
        int out[64];
        int delivered = 0;
        for (;;) {
            int r = ep3_ready(&e, out, 64);
            if (r == 0)
                break;
            for (int k = 0; k < r; k++) {
                int fd = out[k];
                int idx = fd - FD_BASE;
                if (idx < 0 || idx >= cap) {
                    printf("  FAIL cap=%d 越界 fd=%d\n", cap, fd);
                    g_fail++;
                    continue;
                }
                if (seen[idx]) {
                    printf("  FAIL cap=%d fd=%d 重复派发\n", cap, fd);
                    g_fail++;
                }
                seen[idx] = 1;
                if (fd != FD_BASE + delivered) {
                    printf("  FAIL cap=%d 顺序错: 第 %d 条 fd=%d 期望 %d\n",
                           cap, delivered, fd, FD_BASE + delivered);
                    g_fail++;
                }
                delivered++;
            }
        }
        if (delivered != cap) {
            printf("  FAIL cap=%d 派发总数 %d != %d\n", cap, delivered, cap);
            g_fail++;
        }
        for (int i = 0; i < cap; i++) {
            if (!seen[i]) {
                printf("  FAIL cap=%d fd=%d 未派发\n", cap, FD_BASE + i);
                g_fail++;
                break;
            }
        }
        if (ep3_ready_count(&e) != 0) {
            printf("  FAIL cap=%d 结束就绪计数=%d\n", cap,
                   ep3_ready_count(&e));
            g_fail++;
        }
        if (ep3_ready(&e, out, 64) != 0) {
            printf("  FAIL cap=%d 收尾再取非 0\n", cap);
            g_fail++;
        }

        /* 最大档追加：排空一个完整周期后，按 fd 的哈希注入路径
         * 重新就绪若干分散槽位，仍须各派发一次、计数归零。 */
        if (cap == EP3_CAP_MAX) {
            const int probes[] = { 0, 1, 123, cap / 2, cap - 2, cap - 1 };
            int got[64];
            int np = (int)(sizeof(probes) / sizeof(probes[0]));
            for (int p = 0; p < np; p++) {
                if (ep3_mark(&e, FD_BASE + probes[p]) != 1) {
                    printf("  FAIL cap=%d fd-mark slot=%d\n", cap,
                           probes[p]);
                    g_fail++;
                }
            }
            int rr = ep3_ready(&e, got, 64);
            if (rr != np) {
                printf("  FAIL cap=%d 探针派发 %d != %d\n", cap, rr, np);
                g_fail++;
            }
            for (int p = 0; p < rr; p++) {
                int want = FD_BASE + probes[p]; /* 标记顺序即 FIFO 顺序 */
                if (got[p] != want) {
                    printf("  FAIL cap=%d 探针顺序 got=%d want=%d\n", cap,
                           got[p], want);
                    g_fail++;
                }
            }
            if (ep3_ready_count(&e) != 0) {
                printf("  FAIL cap=%d 探针后计数=%d\n", cap,
                       ep3_ready_count(&e));
                g_fail++;
            }
        }
        ep3_destroy(&e);

        if ((cap - EP3_CAP_MIN) % 1024 == 0)
            printf("    ... 已完成容量档 %d\n", cap);
    }
    free(seen);
    printf("    容量 8..%d 共 %d 档全部校验完毕\n", EP3_CAP_MAX,
           EP3_CAP_MAX - EP3_CAP_MIN + 1);
}

int main(void) {
    test_reported_repro();
    test_10k_fetches_once();
    test_three_simultaneous();
    test_lifecycle();
    test_capacity_boundary();
    test_status_api();
    test_capacity_sweep();

    if (g_fail == 0) {
        printf("epoll3: ALL CHECKS PASSED (八条目标的功能/容量部分)\n");
        return 0;
    }
    printf("epoll3: %d 项检查失败\n", g_fail);
    return 1;
}
