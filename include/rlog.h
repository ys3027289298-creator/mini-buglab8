#ifndef RLOG_H
#define RLOG_H
#include <stdint.h>
#include <stddef.h>

/* 回收记录：危险指针每完成一轮扫描回收，就往“回收表”写一行。
 * 优先写 sqlite（recycle 表）；环境没有 libsqlite3 或打开失败时
 * 自动回退到同目录的 CSV 文件，接口不变。前端/接口只认这里的数据。 */

typedef struct {
    uint64_t round;       /* 第几轮回收：由 rlog 统一编号，跨进程单调递增 */
    double   ts;          /* 写入时刻（秒，单调时钟相对值） */
    int      thread_id;   /* 触发本轮扫描的线程 */
    int      scanned;     /* 本轮扫描的退休节点数 */
    int      reclaimed;   /* 本轮实际回收数 */
    int      busy;        /* 本轮因仍被保护而留下的节点数 */
    uint64_t total;       /* 截至本轮的累计回收数，同样由 rlog 维护 */
} rlog_row_t;

typedef struct rlog rlog_t;

/* path 为 sqlite 数据库文件路径；返回 NULL 表示两种后端都打不开。 */
rlog_t *rlog_open(const char *path);
void    rlog_close(rlog_t *r);

/* 追加一轮回收记录。 */
int rlog_append(rlog_t *r, const rlog_row_t *row);

/* 回收表行数（已经记录了多少轮）。 */
size_t rlog_count(rlog_t *r);

/* 读出全部记录到 rows（调用方 free），返回条数；失败返回 -1。
 * 仅给 CLI 与小规模 CSV 后端使用；服务端按轮次查询用下面的分页接口。 */
int rlog_all(rlog_t *r, rlog_row_t **rows);

/* 汇总：轮数（表行数）、最大轮次、累计回收总数。
 * sqlite 走 COUNT/MAX/SUM 聚合，不把整表读进内存；CSV 回退后端全文件扫描。 */
int rlog_summary(rlog_t *r, uint64_t *rounds, uint64_t *max_round, uint64_t *total);

/* 轮次分页查询：from >= 0 时只保留 round > from 的记录；
 * 取按 round 升序的最后 limit 条（即最新的若干轮）。
 * sqlite 用 WHERE/ORDER BY/LIMIT 在库内完成；CSV 后端全量读入后切片。
 * 成功返回条数并把 *rows 指向 malloc 数组（调用方 free），失败返回 -1。 */
int rlog_query_rounds(rlog_t *r, int limit, long from, rlog_row_t **rows);

/* 累计回收总数（所有轮次 reclaimed 之和）。 */
uint64_t rlog_total_reclaimed(rlog_t *r);
const char *rlog_backend(rlog_t *r); /* "sqlite" 或 "csv" */

#endif
