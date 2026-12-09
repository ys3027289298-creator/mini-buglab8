#ifndef WORKQUEUE_H
#define WORKQUEUE_H

#include <stddef.h>
#include <pthread.h>

/*
 * workqueue —— 多生产者多消费者任务队列（C11，无锁快路径）
 *
 * 三个环节的修复与行为约定：
 *
 * 1) 取任务（wq_steal / wq_steal_token）
 *    每个槽位是一个三态（实际四态）状态机，所有迁移都是原子 CAS：
 *
 *        FREE ──push CAS──> RESERVED ──发布──> PENDING ──steal CAS──> CLAIMED
 *         ^                                                          │
 *         └──────────────── done CAS（唯一一次记账 -1）──────────────┘
 *
 *    steal 只接受 PENDING 并把它 CAS 成 CLAIMED；同一个槽位的 PENDING->CLAIMED
 *    迁移全局只有一次成功，因此同一个任务条目在任一时刻只会被一个消费者取走，
 *    多线程下同样成立（线性化点就是那次 CAS）。
 *
 * 2) 任务做完（wq_done_token / wq_done）
 *    执行完必须显式完成：CLAIMED -> FREE 的 CAS 成功才把队列长度 n 减一，
 *    槽位随即可以被新入队复用。只改业务状态而不完成条目，队列长度不会下降
 *    （旧实现的缺陷）。重复完成同一条目时 CAS 不会第二次成功，长度不会多减，
 *    已执行过的条目也不可能重新变成 PENDING 被取第二次。
 *
 * 3) 队列满（wq_push / wq_push_wait）
 *    容量固定为 init 时给定的 cap（16..1024）。满了之后：
 *      - wq_push 立即返回 0 表示“拒绝”，并累加 wq_rejected_count() 计数；
 *        绝不覆盖任何还没被取走（PENDING）或正在执行（CLAIMED）的条目；
 *      - wq_push_wait 阻塞，直到有消费者完成任务释放槽位后再入队（“等”）。
 *    被拒绝的是“新来的任务”，队列里的旧任务一条不丢；拒绝次数可观测，
 *    不会出现“丢了多少条在日志里看不出来”。
 *
 * ---------------------------------------------------------------------------
 * 任务号重复时以哪一份为准（身份判据）
 * ---------------------------------------------------------------------------
 * 旧实现按任务号 id 判重/对账，但 id 只是上层给的业务载荷，不保证唯一：
 * 同一个订单号重试两次，上层会用同一个 id 发起两次入队。此时“按号判”无法
 * 区分“同一条目被两个消费者重取”和“同一业务任务的两次重试”。
 *
 * 本队列的判据是：
 *   - 队列条目的唯一身份是“入队实例号” seq：每一次成功的 wq_push 都分配
 *     一个全局单调递增的新 seq（从 1 开始），与 id 是否重复无关。
 *   - wq_steal_token 把该条目的 seq 作为令牌 token 交给消费者；完成时用
 *     wq_done_token(q, token) 精确关闭“那一个条目”。
 *   - 因此同一个 id 重试两次 = 两个不同 seq 的条目：它们各自被认领一次、
 *     执行一次、完成移除一次，是两次合法执行，不是重复取走。
 *   - 旧接口 wq_done(q, id) 只持有任务号，无法区分同号的多个在执行条目；
 *     为兼容它保留的确定性规则是 FIFO：关闭当前所有 CLAIMED 且 id 相同的
 *     条目里 seq 最小（最早入队）的那一个。需要精确对账的调用方必须使用
 *     token 接口。
 *   - 槽位被 done 释放后可被新的入队复用，但新条目携带新的 seq；旧 token
 *     再去 wq_done_token 只会找不到匹配的 CLAIMED 条目并返回 0，不会误关
 *     新条目。硬不变量：一个条目被执行（完成）之后，不可能再回到队列里被
 *     取第二次；能再次出现的同号任务只能是一次新的入队实例。
 *
 * 计数口径（重复执行与队列长度分开核算）：
 *   wq_len() == q->n == 当前处于 RESERVED/PENDING/CLAIMED 的槽位数，
 *   即“已入队但尚未完成”的条目数（含正在执行的）。它与“每个任务号被执行
 *   了几次”是两个独立指标，验收时分别用执行台账和长度模型核对。
 *
 * 容量取舍：cap 越大，满拒绝越少、并发余量越大，但槽位内存 O(cap)
 * （每个 wqent_t 16 字节，cap=1024 约 16 KiB）；cap 越小越省内存，
 * 但更早拒绝/等待。默认 wq_init 用历史容量 WQ=16 的内联存储；
 * wq_init_cap 可在 16..1024 之间选择，按容量分配。
 */

#define WQ 16                 /* 历史默认容量，wq_init 使用 */
#define WQ_MIN_CAP 16         /* 目标 7 的容量下界 */
#define WQ_MAX_CAP 1024       /* 目标 7 的容量上界 */

enum wq_state {
    WQ_FREE     = 0, /* 槽位空闲 */
    WQ_RESERVED = 1, /* push 已原子占槽，正在写 id/seq，尚未对消费者发布 */
    WQ_PENDING  = 2, /* 已发布，等待消费者认领 */
    WQ_CLAIMED  = 3  /* 已被一个消费者认领，执行中；完成后回到 WQ_FREE */
};

typedef struct {
    int id;                 /* 任务号：业务载荷，允许重复，不是条目身份 */
    int state;              /* enum wq_state；跨线程迁移一律走原子操作 */
    unsigned long seq;      /* 入队实例号：条目唯一身份 / 认领令牌 */
} wqent_t;

typedef struct wq {
    wqent_t *e;             /* cap 个槽位；wq_init 指向 inline_e，wq_init_cap 指向堆数组 */
    wqent_t inline_e[WQ];   /* wq_init 的内联存储，保持“栈上 wq_t + wq_init”可用 */
    int cap;                /* 实际容量，恒在 [WQ_MIN_CAP, WQ_MAX_CAP] */
    int dyn;                /* e 是否为 wq_init_cap 分配、需要 wq_destroy 释放 */

    int n;                  /* 队列长度镜像：非 FREE 槽位数，原子维护；兼容旧字段名 */
    unsigned steal_cursor;  /* steal 轮转扫描起点（原子 fetch-add） */
    unsigned long next_seq; /* 下一个入队实例号，从 1 开始（原子 fetch-add）；
                             * 已分配的 seq 同时用作 push 扫描的轮转起点 */
    long rejected;          /* 累计“满而拒绝”次数（行为可观测，仅拒绝路径更新） */

    /* 仅 wq_push_wait 的阻塞等待使用；无等待者时不进入慢路径。
     * 内嵌类型，wq_init 时初始化、wq_destroy 时销毁。 */
    pthread_mutex_t wait_mu;
    pthread_cond_t  not_full;
    int wait_ready;
} wq_t;

#ifdef __cplusplus
extern "C" {
#endif

/* 初始化一个容量 WQ=16 的队列，使用结构体内联数组，无需 wq_destroy。 */
void wq_init(wq_t *q);

/* 按容量初始化：cap 会被钳制到 [16,1024]。
 * 成功返回 0；cap 非法或内存分配失败返回 -1（此时仍可用默认 16 内联队列）。 */
int  wq_init_cap(wq_t *q, int cap);

/* 释放 wq_init_cap 分配的槽位与等待同步对象；wq_init 的内联队列为空操作。
 * 允许对同一 q 重复调用前先重新 init。 */
void wq_destroy(wq_t *q);

/* 非阻塞入队。成功返回 1；队列满返回 0（拒绝，rejected 加一），
 * 不会覆盖任何已有条目。 */
int  wq_push(wq_t *q, int id);

/* 阻塞入队：队列满时等待 wq_done 释放槽位，直到入队成功。恒返回 1。 */
int  wq_push_wait(wq_t *q, int id);

/* 认领一个待取任务：成功返回 1，*id 为任务号；队列没有 PENDING 条目返回 0。
 * 认领即把条目置为 CLAIMED，其他消费者不可能再拿到同一条目。 */
int  wq_steal(wq_t *q, int *id);

/* 同 wq_steal，额外通过 *token 返回该条目的入队实例号，供 wq_done_token 精确完成。
 * token 可为 NULL（等价于 wq_steal）。 */
int  wq_steal_token(wq_t *q, int *id, unsigned long *token);

/* 按任务号完成：关闭同 id 中最早入队（seq 最小）的 CLAIMED 条目。
 * 发生一次真实迁移返回 1 且长度减一；没有可完成的同号在执行条目返回 0，
 * 长度不变（重复完成不会多减）。 */
int  wq_done(wq_t *q, int id);

/* 按认领令牌精确完成条目。成功返回 1 且长度减一；
 * 令牌无效、条目已完成或已被新实例复用返回 0，长度不变。 */
int  wq_done_token(wq_t *q, unsigned long token);

/* 当前队列长度（已入队未完成的条目数），恒在 [0, cap]。 */
int  wq_len(const wq_t *q);

/* 当前容量。 */
int  wq_cap(const wq_t *q);

/* 累计满拒绝次数（仅 wq_push 拒绝时增加；wq_push_wait 的等待不计拒绝）。 */
long wq_rejected_count(const wq_t *q);

/* 白盒核对：逐槽原子扫描 state != FREE 的槽位数，应与 wq_len() 在静止时相等。 */
int  wq_occupied_scan(const wq_t *q);

#ifdef __cplusplus
}
#endif

#endif /* WORKQUEUE_H */
