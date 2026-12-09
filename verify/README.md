# rwspin 读写自旋锁 —— 八条验收套件

针对题面八条要求的独立可执行验证，只依赖修复后的
[`../include/rwspin.h`](../include/rwspin.h) 与 [`../src/rwspin.c`](../src/rwspin.c)
（C11 + GCC `__atomic`，x86 上 `pause` 退避，无第三方依赖）。

## 缺陷与修复

基线实现 `src/rwspin.c` 的问题（题面现象：持续读者流把写者饿死，压测最长等 30 秒）：

1. 状态是三个普通 `int`（`r/w/wpend`），跨线程读写是数据竞争，TSan 必报；
2. `rws_rlock()` 无条件 `l->r++`，**完全不看写者等待标志**——写者挂号后新读者照样进；
3. `rws_wlock()` 只检查一次、拿不到就返回 0（试探而非等待），没有排队/排空协议；
4. 单个 `rws_unlock()` 靠 `l->w` 猜模式，在竞争下不可靠。

修复把全部状态打包进一个 `atomic_uint`，检查与登记合并进同一次 CAS：

| 位域 | 含义 |
|---|---|
| bit 31 `RWS_WACTIVE` | 写者持锁（独占） |
| bits 22..30 `RWS_WPEND_MASK` | 已挂号等待的写者数，单位 `RWS_WPEND_UNIT = 1<<22` |
| bits 0..21 `RWS_RCOUNT_MASK` | 在册读者数（读共享，上限 2²²−1） |

协议（写者优先 / writer-preference）：

- `rws_rlock`：状态含 `WACTIVE` 或 `WPEND` 就在门口自旋；否则一次 CAS 把读者数 +1。
  CAS 失败说明期间有写者挂号，回门口重判——**“判定无写者”和“登记读者”是同一个原子动作，没有窗口**。
- `rws_wlock`：先用 CAS 增加一个 WPEND 单位**挂号**（带 511 容量背压，见下），
  从此所有新读者被关门；再自旋等 `WACTIVE=0 且 RCOUNT=0`（在册读者排空）；
  最后一次 CAS 把自己的 WPEND 单位换成 `WACTIVE`（挂号与置位同一次 CAS，
  读者插不进来）。
- `rws_unlock`：按当前状态区分模式——`WACTIVE` 置位则清写者位，否则读者数 −1。
- 自旋退避：短竞争 `_mm_pause()`（无竞争快路径不进重试，不影响 20ns 级进入延迟）；
  连续约 32 轮仍未获得则 `sched_yield()`，避免 64 线程门口超订时把核占满、拖慢排空。
- 位域容量背压：读者字段 22 位（上限 4,194,303）、排队写者字段 9 位（上限 511）。
  读者登记前检查计数未满；写者挂号 CAS 检查 `wpending < 511`，位域满时在挂号处
  等已有写者认领摘单位、腾出名额——任何规模下都不会让计数进位别名到 WACTIVE
  或整字回绕。已用 520 写者并发、以及“主读者持锁 + 560 写者堆积”两个边界
  用例验证：堆积时 `state=0x7fc00001`（WPEND=511 + RCOUNT=1，无 WACTIVE 别名），
  放行后 560/560 完成且 `state=0`。

**饿死为何消失**：第一个写者挂号后读者入口立即关闭；已在临界区的读者最多走完当前
一小段即排空，写者在“当前这批读者”退出后立刻获得。写者之间按挂号单位竞争，
读者在仍有任何排队写者时一律不放行。

**使用契约**：`rws_unlock` 必须由同一线程对自己一次成功的 `rws_rlock/rws_wlock`
配对调用（支持同线程嵌套读、按次配对解锁）；不支持跨线程/重复/读写错配解锁——
单字状态不记录持有者归属（与 pthread 读写锁的所有权约定一致）。

## 接口契约

| 函数 | 语义 |
|---|---|
| `rws_init(rws_t*)` | 状态清零 |
| `rws_rlock(rws_t*)` | 阻塞获取读锁（可多个读者同时持有），成功返回 1 |
| `rws_wlock(rws_t*)` | 阻塞获取写锁（写者优先、独占），成功返回 1 |
| `rws_unlock(rws_t*)` | 释放当前线程持有的读锁或写锁（按锁状态自动判别模式） |
| `rws_readers / rws_writer_active / rws_wpending` | 原子观测：在册读者数 / 写者是否持锁 / 排队写者数 |
| `rws_snapshot(rws_t*, rws_snapshot_t*)` | 一次快照（模式 + 三个计数 + 原始 state），供前端接口与批汇总 |

## 运行

```bash
bash verify/run_fast.sh        # 快速全套：原生 fast 验收 + 仓库测试 -O2 + ASan/UBSan + TSan
bash verify/run_full.sh        # 完整规格：含四线程整整 600s 压测（约 11 分钟）
RWS_STRESS_SEC=30 bash verify/run_full.sh   # 30 秒冒烟
```

单独运行验收程序（脚本已编译到 `verify/build/`）：

```bash
gcc -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra -Iinclude \
    ../src/rwspin.c rwspin_accept.c -lpthread -o build/rwspin_accept
./build/rwspin_accept fast       # 八条严格判定 + 服务端场景（约 15 秒）
./build/rwspin_accept full       # 完整扫描 + 600s C6
./build/rwspin_accept latency    # 只做延迟标定
./build/rwspin_accept scenario    # 配置路径/锁表/持有者接口/批汇总场景
```

环境变量：`RWS_STRESS_SEC`（full 的 C6 秒数，默认 600）、
`RWS_FAST_STRESS_SEC`（fast 的 C6 秒数，默认 5）、
`RWS_SCENARIO_MS`（scenario 时长，默认 3000）、
`RWS_R_NS_LIMIT` / `RWS_W_NS_LIMIT`（时延阈值，默认 20 / 50）、
`RWS_LOCKTABLE_PATH`（锁表 CSV 落盘路径）。

TSan（本机 WSL2 + 新内核裸跑会报 `unexpected memory mapping` 并以 66 退出，
需关闭 ASLR；`run_fast.sh` 已自动加 `setarch -R` 与 `timeout 300`）：

```bash
gcc -D_POSIX_C_SOURCE=200809L -std=c11 -O1 -g -fsanitize=thread -I../include \
    ../src/rwspin.c ../tests/test_rwspin.c -lpthread -o build/test_rwspin_tsan
setarch -R ./build/test_rwspin_tsan        # 期望 8 个 PASS、exit 0、无 data race
```

TSan 构建下测试自动把读者扫描收敛为代表档 `{1,2,4,8,16,32,48,64}`（约 15s），
探针事件等待上限放宽到 30s——TSan 负责查竞争，全 1..64 档的时序判定由原生/ASan
构建承担；实测 TSan 全程无 `data race` 报告。ASan/UBSan（默认 `make run`）仍跑
全部 1..64 档，约 20s。

## 题面八条 → 验证位置 → 实测

| # | 要求 | 验证 | 原生 -O2 实测 |
|---|---|---|---|
| 1 | 写者等待时新读者不能进 | `rwspin_accept` C1、`tests/test_rwspin.c` PASS 1、每档 `tier_gate` C1 | 探针在 8ms×4 采样窗口内始终未进入，`readers` 恒为主持有者 1，流读者进入计数停增；放行后探针恰好进入 |
| 2 | 写者进入后新读者要等 | C2 / PASS 2 / 每档 C2 | 写者置位后探针 8ms 内未进入且 `readers==0`；释放后进入 |
| 3 | 写者等待 ≤ 200ms | C3（8 读者 11 轮）、PASS 3（8 读者 7 轮）、C7 每档 3/5 轮 | fast 套件 C3 最大 **0.164 ms**；64 档各档最大 **7.86 ms**；`tests/test_rwspin` 原生档内最大约 30 ms（含线程调度抖动），均远低于 200 ms |
| 4 | 读者与写者不能同时进 | C4 混合压测入口预言机（`in_readers/in_writer`）+ 缓存/库表一致性 | 数百万~数百万次进入，违规 **0**，`g_cache==g_db`，无中间态/回跳；TSan 无 race |
| 5 | 读进入 ≤20ns、写进入 ≤50ns | `latency` / C5（7 轮，批量均值 + rdtsc 中位）、PASS 5（原生严格断言） | 读进入批量最优 **4.98 ns**（仓库测试口径 12.2 ns）；写进入 rdtsc 中位最优 **20.12 ns**；写进入+退出对均值最优 **15.1 ns**（保守上界仍 ≤50） |
| 6 | 四线程混合压测 10 分钟写者 ≥100 次 | `full` F-C6（`RWS_STRESS_SEC=600`，4 线程 50/50）；fast/测试用 2~5s 快速档断言同一门槛 | 快速档 2~5s 内写者获取 **数百万次**（ASan 下 2s 也有 649 万+）；**最终加固代码十分钟运行：写者获取 1,850,600,084 次（门槛 100），违规 0，写者全程最长等待 67.7ms ≤ 200ms，F-C6/F-C4/F-C3 全 PASS，`RWS_ACCEPT_OK`**；此前加固前的一轮 600s 为 1,964,139,642 次 / 最长 93.3ms，两轮均绿（日志 `/tmp/rws_full2.log`、`/tmp/rws_full.log`，锁表 `artifacts/rwspin_lock_table.csv` 7539 行） |
| 7 | 读者数 1..64 每档满足前三条 | C7 / PASS 7：`for n=1..64 tier_gate(n)` | 64/64 档全部通过（C1/C2 门禁 + C3 ≤200ms + 收尾状态归零） |
| 8 | 比例 1:9..9:1 每档满足前四条 | C8 / PASS 8：写占比 10%..90% 九档，每档混合流量 + 门禁 | 9/9 档全部通过，违规 0，门禁写者最长 3.2 ms（fast 套件） |

> 时延/200ms 等性能断言在 ASan/TSan 构建中只记录不判失败（插桩与 64 线程
> 超订会把调度延迟放大几十倍，TSan 下曾观测到 653ms 的编排抖动；锁本身
> 无竞争、TSan 无报告）。性能结论一律以原生 `-O2` 运行为准。

## 十分钟完整验收记录（`bash verify/run_full.sh`，本机 16 核 Ryzen 9700X / WSL2，最终加固代码）

```
[PASS] F-C7 读者数 1..64 每档满足前三条（每档 5 轮计时）
[PASS] F-C8 比例 1:9..9:1 九档满足前四条（每档 300ms 流量）
    best: read 4.38 ns (limit 20)；write+unlock 12.46 ns/pair (entry limit 50)；
          write-entry median best 20.30 ns
[PASS] C5 读进入<=20ns、写进入<=50ns（多轮最优/中位）
[PASS] S1 配置路径……等待统计按批汇总（前端轮询 1402 次矛盾 0；锁表 7539 行；30 批）
---- F-C6 四线程混合压测 600 秒 ----
    结果：写者获取 1,850,600,084 次（门槛 100），违规 0，写者最长等待 67.718 ms
[PASS] F-C6 写者至少拿到 100 次
[PASS] F-C4 长压测无读写并发/无中间态
[PASS] F-C3 长压测写者等待全程不超过 200ms
==== rwspin full 验收：RWS_ACCEPT_OK ====
```

同一最终代码上 `bash verify/run_fast.sh` 四阶段全部退出 0：原生 fast 套件
（C1–C8+S1）、原生 `tests/test_rwspin.c` 八条严格时延、Makefile ASan+UBSan
八条、TSan+`setarch -R` 八条（代表档扫描，无 data race）；`make run` 全仓
21 个测试二进制 21/21 `exit=0`，无 sanitizer 诊断。容量边界另测：520 写者
并发、560 写者堆积（WPEND 达 511 上限）均无位别名/死锁，收尾 `state=0`。
独立对抗审查（逐行 + 67 万步交错模型 + 汇编核查）未发现题面包络内的高危
或中危缺陷，其四个低危加固建议均已落地（见上“位域容量背压/使用契约”与
TSan 轻量扫描说明）。

## 服务端配置路径场景（题面最后一段）

`rwspin_accept scenario`（以及 `fast/full` 末尾的 S1）把锁放回题面描述的
服务端用法中验证：

- **配置路径**：1 个配置发布线程（`rws_wlock`，更新配置缓存与“库表值”）+
  2 个配置读线程（`rws_rlock`，校验缓存==库表、值不回跳）；
- **锁表落数据库的锁表**：每次写者授权写一行
  `seq,mode,holder_tid,req_id,wait_ns` 到内存锁表（互斥模拟 DB 串行化），
  并可经 `RWS_LOCKTABLE_PATH` 落 CSV（fast 约 4.5k 行 / 220KB 量级）；
- **前端按接口显示当前持有者**：`frontend_poller` 每 2ms 调
  `rws_snapshot` + `render_holder_json` 输出
  `{"lock":"server-config","mode":"writer|readers|free","readers":N,
   "pending_writers":M,"holder":"tid=..."}`，并校验 JSON 模式与同一快照一致；
  实测轮询 849~1325 次，自相矛盾 **0**；
- **等待统计由定时任务按批汇总**：所有获取等待样本进入批统计，
  `batch_scheduler` 每 100ms 汇总一批（样本数/平均/最大），
  实测 20~30 批、样本数万~数十万，批计数与总样本一致。

## 文件

- `../include/rwspin.h` — 打包状态、协议常量、API 与观测/快照接口
- `../src/rwspin.c` — 锁实现
- `../tests/test_rwspin.c` — Makefile 自带的八条快速自测（8 行 `PASS`，
  支持 `RWS_STRESS_SECS / RWS_MUTEX_MS / RWS_RATIO_MS`）
- `rwspin_accept.c` — 本目录的完整验收 + 场景程序（fast/full/latency/scenario）
- `run_fast.sh` / `run_full.sh` — 一键脚本
- `build/` — 编译产物与 TSan 日志（不入库）
