# sema2 八条目标验收套件

针对题面八条目标的独立可执行验证。所有程序只依赖修复后的 `include/sema2.h` 与
`src/sema2.c`（GCC `__atomic` + CAS，C11，无第三方依赖）。

## 契约

| 函数 | 语义 |
|---|---|
| `sem2_init(s, v)` | 初始可用数 = 硬上界 `cap = v`；不变量 `0 <= v <= cap` |
| `sem2_wait(s)` | 非阻塞 P：`v>0` 时一次原子 CAS 减一，成功返回 `1`；`v==0` 返回 `0`（失败），绝不减成负数 |
| `sem2_post(s)` | V：CAS 加一，仅当 `v<cap`；达上界的释放被拒绝（无返回值，静默无效） |
| `sem2_post_checked(s)` | 同上，返回 `1` 已归还 / `0` 被上界拒绝 |
| `sem2_value(s)` / `sem2_cap(s)` | 原子读取当前可用数 / 上界 |

关键实现选择：**不用“先 fetch_sub 再回滚”**——那种写法会在任何时刻暴露负数，
违反“计数在任何时刻都不能小于零”的硬约束；改为把“判定 `>0`”和“减一”合并进同一次
CAS，成功的 CAS 只可能把正数 x 改成 x-1，线性化点上不变量恒成立。释放侧同理。

## 运行

```bash
bash verify/run_fast.sh                 # 编译并运行 A/B/C/D/F（秒级~分钟级）
SEMA_STRESS_SEC=600 ./verify/build/stress10m   # E：目标 6 完整十分钟（脚本已先编译好）
SEMA_STRESS_SEC=5   ./verify/build/stress10m    # 5 秒冒烟
SEMA_CAP=16         ./verify/build/stress10m    # 也可换容量
```

单独编译：

```bash
gcc -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra \
    -I../include ../src/sema2.c overquota.c    -lpthread -o build/overquota
# concurrency / cycles / latency / stress10m / retry_idem 同理
```

TSan（本机新内核需关 ASLR）：

```bash
gcc -std=c11 -O1 -g -fsanitize=thread -I../include \
    ../src/sema2.c concurrency.c -lpthread -o /tmp/conc_tsan
setarch x86_64 -R /tmp/conc_tsan
```

## 目标 → 程序 → 实测结果

| 目标 | 验证程序 | 结果 |
|---|---|---|
| 1. 零计数 wait 失败、不变负 | `overquota.c` A1、`tests/test_sema2.c` | PASS：init(1) 耗尽后连 20 次 wait 全返回 0，`value` 每次精确为 0 |
| 2. post 判上界、超初始值拒绝 | `overquota.c` A2、`retry_idem.c` F1 | PASS：cap∈{1,2,3,16,1024} 满额 post 全拒；1000 次 checked + 1000 次 void 多余释放后 `value==cap` |
| 3. 两个等待同时进来只一个能进 | `concurrency.c` B3 | PASS：300 轮 barrier 竞速每轮恰 1 胜 1 败；容量 k 的 k+1 线程竞速 k=1..32 全部恰 k 胜 |
| 4. 连续 20 次超量等待后计数不为负 | `overquota.c` A1/A7 | PASS：每档 k=1..1024 耗尽后 20 次超量等待，计数恒为 0 |
| 5. wait/post 各 ≤ 25ns | `latency.c` | PASS（-O2）：wait 最优 **4.58ns**、post 最优 **4.54ns**（7 轮 2000 万次批量均值）；仓库默认 `-O0 -g` 下 wait 6.97ns / post 7.60ns，仍有 2 倍以上余量 |
| 6. 十线程十分钟可用数与实际进入数相符 | `stress10m.c` E | 见下方“十分钟压测记录” |
| 7. 初始值 1..1024 每档满足前四条 | `overquota.c` A7 + `concurrency.c` Bcap | PASS：1024 档逐档耗尽/20 超量/补回/溢出拒绝全过；并发竞速覆盖 k=1..32 |
| 8. 一百万次等待释放后回到初始值 | `cycles.c` | PASS：init=1 与 init=1024 各 1,000,000 对 wait/post，每轮后 `value==init`（1M 对约 10ms）；另加 1024×1000 轮耗尽/补回 |

辅助重压（`concurrency.c` Bhammer，16 线程 × 12 万尝试）：

- cap=1：412,776 次进入，临界区在岗超容 `0`、采样越界 `0`、属主 post 被拒 `0`，
  结束 `entered==exited==412776`、`value==1`；每线程都有进入（min 9126），无饥饿。
- cap=16：1,920,000 次全部成功，对账一致，`value==16`。
- TSan 下同一套件零 race 报告（`setarch -R`）；ASan+UBSan 下 `tests/test_sema2.c` 干净。

### 变异测试（证明套件能抓原缺陷）

把 `src/sema2.c` 换成忠实复刻原三缺陷的变异体（`v--` 无条件放行、`v++` 无上界、
普通 int 非原子）后：

- `overquota` 立即失败：`over-quota wait #0 ... got 1`、`value=-1/-2/-3...`、不变量越界；
- `retry_idem` 失败：多余 post 把计数推到 3/5/7/9…，上界被破；
- `concurrency` 失败：G3 首轮 `wins=2 (got 1,1)`、`value=-1`；cap=1 重压
  `cs_violations=1,901,522`、`final_value=15179`（应为 1）、采样越界 82 次。

即验收对题述三类故障均有杀伤力，不是“永远通过”的测试。

## 十分钟压测记录（目标 6，本机实测）

命令：`SEMA_STRESS_SEC=600 SEMA_CAP=1 ./verify/build/stress10m`
（日志：`verify/build/stress_10m.log`）。2026-12-09 在 Ryzen 9700X / WSL2
（16 线程，同机另有并行评估负载）上运行，退出码 0：

```
SUMMARY elapsed=600.1s entered=620772482 exited=620772482
        failed_wait=21757476871 throughput=1034475 entries/s
        per-thread entered min=58765175 max=67462111; sum=620772482/620772482
        final sem2_value=1 (cap=1) in_cs=0
        cs_occupancy_violations=0 count_bound_violations=0 rejected_owner_post=0
STRESS-G6: PASS (10 threads x 600 s, cap=1, 620772482 entries reconciled)
```

要点：6.2 亿次临界区进入下，cap=1 互斥零破坏（在岗数断言）、1ms 采样 10 分钟
未见计数越界、成功 wait 与成功 post 逐线程/全局完全相等、结束计数精确回到初始值 1；
各线程进入量 5.88e7–6.75e7，无饥饿。压测期间 30s 进度行始终显示
`value=0 in_cs=1`（报告瞬间唯一持锁者），与计数模型一致。

> 说明：`failed_wait`（217 亿次）是配额为空时的非阻塞重试，失败路径只做一次
> 原子读、不做 CAS，因此不会在计数缓存线上产生锁竞争。

## 幂等前提的结论（题面概念问题）

**先按幂等/去重（执行唯一性）算，计数准入是第二道防线。** 理由与可执行模型见
`retry_idem.c`：

1. 信号量的不变量只约束“同一时刻在途持有者数”（`0<=v<=cap`），对“同一逻辑执行
   被重试重放几次”一无所知。`F2` 演示：非幂等扣款在两次重放下每次都完整走对
   P/V、计数完美回到 1，余额却从 0 变成 200 —— 计数正确挡不住重复生效。
2. 数据副作用（扣款、下单、写计数表）是不可逆的损坏；计数/可用数显示漂移
   可由计数表与对象存储记录对账修复。因此当两条规则冲突时，**幂等键 + 原子认领
   （去重表或数据库唯一约束、与计数表更新同一事务）是是否允许产生副作用的最终
   权威**，必须在副作用之前判定；信号量只负责并发容量。
3. 落到题述服务端路径：进程内 `sem2` 是单机快速准入层；计数落库后，跨实例的真实
   配额权威应是计数表上的原子条件更新（`UPDATE count SET used=used+1 WHERE ...
   AND used<limit`）；限流记录写对象存储时带同一幂等键去重；重试路径只允许重发
   同一幂等请求，且“一次成功 wait 恰好对应一次 post”（属主释放、作用域收尾），
   绝不能在重试分支里再调 post —— 组件的上界拒绝是最后兜底。`F1` 证明即使重试
   路径错误地多发释放，组件层也不会让计数超过初始值。
