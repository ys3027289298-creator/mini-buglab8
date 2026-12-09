# mini-buglab8

并发与同步组件，缺陷在运行时暴露。

```
make run
make MODE=tsan run
```

> 本机为较新 WSL2 内核，TSan 可能在启动时报
> `FATAL: ThreadSanitizer: unexpected memory mapping`（ASLR 与 TSan 保留区
> 冲突，与代码无关）。用 `setarch "$(uname -m)" -R make MODE=tsan run`
> 关闭 ASLR 即可；`scripts/verify_workqueue.sh` 已自动处理。

## workqueue（任务队列）修复与八条目标验收

`include/workqueue.h` + `src/workqueue.c` 已重写为三态原子状态机队列：
取走即 CAS 认领（同一条目不会被两个消费者取到）、完成即移除并让长度减一、
满了显式拒绝并计数（或用 `wq_push_wait` 等待），容量可在 16..1024 配置。
任务号重复时以入队实例号 `seq`（认领令牌）为条目身份，判据见
[`docs/workqueue.md`](docs/workqueue.md) 与头文件契约注释。

```
bash scripts/verify_workqueue.sh   # O2/O0/asan/tsan 全模式 + 35/45ns 性能门限 + 浸泡冒烟
make wq-bench                      # 严格延迟基准（-O2）
make wq-soak WQ_SOAK_SECONDS=21600 WQ_SOAK_CAP=16   # 六小时连续浸泡
```

仓库内 `tests/test_workqueue.c` 即八条目标的严格断言套件（失败返回非零），
已包含 1000 任务/4 消费者恰好一次、容量 16..1024 全遍历、10 万循环与
20 万步差分模型。
