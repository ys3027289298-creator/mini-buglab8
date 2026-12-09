# mini-buglab8

并发与同步组件，缺陷在运行时暴露。

```
make run
make MODE=tsan run
```

## sema2：有界原子信号量（已按八条验收目标修复）

原 `src/sema2.c` 有三处缺陷：零计数 `wait` 先减成负数仍放行、`post`
不判上界、计数是非原子读-改-写。修复后的契约（见 `include/sema2.h`）：

- `sem2_init(s, v)`：初始可用数与硬上界都是 `v`（不变量：任意时刻 `0 <= v <= cap`）。
- `sem2_wait(s)`：非阻塞，仅在 `v>0` 时用单次原子 CAS 取走令牌，成功返回 `1`；
  计数为零返回 `0`（失败），绝不产生负数。
- `sem2_post(s)` / `sem2_post_checked(s)`：仅在 `v<cap` 时 CAS 归还；
  超过初始值的释放被拒绝（checked 版返回 `0`），重试路径的多余释放被挡在组件层。
- `sem2_value(s)` / `sem2_cap(s)`：原子读取当前可用数 / 上界。

完整的八条目标验收套件在 `verify/`（超量、并发、百万循环、25ns 时延、
十线程十分钟压测、重试/幂等推演），运行方式见 `verify/README.md`：

```
bash verify/run_fast.sh                 # 目标 1-5、8 + 重试幂等（秒级）
SEMA_STRESS_SEC=600 ./verify/build/stress10m   # 目标 6：完整十分钟
```

仓库自带的 `tests/test_sema2.c` 已改为契约自测（`make run` 会执行，
ASan/UBSan 与 TSan 下均干净；本机新内核跑 TSan 需 `setarch x86_64 -R`）。
