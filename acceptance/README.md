# timerfd2 八条判据验收

本目录是 `timerfd2` 周期定时器边界缺陷的验收套件。入口：

```bash
bash acceptance/run_acceptance.sh
```

脚本用同一套判据程序 `tests/test_timerfd2_spec.c` 产出六份独立记录到
`artifacts/acceptance/`（该目录是运行产物，不进交付提交；脚本会自动创建）：

| 记录 | 构建 | 内容 | 本轮结果 |
|---|---|---|---|
| `record_1_gate_o2.txt` | gcc 13.3 `-O2 -std=c11 -Wall -Wextra` | C1–C8 全量 | `verdict=PASS`，20189 项检查 0 失败 |
| `record_2_gate_asan.txt` | `-O1 -g -fsanitize=address,undefined` | C1–C8 全量 | `verdict=PASS`，无 sanitizer 报告 |
| `record_3_gate_tsan.txt` | `-O1 -g -fsanitize=thread` | C1–C8 全量 | `verdict=PASS`，无 data race（WSL2 下 `setarch x86_64 -R` 重试通过） |
| `record_4_perf_o2.txt` | `-O2`，`perf` 子模式 | C4 计时门 | `verdict=PASS`，中位 21ns、批量均值 1–2ns，闸门 5000ns |
| `record_5_make_run.txt` | 仓库 Makefile 默认 `MODE=asan` | `make run` 全仓库 22 个测试 | 22/22 `exit=0`，timerfd2_spec `verdict=PASS` |
| `record_6_baseline_rejected.txt` | 同一判据 + `old_timerfd2_buggy.c` | 负面对照 | 旧实现 `exit=1`、`verdict=FAIL`，记录判定 `VERDICT: PASS`（门确实抓得到缺陷） |

六份记录全部符合预期时脚本打印 `ACCEPTANCE: PASS` 并以 0 退出；任一不符则
`ACCEPTANCE: FAIL` 并以 1 退出。

## 八道门与题面判据的对应

| 门 | 题面判据 | 验证方式 |
|---|---|---|
| C1 | 到点那一刻必须触发 | 题述原场景：I=10、arm(100) 后 `expire(100)` 必须返回 1 且 `next=110`；首次轮询迟到至 110 时必须补 2 次（100、110 两拍）且 `next=120`；起点 101 的 101/111/121 逐点断言；arm(0) 后 `expire(0)` 必须触发；未到点返回 0 且 next 不动 |
| C2 | 每次触发与上次距离等于间隔 | 11 组 `(I, start)` 各连续 128 个整点逐拍断言返回 1、`next` 精确推进一格；另有单定时器 100000 拍长序列零偏差 |
| C3 | 起点任意取值满足前两条 | 29 个起点（含 0、1、100、101、1234567 与负值）各跑 64 精确节拍 + 400 步随机单调轮询，每步与数学影子模型 `start + k·I` 比对计数和 next |
| C4 | 单次触发 ≤ 5µs | 100000 次“恰在 next 整点”的单次调用逐次 `CLOCK_MONOTONIC` 计时（报 min/median/p99/max 与 ≤5µs 占比），外加 100 万次批量聚合计时；以中位数与批量均值 ≤ 5000ns 为权威门（max 受同机并行抢占影响只报告不判定） |
| C5 | 连续一万次漏次数为零 | 10000 次重复题述边界场景（I=10、start=100，每轮 100/110/120 三拍），漏触发计数必须为 0；另跑 100000 拍单定时器序列 |
| C6 | 间隔 1ms→1h 每档满足前三条 | 23 档间隔 `{1,2,3,5,10,20,50,100,200,250,500,1000,…,3600000}`（毫秒刻度），每档 × 整点起点 `I` 与偏移起点 `I+1`，各 24 精确节拍 + 200 步影子差分 + 迟到 10 拍补齐 11 次断言，另加 `7I` 起点 |
| C7 | 起点 0 到 k·I 每一档满足前两条 | I=1 时 k=0..2000、I=10 时 k=0..1000、I=1000 时 k=0..100，每个 `start=k·I` 先在起点整点评第一拍，再连走 5 拍 |
| C8 | 同一时刻到点的多个定时器全部触发 | 256 个同 I=100、同 start=500 的独立定时器 × 20 个共同整点，每只每轮返回 1 且 next 正确，总触发数 = 256×20；另加 64+64 个错开 1 刻度的混合批次与交叉时刻不误触发检查 |

判据程序末尾输出 `checks=… failures=…` 与最后一行 `verdict=PASS` /
`verdict=FAIL`，并以退出码反映总判定；支持 `perf` 子命令只跑 C4。

## 负面对照

`old_timerfd2_buggy.c` 是修复前实现的逐字副本（仅加了说明注释）。同一套
判据编译运行它时：C1 立即报 `expire(100) ret=0 next=100 (want ret=1 next=110)`；
C5 一万轮累计 30000 次漏拍、100000 拍序列 100001 项不符；C7/C8 全族边界
失败，最终 `verdict=FAIL`、退出码 1。这证明八道门对原缺陷敏感，不是
“无论实现对错都通过”的橡皮图章。

## 手工复现

```bash
# 逻辑全量（最快）
gcc -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -O2 -Iinclude \
    tests/test_timerfd2_spec.c src/timerfd2.c -o /tmp/tf2_spec && /tmp/tf2_spec

# 仅 C4 计时门
/tmp/tf2_spec perf

# 负面对照
gcc -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -O2 -Iinclude \
    tests/test_timerfd2_spec.c acceptance/old_timerfd2_buggy.c -o /tmp/tf2_buggy
/tmp/tf2_buggy ; echo "buggy exit=$? (期望非 0)"

# 仓库自带回归
make run
```
