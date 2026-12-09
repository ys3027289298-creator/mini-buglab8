# epoll3 一次性就绪派发验收套件

对应任务：描述符就绪被重复派发（同一描述符一次就绪被取走后，再次 `ep3_ready`
仍返回同一条；压测中一个只就绪过一次的描述符一秒被派发几万次；三个描述符
被反复派发；就绪计数与实际就绪次数不符）。

被测组件：`../include/epoll3.h`、`../src/epoll3.c`（仓库 `epoll3` 组件）。

## 运行

```bash
bash verify_epoll/run.sh
# 可选：CC=clang；EP3_NS_LIMIT=10 收紧时延阈值；
#       EP3_SKIP_LATENCY=1 只跑功能（sanitizer 变体由脚本自动设置）
```

`run.sh` 依次执行：

1. **基线对照**：从 git 基线提交 `2341384` 取出旧版 `epoll3.h/.c`，用
   `repro_legacy.c` 做同一 add-only 场景对照。旧代码输出
   `first_ready=1 second_ready=1`（缺陷复现）；新代码注册不再自带就绪，
   add-only 两次取均为 0，显式 `ep3_mark()` 的完整路径在 G1 验证。
2. **原生 `-O2` 完整验收** `accept_epoll.c`：八条硬目标 + 15ns 时延断言，
   并把派发记录写成 `build/dispatch_records.jsonl`。
3. **ThreadSanitizer** 变体（`EP3_SKIP_LATENCY=1`，WSL2 下自动 `setarch -R`）。
4. **AddressSanitizer + UBSan** 变体（`EP3_SKIP_LATENCY=1`）。

仓库自带的 `make run`（默认 ASan+UBSan，`make MODE=tsan run` 为 TSan）会运行
改写后的 `../tests/test_epoll3.c`，它包含同样的全档扫描与功能断言，是快速回归。

## 八条要求与验证组对照

| 任务要求 | 套件分组 | 修复后实测（本机 Ryzen 7 9700X / gcc 13.3 -O2） |
|---|---|---|
| 1. 就绪一次只派发一次 | G1 | 单次 `ep3_mark` 后批次/逐取都恰好 1 条 |
| 2. 派发后同一描述符不再出现，直到下次就绪 | G2 | 派发后 10 万次变容量取全空；5000 个 mark/派发来回精确 |
| 3. 注册数 ≤ 容量时全部能派发 | G3/G6 + 边界组 | cap=8 满额 8 条全派发；超容量/重复 fd 拒绝 |
| 4. 单次派发 ≤ 15ns | G4 | 最保守口径 `ep3_ready(cap=1)` cap=8 最优 **3.75ns**；cap=6536 单调用 **1.33ns**；批量摊薄 **1.01ns/条**；mark+派发来回 **2.51ns**（阈值 15ns，4 倍以上余量） |
| 5. 连续取一万次同一描述符最多出现一次 | G5 | 10000 次中恰好 1 次；放大到 1,000,000 次空转仍只 1 次（729 Mfetch/s） |
| 6. 容量 8→6536 每一档满足前四条 | G6 | 6529 档全扫，累计注册/派发各 **21,362,888**，无重复、无遗漏、每档计数归零 |
| 7. 多个描述符同时就绪全部派发一次 | G7 | {3,5,9} 分块取 + k=16/256/1024/6536 同时就绪，集合核验各一次 |
| 8. 派发完就绪计数回到零 | G8 + 所有组 | 交错分块计数序列 5→3→1→0；每个场景结束 `ep3_ready_count()==0` |

另有 STORM 组（单 fd 300k 循环 2.8ns/循环、362 M 派发/s；cap=6536 × 100 轮
653,600 条精确）与 THREAD 组（8 线程各自私有表 × 5000 轮 × 16 描述符 =
640,000 次派发，无共享可变状态，TSan 干净）。

时延测量方法：`clock_gettime(CLOCK_MONOTONIC)` 批量计时 N 次除以 N，9 轮
取最优（排除调度噪声后的组件纯成本）；阈值可用 `EP3_NS_LIMIT` 覆盖。
Sanitizer 构建只验证功能与竞争，自动跳过时延断言。

## 修复设计

旧实现两个叠加缺陷（`src/epoll3.c` 基线）：

```c
e->e[e->n].ready = 1;          /* add：注册即就绪 */
... if (e->e[i].ready) fds[c++] = ...;   /* ready：扫描 sticky 锁存，从不清零 */
```

新实现：

- **注册表（槽位表 `tab[cap]` + fd→slot 开址哈希）**：`ep3_add` 只登记
  `{fd, events, ready=0}`，容量 `ep3_init_cap(e, cap)` 在 8..6536 逐档
  运行时指定；`ep3_init` 以编译期 `EP3`（默认 8）构造，保留旧三函数签名。
- **就绪 FIFO（环形队列 `q[cap]` + `qlen` 即就绪计数）**：事件循环从
  `epoll_wait` 得到就绪 fd 后调 `ep3_mark`（按 fd 哈希查槽）或
  `ep3_mark_slot`（持有槽位号的 O(1) 快路径）入队；同一槽位已有未消费
  就绪时合并，保证一个就绪周期在队列中至多一条。
- **一次性派发**：`ep3_ready` 每弹出一个槽位就立即 `ready=0` 并写出 fd；
  输出缓冲小于待派发数时剩余留队、下次继续，已写出的绝不重复。派发热路径
  只有出队/清锁存/写输出三条操作，不遍历全表、无系统调用。
- **状态接口**：`ep3_snapshot` / `ep3_state` / `ep3_ready_count` 提供
  每个描述符 `idle|ready` 状态与就绪计数，供前端 API 读取发布快照。

线程模型：单事件循环线程使用（网络路径的典型 reactor），组件自身不加锁；
跨线程的状态展示走快照/数据库事件表，不直接并发访问热表。

## 与目标系统的映射

- **事件循环落在服务端网络路径**：`ep3_mark` 对应 `epoll_wait` 结果入账，
  `ep3_ready` 是循环每轮的派发出口；≤15ns/次的常数成本保证不拖慢网络路径。
- **注册表落数据库的事件表**：`ep3_t.tab` 的每行 `ep3ent_t{fd,events,ready}`
  即事件表的内存热镜像；`ep3_add`/`ep3_destroy` 对应登记/注销，容量档位
  对应表容量与分片规模（8 到 6536）。
- **前端按接口显示每个描述符的状态**：`ep3_snapshot()` 输出
  `[{fd,state,events}]`（套件 MAP 组打印了对应的 JSON 响应样例），
  `ep3_ready_count()` 是接口轮询的就绪计数；派发后状态从 `ready` 回 `idle`。
- **派发记录进对象存储**：套件 MAP 组的 recorder 对每条派发追加
  `{seq,fd,batch,ts_ns}` 记录（序号连续、只追加、不覆盖），并在设置
  `EP3_RECORD_PATH` 时写出 JSONL（`build/dispatch_records.jsonl`），
  即对象存储 append-only 派发日志的本地等价物。
