# mini-buglab8

并发与同步组件，缺陷在运行时暴露。

```
make run
make MODE=tsan run
```

## rwspin：写者优先读写自旋锁（已修复饿死缺陷）

`include/rwspin.h` + `src/rwspin.c` 原实现用三个普通 `int` 且读者无视写者等待
标志，持续读者流会把写者饿死（压测最长等待 30s）。修复为单 `atomic_uint`
打包状态（WACTIVE / WPEND 计数 / RCOUNT），“门口判定 + 登记”合并进一次 CAS，
写者先挂号关门、再等读者排空、最后 CAS 置独占位，保证：

1. 写者等待时新读者不能进；2. 写者持锁时新读者等待；3. 写者等待 ≤200ms；
4. 读写绝不并发；5. 读进入 ≤20ns、写进入 ≤50ns（原生 -O2 实测约 5~12ns /
   20ns 中位）；6. 四线程十分钟混合压测写者 ≥100 次；7. 读者数 1..64 逐档；
8. 读写比例 1:9..9:1 九档。

验收入口与实测见 [`verify/README.md`](verify/README.md)：

```bash
bash verify/run_fast.sh     # 原生八条 + 仓库 ASan 自测 + TSan 竞态（约 2 分钟）
bash verify/run_full.sh      # 完整规格，含四线程 600s 压测（约 11 分钟）

# 只跑仓库自带的八条自测（Makefile 默认 ASan/UBSan；原生严格时延：）
gcc -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra -Iinclude \
    tests/test_rwspin.c src/rwspin.c -lpthread -o /tmp/test_rwspin_plain
/tmp/test_rwspin_plain
```

TSan 在本机 WSL2 内核上裸跑会报 `unexpected memory mapping`（退出 66），
需 `setarch -R` 关闭 ASLR：

```bash
make MODE=tsan build/tsan/test_rwspin
setarch -R ./build/tsan/test_rwspin
```

`verify/rwspin_accept.c` 还把锁放回题面的服务端配置路径场景：配置读/发布、
锁表 CSV 落库（`RWS_LOCKTABLE_PATH`）、前端持有者 JSON 接口（2ms 轮询）、
等待统计由定时任务每 100ms 按批汇总。
