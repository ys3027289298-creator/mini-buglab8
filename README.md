# mini-buglab8

并发与同步组件，缺陷在运行时暴露。

```
make run
make MODE=tsan run
```

## timerfd2 周期定时器边界缺陷修复

`src/timerfd2.c` 的 `tf2_expire` 用严格比较 `now > t->next` 判到期，
`now == next`（arm 起点本身与每个间隔整点）那一拍不算到期，导致起点正好是
间隔整数倍时第一次通知永久缺席、迟到轮询少补一拍。修复改为 `now >= t->next`，
一次调用补齐所有已到期节拍，触发时刻序列恒为 `arm + k * interval`。

八条判据的独立验收（C1 整点必触发 / C2 相邻间距恒为间隔 / C3 任意起点 /
C4 单次触发 ≤ 5µs / C5 一万次零漏 / C6 间隔 1ms..1h 各档 /
C7 起点 0..k·I 各档 / C8 同时刻多定时器全触发）：

```bash
bash acceptance/run_acceptance.sh
```

脚本产出 `artifacts/acceptance/record_1..6_*.txt`（O2 / ASan+UBSan / TSan /
C4 计时 / Makefile 全量回归 / 修复前负面对照），全部符合时以
`ACCEPTANCE: PASS` 退出 0。验收程序本体在 `tests/test_timerfd2_spec.c`，
已被 Makefile 的 `tests/test_*.c` 通配纳入 `make all` / `make run`；
仓库自带冒烟 `tests/test_timerfd2.c` 也改为硬断言。
