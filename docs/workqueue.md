# workqueue 修复说明与验收判据

对应任务：mini-buglab8 `workqueue`（三个环节都松了的任务队列）。
代码：`include/workqueue.h`、`src/workqueue.c`；验收：`tests/test_workqueue.c`、
`tests/wq_bench.c`、`tests/wq_soak.c`、`scripts/verify_workqueue.sh`。

## 1. 三个缺陷与修复

| 环节 | 旧实现的问题 | 修复 |
|---|---|---|
| 取任务 `wq_steal` | 直接读 `e[n-1].id` 就交出任务号，不标记已取走；两个消费者先后拿到同一个任务（1000 个里重复执行四十几个） | 槽位状态机 + 原子 CAS 认领：只接受 `WQ_PENDING`，CAS 成 `WQ_CLAIMED` 成功者才拿到任务号。`PENDING→CLAIMED` 全局只有一次成功，这是同一任务条目的唯一线性化点 |
| 任务做完 `wq_done` | 只把 `state=2`，条目仍留在数组里，长度 `n` 只涨不落；六小时后全是已完成条目，入队失败 | 完成即 `CLAIMED→FREE` 的原子迁移，CAS 成功才把长度 `n` 减一，槽位立即回收复用。重复完成 CAS 不会第二次成功，长度不会多减 |
| 队列满 `wq_push` | 行为约定缺失（题述生产实现直接覆盖最旧未取任务，丢失不可观测；仓库旧码虽返回 0 但没有计数与契约） | 满了**显式拒绝**：`wq_push` 返回 0 并累加 `wq_rejected()`，绝不覆盖任何 `PENDING/CLAIMED` 槽；另提供 `wq_push_wait` 阻塞等待空位。拒绝的是新任务，旧任务一条不丢，拒绝次数可观测 |

## 2. 状态机与计数口径

```
FREE ──push CAS(FREE→RESERVED)──> RESERVED ──release store──> PENDING
 ^                                                                  │
 │                                                                  │ steal CAS(PENDING→CLAIMED)
 │                                                                  v
 └──────────── done CAS(CLAIMED→FREE)，n−1 ────────────────── CLAIMED
```

- `RESERVED` 是 push 占槽后、发布前的短暂独占态：写 `id/seq` 是普通写，
  随后对 `state` 的 RELEASE 发布保证消费者 ACQUIRE 看到 `PENDING` 时一定读到载荷。
- 长度 `wq_len()`（兼容旧字段 `q->n`）= 处于 `RESERVED/PENDING/CLAIMED` 的槽位数，
  即“已入队但尚未完成”的条目数（含正在执行的）。`n` 用原子 RMW 维护，
  每个占槽 +1、每次真实完成 −1，结构上 `0 ≤ n ≤ cap`。
- `wq_occupied_scan()` 逐槽原子扫描 `state != FREE` 的数量，作为白盒核对，
  静止时与 `wq_len()` 严格相等（测试里逐步核对）。
- **重复执行台账与队列长度是两个独立指标**：测试用 `seen[id]` 台账统计每个
  任务号被执行次数（G1/G6），用 `wq_len/scan/差分模型` 核算长度（G2/G8），
  两者分开断言。

## 3. 任务号重复时以哪一份为准（身份判据）

旧前提“按任务号判重复”在编号可重复时失效：同一订单号重试两次，会有两个
同号入队；按号无法区分“同一条目被重取”和“同一业务任务的两次重试”。

本队列的判据（同时写在 `include/workqueue.h` 顶部契约里）：

1. **队列条目的唯一身份是入队实例号 `seq`**：每次成功通过满检查的入队都
   原子分配一个全局单调递增的新 `seq`（从 1 开始），与任务号 `id` 是否重复
   无关。`id` 只是上层业务载荷。
2. **认领凭据是令牌 `token = seq`**：`wq_steal_token` 把令牌交给消费者，
   `wq_done_token(q, token)` 精确关闭那一个条目。同一 `id` 重试两次 =
   两个不同 `seq` 的条目，各自被认领一次、执行一次、完成移除一次——这是
   两次合法执行，不是重复取走。
3. **旧接口 `wq_done(q, id)` 的确定规则是 FIFO**：在所有 `CLAIMED` 且同号的
   条目中关闭 `seq` 最小（最早入队）的那一个；没有同号在执行条目时返回 0，
   长度不变。需要精确对账的调用方必须使用 token 接口。
4. **硬不变量**：一个条目完成（`CLAIMED→FREE`）后，它的 `seq` 永不复现；
   槽位可被新入队复用，但新条目携带新 `seq`。旧令牌再调 `wq_done_token`
   只返回 0，不会误关新条目。已执行条目不可能重新变成 `PENDING` 被取第二次；
   能再次出现的同号任务只能是一次新的入队实例。

## 4. 容量取舍（“开大省拒绝、开小省内存”）

- 容量在 `wq_init_cap(q, cap)` 时给定，钳制在 **[16, 1024]**；`wq_init(q)`
  保持历史行为：容量 `WQ=16`，使用结构体内联数组（零分配、无需 destroy）。
- `cap > 16` 时按 `cap * sizeof(wqent_t)` 分配（每槽 16 字节，1024 约 16 KiB），
  `wq_destroy` 释放。容量大 → 满拒绝少、并发余量足；容量小 → 内存省、
  但更早拒绝/等待。两头不可兼得，容量是部署时按“任务突发 × 单任务执行时长”
  选择的显式参数；队列本身不对容量做隐式覆盖。
- 验收对 **16..1024 的每一个整数容量**都跑了：填满、溢出拒绝+原槽原样校验、
  四线程并发认领台账（每个 id 恰好一次）、token/by-id 两轮排空与计数核对。

## 5. 八条目标如何验证

运行：

```bash
make run                                   # 默认 asan+ubsan 构建并跑全部组件测试
make MODE=tsan run                         # ThreadSanitizer
bash scripts/verify_workqueue.sh            # workqueue 专项：O2/O0/asan/tsan + 性能门限 + 浸泡冒烟
make wq-bench                              # 严格延迟基准（-O2）
make wq-soak WQ_SOAK_SECONDS=21600 WQ_SOAK_CAP=16 WQ_SOAK_CONS=4   # 字面六小时浸泡
```

| 目标 | 验证位置 |
|---|---|
| 1. 同一任务号任一时刻只被一个消费者取走 | `test_capacity_sweep`（1009 个容量 × 4 线程）、`run_exact_once` |
| 2. 执行完长度减一 | `test_lifecycle_and_100k` 逐次 done 断言 `len` 与 scan |
| 3. 满时拒绝/等待、不覆盖未取走任务 | 逐容量溢出返回 0、`rejected==1`、白盒逐槽 `PENDING/id` 不变；`wq_push_wait` 背压路径 |
| 4. 连续跑六小时长度不超容量 | 并发场景采样器 `max_len<=cap`；`wq_soak` 可跑 21600s 并周期心跳 |
| 5. 入队 ≤35ns、出队 ≤45ns | `tests/wq_bench.c`：7 次池化测量取中位数，cap=16/64/256/1024 全部门限判定 |
| 6. 1000 任务 / 4 消费者每个且仅一次 | `run_exact_once(16,1000,4)` 与 `(1024,1000,4)`，`seen[1000]` 台账 |
| 7. 容量 16→1024 都满足前四条 | `test_capacity_sweep` 遍历全部 1009 个容量 |
| 8. 十万次入队出队后计数与实际条数相符 | 100k 完整循环每轮核对 `len==scan==0`；20 万步随机差分模型逐步核对 |

测试程序任一断言失败返回非零。性能数字以 `-O2` 无消毒构建的池化中位数为准
（asan/tsan 下纳秒数无性能含义，仓库测试在消毒构建里只做 250ns 宽松防回归）。

## 6. 实现层面的性能要点

- 快路径无锁、无系统调用：push 热路径只有 3 条原子 RMW/读写
  （读 `n` 满判、`next_seq` 取实例号兼轮转起点、槽位 CAS、`n` 记账、
  state release 发布）；steal 只有游标 RMW + 槽位 CAS。
- 扫描带轮转起点，单生产者顺序入队恰好顺序落槽、顺序取出（O(1) 命中），
  多生产者把起点分散到不同槽位。
- 拒绝计数只在拒绝路径更新，成功热路径没有额外的全局计数器锁指令。
- 阻塞等待只用一把 mutex+cond，且仅 `wq_push_wait` 与 done 唤醒路径触碰；
  非阻塞 `wq_push/wq_steal` 完全不经过它。

本机（AMD Ryzen 7 9700X / WSL2，gcc 13.3，-O2）实测见
`build/wq-verify/wq_bench.log`（验收脚本生成）；参考量级：push 约 14–18ns、
steal 约 9–13ns（池化中位数，机器高负载下会有抬升，门限仍有余量）。
