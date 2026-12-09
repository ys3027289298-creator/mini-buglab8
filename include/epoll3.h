#ifndef EP3_H
#define EP3_H

#include <stddef.h>

/*
 * epoll3 —— 描述符就绪派发器（事件循环网络路径上的就绪表）。
 *
 * 对应任务里的缺陷模型：
 *   - 旧实现 ep3_add() 把每个新注册项的 ready 直接置 1（注册即就绪）；
 *   - 旧实现 ep3_ready() 每次全表扫描所有 ready 项，却从不清锁存；
 *     于是同一次就绪会被反复取出：取一次有一条，不处理再取还是同一条，
 *     一个只就绪过一次的描述符一秒被派发几万次，三个描述符被反复派发。
 *
 * 本实现的不变量（逐条对应验收八条）：
 *   1. 一次就绪（ep3_mark）只产生一条待派发记录，队列里同一槽位至多一条；
 *   2. ep3_ready() 取出即消费（出队 + 清 ready 锁存），同一描述符在下次
 *      ep3_mark() 之前绝不会再次出现；
 *   3. 注册数 n <= cap 时，每个已注册描述符都能被派发（add 满额才拒绝）；
 *   4. 派发热路径是环形 FIFO 弹出，单次派发为常数条指令（验收 <= 15ns）；
 *   5. 一次就绪后连续取一万次，同一描述符最多出现一次；
 *   6. 容量可在 8..6536 逐档构造，每档都满足前四条（ep3_init_cap）；
 *   7. 同一时刻多个描述符就绪时，一次 ep3_ready() 批次把它们各派发一次；
 *   8. 整批派发完后就绪计数 ep3_ready_count() 回到 0。
 *
 * 线程模型：典型单线程事件循环——ep3_mark 由循环拿到 epoll_wait 结果后
 * 调用，ep3_ready 在同一线程派发；本结构不加锁，跨线程使用需由调用方
 * 自行串行化（状态接口读的是发布出去的快照，而不是这个热表）。
 */

/* 容量档位边界（任务第 6 条：8 到 6536 每一档）。 */
#define EP3_CAP_MIN     8
#define EP3_CAP_MAX     6536
#define EP3_CAP_DEFAULT 8

/* 兼容旧头里的编译期容量宏 `#define EP3 8`：
 * 未在编译命令或此前定义时默认 8，ep3_init() 按它构造。
 * 需要逐档改变容量的新代码请直接用 ep3_init_cap()，无需重编译。 */
#ifndef EP3
#define EP3 EP3_CAP_DEFAULT
#endif

/* 注册项状态（供状态接口/前端展示）。 */
enum {
    EP3_ST_UNKNOWN = 0, /* 未注册 */
    EP3_ST_IDLE    = 1, /* 已注册，当前无待派发就绪 */
    EP3_ST_READY   = 2  /* 已就绪，在就绪队列中等待派发 */
};

/* 注册表中的一行：一个被关注的描述符。 */
typedef struct {
    int          fd;      /* 描述符编号 */
    unsigned int events;  /* 注册关注的事件掩码（bit0 = 可读/就绪） */
    int          ready;   /* 就绪锁存：1 = 有待派发事件且本槽在就绪队列中 */
} ep3ent_t;

/* 就绪派发器：槽位表 + 就绪环形 FIFO + fd→槽位哈希索引。 */
typedef struct ep3 {
    ep3ent_t *tab;   /* 槽位表，共 cap 项，已注册的占 [0, n) */
    int      *q;     /* 就绪 FIFO，元素是槽位下标，环形，容量 cap */
    int      *hkey;  /* fd→slot 开址哈希的键桶（fd），空桶对应 hslot=-1 */
    int      *hslot; /* fd→slot 开址哈希的值桶（槽位下标），初值全 -1 */
    int       hmask; /* 哈希桶数 - 1（桶数为 2 的幂且 >= 2*cap，负载 <= 0.5） */
    int       cap;   /* 容量：可注册描述符上限 */
    int       n;     /* 已注册描述符数 */
    int       qh;    /* 队头：下一个派发位置 */
    int       qt;    /* 队尾：下一个入队位置 */
    int       qlen;  /* 队列长度，即当前就绪计数 */
} ep3_t;

/* 前端状态接口的一行快照。 */
typedef struct {
    int          fd;
    int          state;   /* EP3_ST_IDLE / EP3_ST_READY */
    unsigned int events;
} ep3_status_t;

/* 生命周期。ep3_init() 以编译期 EP3（默认 8）为容量；
 * ep3_init_cap() 在 8..6536 之间逐档指定容量，成功返回 1。 */
void ep3_init(ep3_t *e);
int  ep3_init_cap(ep3_t *e, int cap);
void ep3_destroy(ep3_t *e);

/* 注册描述符（写注册表事件表）。成功 1；容量已满或 fd 重复返回 0。
 * 注册本身不产生就绪——就绪只能由 ep3_mark 报告。 */
int ep3_add(ep3_t *e, int fd, unsigned events);

/* 报告一个描述符就绪（对应事件循环从 epoll_wait 拿到该 fd）。
 * 按 fd 查槽；成功 1，fd 未注册返回 0。
 * 若该槽已有未消费的就绪，本次报告合并进同一条队列记录（去重/风暴收敛），
 * 因此一次就绪周期内同一描述符在队列中至多一条。 */
int ep3_mark(ep3_t *e, int fd);

/* 事件源直接持有槽位号时的 O(1) 就绪注入（ep3_add 的槽位即下标）。 */
int ep3_mark_slot(ep3_t *e, int slot);

/* 派发：把至多 cap 条就绪 fd 写入 fds，取出的同时出队并清锁存。
 * 返回实际写出条数；fds/cap 为输出缓冲及其容量。
 * 输出缓冲小于待派发数时，剩余条目留在队列中，下次调用继续派发，
 * 已写出的条目不重复。 */
int ep3_ready(ep3_t *e, int *fds, int cap);

/* 当前就绪计数（待派发条数）；整批派发完为 0。 */
int ep3_ready_count(const ep3_t *e);
int ep3_registered(const ep3_t *e);
int ep3_capacity(const ep3_t *e);

/* 单个描述符状态：EP3_ST_UNKNOWN / EP3_ST_IDLE / EP3_ST_READY。 */
int ep3_state(const ep3_t *e, int fd);

/* 状态快照（前端按接口显示每个描述符的状态）：
 * 把至多 cap 行写入 out，返回注册表总行数 n。
 * out 为 NULL 或 cap<=0 时只返回行数，不写内存。 */
int ep3_snapshot(const ep3_t *e, ep3_status_t *out, int cap);

#endif /* EP3_H */
