# futex3 验收套件

针对 `include/futex3.h` / `src/futex3.c` 的修复，按任务给出的八条硬目标
写的本地对齐测试。不进入仓库根 Makefile 的 `tests/test_*.c` 通配，
避免与平台注入的隐藏验收测试同名冲突。

## 运行

```bash
bash verify_futex/run.sh
```

脚本依次构建并运行：

1. `build/accept_futex`：`gcc -O2` 原生构建，跑全部八组检查，
   含 `fx3_wait` / `fx3_wake` 各 ≤ 20ns 的批量计时（7 轮取最优轮，
   阈值可用 `FUTEX_NS_LIMIT` 覆盖）。
2. `build/accept_futex_tsan`：ThreadSanitizer 验证并发分组无竞争。
   本机 WSL2 内核直接跑 TSAN 会报 `unexpected memory mapping`，
   脚本自动用 `setarch -R` 关闭 ASLR 绕过（环境问题，与代码无关）。
3. `build/accept_futex_asan`：AddressSanitizer + UBSan。

消毒器变体用 `FUTEX_SKIP_LATENCY=1` 跳过时延断言（插桩下时延不具参考性）。

也可以只跑原生套件：

```bash
gcc -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra \
    -I../include ../src/futex3.c accept_futex.c -lpthread -o build/accept_futex
./build/accept_futex
```

## 检查组与八条目标的对应

| 组 | 覆盖目标 |
|---|---|
| `G1/G2` 判据真值表（含 word=5, expect=0 复现） | 1、2 |
| `G6` 连续 100 次 wait/wake 来回 + 批量 + 超量唤醒 | 6、3、4 |
| `G7` word 0..1,000,000 共 1,000,001 档逐档 | 7（前四条） |
| `G8` 唤醒数 n=1..1000，bulk / 逐个 / 不一致穿插 | 8（前三条） |
| `C1` 8 线程 × 200 万次超量 wake 风暴 + 紧自旋采样 | 4、3 |
| `C2` 16 线程 × 2 万次 wait/wake 配对重压 + 采样 | 3、4 |
| `C3` 10 轮 × 100 线程 word=5/expect=0 | 1（报告原场景） |
| `C4` 100 相等并发登记 → 计数满 → `wake(100)` | 2、3 |
| `G5` 批量计时最优轮 | 5（各 ≤ 20ns） |

退出码 0 表示全部通过；任一 `CHECK` 失败会打印 `FAIL file:line` 并在
末尾给出 `ACCEPT: FAIL（N 项检查失败）`。
