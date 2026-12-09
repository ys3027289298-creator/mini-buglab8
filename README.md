# mini-buglab8

并发与同步组件，缺陷在运行时暴露。

```
make run
make MODE=tsan run
```

## 危险指针（hazard）

### 事故根因
旧版 `hz_set` 只返回成功/失败、不返回槽号，调用方清槽只能猜：事故中清掉了
0 号别人的槽（别人保护的对象被提前回收，内存复用后读到别人的数据 = UAF），
而自己槽里的指针一直挂着（自己保护过的对象永远回收不了）。

### 修复要点
- 发布（`hz_set`）返回属于本线程的槽号，清槽（`hz_clear`）必须拿同一个槽号，
  且校验属主；清别人的槽或重复清槽一律拒绝并计入 `foreign_clear`。
- 槽位用 C11 原子访问：发布/清槽 release，回收扫描 acquire，保证
  “任何槽里还挂着的对象绝不回收”。
- `hz_retire` 挂退休链表，积累到阈值扫描；快照里查不到的节点才回收。
- 回收记录经 `rlog` 落 sqlite 的 `recycle` 表（无 sqlite 时回退 CSV），
  轮次与累计回收数跨进程单调递增；`hz_srv` 提供查询接口。

### 验收（八条）
1. 一个对象有人用的时候不能被回收
2. 没有人用之后必须能被回收
3. 发布与清槽必须成对且对到同一个槽
4. 任何一次回收都不能提前
5. 发布 < 20ns，清槽 < 15ns
6. 四线程跑一小时不出现提前回收
7. 槽数 HZ 从 8 到 1024 每一档都满足前六条
8. 发布与清槽的配对在任何发布次数下都成立

### 入口
```
make build/asan/test_hazard && ./build/asan/test_hazard all     # ASan 正确性
make MODE=tsan run          # TSan 全组件（Makefile 在本机 WSL2 内核下自动加 setarch -R）
# 单独跑 hazard 的 TSan 二进制时，本机内核需关闭 ASLR：
setarch -R ./build/tsan/test_hazard all
make hz-matrix            # 第七条：HZ=8..1024 八档全量验收（-O2；HZ_MATRIX_SECS 可调每档压测秒数）
make hz-longrun           # 第六条：四线程一小时（HZ_STRESS_SECS 可调）
make hz_srv               # 查询服务 + 内嵌前端：./build/hz_srv artifacts/recycle.db 8080
                          #   浏览器打开 http://127.0.0.1:8080/ 看每轮回收柱状图/明细表
                          #   GET /summary  GET /rounds?limit=N  GET /health
                          #   ./build/hz_srv --cli artifacts/recycle.db 直接打印
```
前端源码在 `web/index.html`（零依赖单文件，离线可用），构建时由
`tools/webheader.py` 生成 `build/hz_web.h` 并编译进 `hz_srv`，无需额外静态文件。
时延预算只在优化构建判定（ASan/TSan 插桩会让原子操作慢 10-20 倍，
消毒构建仅报告不判定）；`hz-matrix` 与 `hz-longrun` 均为 `-O2` 裸机构建。
