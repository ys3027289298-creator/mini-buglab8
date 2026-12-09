#!/usr/bin/env bash
# workqueue 八条目标全模式验收：
#   1) 仓库内 tests/test_workqueue.c 在 O2 / O0 / asan+ubsan / tsan 下运行
#   2) Makefile 默认 MODE=asan 构建的 test_workqueue（验证仓库构建集成）
#   3) tests/wq_bench.c -O2 严格性能门限（push 35ns / steal 45ns，中位数）
#   4) wq_soak 短时浸泡（G4 冒烟；六小时用 make wq-soak WQ_SOAK_SECONDS=21600）
# 任一环节失败则退出码非零。日志落在 build/wq-verify/。
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOG="$ROOT/build/wq-verify"
BIN="$LOG/bin"
mkdir -p "$LOG" "$BIN"
CC="${CC:-gcc}"
COMMON="-D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -I$ROOT/include"
TEST="$ROOT/tests/test_workqueue.c"
SRC="$ROOT/src/workqueue.c"

fail=0
step() { echo; echo "#################### $*"; }
run_logged() { # name -- command...
    local name="$1"; shift
    local log="$LOG/$name.log"
    echo "---- $name -> $log"
    "$@" >"$log" 2>&1
    local rc=$?
    tail -n 12 "$log"
    echo "[$name] exit=$rc"
    if [ $rc -ne 0 ]; then
        echo "!!! $name FAILED (see $log)"
        fail=1
    fi
    return $rc
}

step "build/run acceptance test at -O2"
$CC $COMMON -O2 "$TEST" "$SRC" -lpthread -o "$BIN/test_O2" \
    2>"$LOG/build_O2.err" || { cat "$LOG/build_O2.err"; fail=1; }
[ -x "$BIN/test_O2" ] && run_logged test_O2 "$BIN/test_O2"

step "build/run acceptance test at -O0"
$CC $COMMON -O0 -g "$TEST" "$SRC" -lpthread -o "$BIN/test_O0" \
    2>"$LOG/build_O0.err" || { cat "$LOG/build_O0.err"; fail=1; }
[ -x "$BIN/test_O0" ] && run_logged test_O0 "$BIN/test_O0"

step "build/run acceptance test with ASan+UBSan (-O2)"
$CC $COMMON -O2 -g -fsanitize=address,undefined -fno-omit-frame-pointer \
    "$TEST" "$SRC" -lpthread -o "$BIN/test_asan" \
    2>"$LOG/build_asan.err" || { cat "$LOG/build_asan.err"; fail=1; }
[ -x "$BIN/test_asan" ] && run_logged test_asan "$BIN/test_asan"

step "build/run acceptance test with TSan (-O1)"
$CC $COMMON -O1 -g -fsanitize=thread "$TEST" "$SRC" -lpthread -o "$BIN/test_tsan" \
    2>"$LOG/build_tsan.err" || { cat "$LOG/build_tsan.err"; fail=1; }
if [ -x "$BIN/test_tsan" ]; then
    "$BIN/test_tsan" >"$LOG/test_tsan.log" 2>&1
    rc=$?
    tail -n 12 "$LOG/test_tsan.log"
    echo "[test_tsan] exit=$rc"
    if [ $rc -ne 0 ] && grep -q "unexpected memory mapping" "$LOG/test_tsan.log" 2>/dev/null; then
        # 新版 WSL/内核下 TSan 与 ASLR 的已知冲突：关 ASLR 后重跑，
        # 以重试结果作为 TSAN 正确性结论（该 FATAL 不是队列缺陷）。
        echo "---- TSan mapping issue (environmental); retrying under setarch -R"
        run_logged test_tsan_noaslr setarch "$(uname -m)" -R "$BIN/test_tsan"
    elif [ $rc -ne 0 ]; then
        echo "!!! test_tsan FAILED (see $LOG/test_tsan.log)"
        fail=1
    fi
fi

step "Makefile integration: make build/asan/test_workqueue (default MODE=asan)"
make -C "$ROOT" build/asan/test_workqueue >"$LOG/make_asan_build.log" 2>&1 || {
    tail -n 30 "$LOG/make_asan_build.log"; fail=1; }
[ -x "$ROOT/build/asan/test_workqueue" ] &&
    run_logged make_test_workqueue "$ROOT/build/asan/test_workqueue"

step "strict latency gate: wq_bench -O2"
$CC $COMMON -O2 "$ROOT/tests/wq_bench.c" "$SRC" -lpthread -o "$BIN/wq_bench" \
    2>"$LOG/build_bench.err" || { cat "$LOG/build_bench.err"; fail=1; }
[ -x "$BIN/wq_bench" ] && run_logged wq_bench "$BIN/wq_bench" 262144

step "soak smoke: 5s cap=16 4 consumers"
$CC $COMMON -O2 "$ROOT/tests/wq_soak.c" "$SRC" -lpthread -o "$BIN/wq_soak" \
    2>"$LOG/build_soak.err" || { cat "$LOG/build_soak.err"; fail=1; }
[ -x "$BIN/wq_soak" ] && run_logged soak_smoke "$BIN/wq_soak" 5 16 4 2

echo
echo "============================================================"
if [ "$fail" -eq 0 ]; then
    echo "WORKQUEUE VERIFY: ALL MODES AND GATES PASSED"
else
    echo "WORKQUEUE VERIFY: FAILURES PRESENT (see $LOG/*.log)"
fi
exit $fail
