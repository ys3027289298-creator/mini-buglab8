# mini-buglab8

并发与同步组件，缺陷在运行时暴露。

```
make run
make MODE=tsan run
```

## epoll3 描述符就绪派发

`epoll3`（`include/epoll3.h` / `src/epoll3.c`）修复了“一次就绪被反复派发”
的缺陷：注册不再自带就绪，`ep3_mark` 注入一次就绪，`ep3_ready` 出队即消费；
容量可在 8..6536 逐档构造，单次派发时延 ≤ 15ns。

八条验收目标（含 6529 档容量扫描、一万次取同一描述符至多一次、多描述符
同时就绪各一次、计数归零）的独立套件：

```
bash verify_epoll/run.sh          # 原生 -O2 严格时延 + TSAN + ASAN/UBSAN + 基线对照
```

详见 `verify_epoll/README.md`。仓库内回归测试：`tests/test_epoll3.c`
（已由 `make run` 构建并运行）。
