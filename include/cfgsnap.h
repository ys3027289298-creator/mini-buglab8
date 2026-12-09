/*
 * cfgsnap —— 服务端配置快照：一把顺序锁保护 2~CFG_MAX_FIELDS 个字段。
 *
 * 所有字段在同一次写临界区里一起更新；读者要么拿到某一版完整快照，
 * 要么重试，永远拿不到"跨版本拼接"的组合。字段用 relaxed 原子访问，
 * 顺序与可见性完全由 seqlock4 的 acquire/release 栅栏保证。
 *
 * 与数据库配置表的分工：
 *   - 这把锁只保护进程内"当前生效版"的内存快照；
 *   - 落库在写临界区之外做，配置表带 version 列做乐观并发控制
 *     （UPDATE ... WHERE version=旧值，受影响行数为 0 即冲突），
 *     提交成功后再调用 cfgsnap_update 发布新快照，接口读到的就是生效版。
 */
#ifndef CFG_SNAP_H
#define CFG_SNAP_H

#include <stddef.h>
#include <stdint.h>
#include "seqlock4.h"

#define CFG_MAX_FIELDS 8   /* 需求 2~5 档，留一档余量 */

typedef struct {
    sq4_t             lock;
    int               nfields;
    _Atomic int64_t   field[CFG_MAX_FIELDS];
} cfgsnap_t;

void cfgsnap_init(cfgsnap_t *s, int nfields);

/* 原子发布一版新快照；fields 必须恰好有 nfields 个元素。返回新版本号。 */
uint64_t cfgsnap_update(cfgsnap_t *s, const int64_t *fields);

/* 读出一个同版本的完整快照；遇到正在写就内部重试直到成功。
 * 返回本次读到的版本号。out 必须能容纳 nfields 个元素。 */
uint64_t cfgsnap_snapshot(cfgsnap_t *s, int64_t *out);

/* 当前生效版本号（偶数序号 /2）。 */
uint64_t cfgsnap_version(const cfgsnap_t *s);

#endif /* CFG_SNAP_H */
