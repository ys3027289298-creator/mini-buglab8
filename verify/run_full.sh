#!/usr/bin/env bash
# rwspin 读写自旋锁 —— 题面完整规格验收（含四线程十分钟压测）。
#
# 内容（verify/rwspin_accept.c full）：
#   - 读者数 1..64 每一档 C1/C2/C3 门禁（每档 5 轮写者计时）
#   - 读写比例 1:9..9:1 九档，每档 300ms 混合流量 + 门禁
#   - 20ns/50ns 延迟七轮标定
#   - 服务端配置路径场景（锁表 CSV 落盘、持有者 JSON 接口、100ms 批汇总）
#   - C6：四线程 50/50 混合压测 RWS_STRESS_SEC 秒（默认 600 = 十分钟），
#         写者获取 >= 100、零违规、写者全程最长等待 <= 200ms
#
# 用法：
#   bash verify/run_full.sh                 # 完整十分钟（约 11 分钟）
#   RWS_STRESS_SEC=30 bash verify/run_full.sh   # 30 秒冒烟
set -u
cd "$(dirname "$0")" || exit 2

CC="${CC:-gcc}"
mkdir -p build ../artifacts

$CC -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -I../include -O2 \
    ../src/rwspin.c rwspin_accept.c -lpthread -o build/rwspin_accept || {
    echo "BUILD FAILED: rwspin_accept"; exit 2; }

SEC="${RWS_STRESS_SEC:-600}"
echo "== rwspin full acceptance, C6 stress ${SEC}s =="
RWS_STRESS_SEC="$SEC" \
RWS_LOCKTABLE_PATH=../artifacts/rwspin_lock_table.csv \
    ./build/rwspin_accept full
rc=$?
echo "full acceptance exit=$rc"
echo "锁表落盘记录：../artifacts/rwspin_lock_table.csv"
exit $rc
