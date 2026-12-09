#!/usr/bin/env bash
# epoll3 八条验收目标本地套件运行器。
#
# 用法：
#   bash verify_epoll/run.sh
#   CC=clang bash verify_epoll/run.sh          # 指定编译器
#   EP3_NS_LIMIT=10 bash verify_epoll/run.sh   # 覆盖 15ns 时延阈值
#
# 流程：
#   0) 用基线提交 2341384 的旧 epoll3 与新实现做同一 add-only 对照；
#   1) 原生 -O2：完整八条 + 15ns 硬时延断言（严格口径）；
#   2) ThreadSanitizer：功能/线程组无数据竞争（跳过时延断言）；
#   3) AddressSanitizer + UBSan：内存与未定义行为（跳过时延断言）。
set -u
cd "$(dirname "$0")" || exit 2

CC="${CC:-gcc}"
STD="-D_POSIX_C_SOURCE=200809L -std=c11"
WARN="-Wall -Wextra -Wpedantic"
INC="-I../include"
SRC="../src/epoll3.c"
BASE_SHA="234138481ff9d6cf3f55951ab5f2153c9fdd0dc9"
mkdir -p build/baseline

fail() { echo "SUITE FAILED: $*" >&2; exit 1; }

echo "=================================================================="
echo "== 0) 基线对照（旧 epoll3 应复现 second_ready=1 的重复派发）       =="
echo "=================================================================="
if git -C .. cat-file -e "$BASE_SHA^{commit}" 2>/dev/null; then
    git -C .. show "$BASE_SHA:include/epoll3.h"  > build/baseline/epoll3.h \
        || fail "提取基线头失败"
    git -C .. show "$BASE_SHA:src/epoll3.c"      > build/baseline/epoll3.c \
        || fail "提取基线实现失败"

    # shellcheck disable=SC2086
    "$CC" $STD -O2 $WARN -Ibuild/baseline repro_legacy.c \
        build/baseline/epoll3.c -o build/repro_baseline || fail "基线对照编译失败"
    echo "---- 旧代码输出 ----"
    ./build/repro_baseline

    # shellcheck disable=SC2086
    "$CC" $STD -O2 $WARN "$INC" repro_legacy.c "$SRC" \
        -o build/repro_fixed || fail "新实现对照编译失败"
    echo "---- 修复后 add-only 输出（显式 mark 路径见 G1）----"
    ./build/repro_fixed
else
    echo "本地 git 中没有基线提交 $BASE_SHA，跳过对照（不影响验收）"
fi

echo "=================================================================="
echo "== 1) 原生 -O2 完整验收（含 15ns 单次派发硬指标）                 =="
echo "=================================================================="
# shellcheck disable=SC2086
"$CC" $STD -O2 $WARN "$INC" accept_epoll.c "$SRC" -lpthread \
    -o build/accept_epoll || fail "原生验收编译失败"
EP3_RECORD_PATH="$PWD/build/dispatch_records.jsonl" ./build/accept_epoll \
    || fail "原生验收未通过"

echo "=================================================================="
echo "== 2) ThreadSanitizer 变体（功能 + 8 线程私有表压力）             =="
echo "=================================================================="
TSAN_PREFIX=()
# 本机 WSL2 内核下 TSAN 直接运行可能报 "unexpected memory mapping"，
# 用 setarch -R 关闭 ASLR 即可（环境问题，与组件代码无关）。
if command -v setarch >/dev/null 2>&1; then
    TSAN_PREFIX=(setarch "$(uname -m)" -R)
fi
# shellcheck disable=SC2086
"$CC" $STD -O1 -g $WARN -fsanitize=thread "$INC" accept_epoll.c "$SRC" \
    -lpthread -o build/accept_epoll_tsan || fail "TSAN 编译失败"
echo "---- run accept_epoll_tsan ----"
EP3_SKIP_LATENCY=1 "${TSAN_PREFIX[@]}" ./build/accept_epoll_tsan \
    || fail "TSAN 验收未通过"

echo "=================================================================="
echo "== 3) AddressSanitizer + UndefinedBehaviorSanitizer 变体           =="
echo "=================================================================="
# shellcheck disable=SC2086
"$CC" $STD -O1 -g $WARN -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$INC" accept_epoll.c "$SRC" -lpthread -o build/accept_epoll_asan \
    || fail "ASAN 编译失败"
echo "---- run accept_epoll_asan ----"
EP3_SKIP_LATENCY=1 ./build/accept_epoll_asan || fail "ASAN 验收未通过"

echo
echo "ALL EPOLL3 ACCEPTANCE SUITES PASSED"
