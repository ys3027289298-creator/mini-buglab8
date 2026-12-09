#!/usr/bin/env bash
#
# run_acceptance.sh —— timerfd2 周期定时器八条判据验收。
#
# 产出相互独立的实测记录到 artifacts/acceptance/：
#   record_1_gate_o2.txt        C1..C8 全量套件（-O2 原生，权威逻辑结果）
#   record_2_gate_asan.txt      C1..C8 全量套件（-O1 -g + ASan+UBSan）
#   record_3_gate_tsan.txt      C1..C8 全量套件（-O1 -g + TSan，无数据竞争）
#   record_4_perf_o2.txt        C4 单次触发 <= 5us（-O2，中位数/批量均值门）
#   record_5_make_run.txt       仓库 Makefile 回归：make run（默认 ASan 模式）
#   record_6_baseline_rejected.txt 负面对照：修复前实现必须被同一套门判负
#
# 八條目标（全部同时成立才算过）：
#   C1 到点那一刻（now == next，含 arm 起点）必须触发；
#   C2 每次触发与上一次的距离恒等于 interval；
#   C3 起点取任意值都满足 C1/C2（差分影子模型）；
#   C4 单次触发耗时不超过 5 微秒；
#   C5 连续一万次边界场景漏触发次数为 0；
#   C6 间隔从 1ms 到 1h 每一档都满足 C1/C2/C3；
#   C7 起点从 0 到 k*interval 每一档（整数倍边界族）都满足 C1/C2；
#   C8 同一时刻到点的多个定时器全部触发且互不影响。
#
# 用法：bash acceptance/run_acceptance.sh
set -u

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="$ROOT/artifacts/acceptance"
BUILD="$ROOT/build/accept"
CC="${CC:-gcc}"
SPEC="$ROOT/tests/test_timerfd2_spec.c"
SAN_PAT='ERROR: AddressSanitizer|runtime error:|UndefinedBehaviorSanitizer|ThreadSanitizer|LeakSanitizer|heap-buffer-overflow|stack-buffer-overflow|use-after-free|data race'

mkdir -p "$OUT" "$BUILD"

env_header() {
    echo "# generated: $(date -u +%Y-%m-%dT%H:%M:%SZ)"
    echo "# host: $(uname -srm)"
    echo "# compiler: $($CC --version | head -1)"
    echo "# cpu: $(grep -m1 -i 'model name' /proc/cpuinfo | cut -d: -f2 | sed 's/^ //'; uname -p)"
    echo "# root: $ROOT"
    echo
}

# 跑一个验收二进制并生成记录：
#   $1=记录名 $2=二进制 $3=参数(可空) $4=门标题 $5=required_exit(0 要求通过 / 1 要求判负)
run_gate_record() {
    local rec="$1" bin="$2" args="$3" title="$4" required_exit="${5:-0}"
    local raw="$OUT/.${rec}.raw" tmp="$OUT/${rec}.tmp" rc=0
    env_header > "$tmp"
    echo "## $title" >> "$tmp"
    echo "# command: $bin $args" >> "$tmp"
    echo >> "$tmp"
    # shellcheck disable=SC2086
    "$bin" $args > "$raw" 2>&1
    rc=$?
    cat "$raw" >> "$tmp"
    echo >> "$tmp"
    echo "exit_code=$rc" >> "$tmp"
    local verdict="FAIL"
    if [ "$required_exit" -eq 0 ]; then
        if [ "$rc" -eq 0 ] && grep -q '^verdict=PASS' "$raw" && ! grep -qE "$SAN_PAT" "$raw"; then
            verdict="PASS"
        fi
    else
        if [ "$rc" -ne 0 ] && grep -q '^verdict=FAIL' "$raw" && ! grep -qE "$SAN_PAT" "$raw"; then
            verdict="PASS"
        fi
    fi
    echo "VERDICT: $verdict" >> "$tmp"
    mv "$tmp" "$OUT/$rec"
    rm -f "$raw"
    cat "$OUT/$rec"
    return 0
}

echo "== 构建验收二进制 =="
set -e
$CC -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -O2 \
    -I"$ROOT/include" "$SPEC" "$ROOT/src/timerfd2.c" \
    -o "$BUILD/timerfd2_gate_o2"
$CC -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -O1 -g \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$ROOT/include" "$SPEC" "$ROOT/src/timerfd2.c" \
    -o "$BUILD/timerfd2_gate_asan"
$CC -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -O1 -g \
    -fsanitize=thread \
    -I"$ROOT/include" "$SPEC" "$ROOT/src/timerfd2.c" \
    -o "$BUILD/timerfd2_gate_tsan"
# 负面对照：同一套门 + 修复前的实现（不链入正式 src）
$CC -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -O2 \
    -I"$ROOT/include" "$SPEC" "$ROOT/acceptance/old_timerfd2_buggy.c" \
    -o "$BUILD/timerfd2_baseline_buggy"
set +e
echo "build ok"

# ---------- 记录 1：-O2 全量八门（权威逻辑结果） ----------
run_gate_record record_1_gate_o2.txt \
    "$BUILD/timerfd2_gate_o2" "" \
    "C1-C8 全量套件（-O2 原生）" 0

# ---------- 记录 2：ASan+UBSan 全量八门 ----------
run_gate_record record_2_gate_asan.txt \
    "$BUILD/timerfd2_gate_asan" "" \
    "C1-C8 全量套件（-O1 -g + ASan+UBSan）" 0

# ---------- 记录 3：TSan 全量八门（WSL2 偶发 mmap 启动失败时关 ASLR 重试） ----------
REC="$OUT/record_3_gate_tsan.txt"
RAW="$OUT/.record_3_gate_tsan.raw"
TMP="$OUT/record_3_gate_tsan.tmp"
env_header > "$TMP"
echo "## C1-C8 全量套件（-O1 -g + TSan）" >> "$TMP"
echo "# command: $BUILD/timerfd2_gate_tsan" >> "$TMP"
echo >> "$TMP"
"$BUILD/timerfd2_gate_tsan" > "$RAW" 2>&1
rc=$?
runner="direct"
if [ "$rc" -ne 0 ] && grep -q "unexpected memory mapping" "$RAW"; then
    echo "# TSan 启动映射失败，使用 setarch x86_64 -R 关闭 ASLR 重试" >> "$TMP"
    setarch x86_64 -R "$BUILD/timerfd2_gate_tsan" > "$RAW" 2>&1
    rc=$?
    runner="setarch -R"
fi
cat "$RAW" >> "$TMP"
echo >> "$TMP"
echo "exit_code=$rc runner=$runner" >> "$TMP"
verdict="FAIL"
if [ "$rc" -eq 0 ] && grep -q '^verdict=PASS' "$RAW" && ! grep -qE "$SAN_PAT" "$RAW"; then
    verdict="PASS"
fi
echo "VERDICT: $verdict" >> "$TMP"
mv "$TMP" "$REC"
rm -f "$RAW"
cat "$REC"

# ---------- 记录 4：-O2 计时门（C4 权威 5us） ----------
run_gate_record record_4_perf_o2.txt \
    "$BUILD/timerfd2_gate_o2" "perf" \
    "C4 单次触发 <= 5us（-O2，中位数 + 批量均值）" 0

# ---------- 记录 5：仓库 Makefile 全量回归（默认 ASan 模式） ----------
REC="$OUT/record_5_make_run.txt"
RAW="$OUT/.record_5_make_run.raw"
TMP="$OUT/record_5_make_run.tmp"
env_header > "$TMP"
echo "## 仓库 Makefile 回归：make run（MODE=asan 默认，22 个测试二进制）" >> "$TMP"
echo "# command: make -C $ROOT run" >> "$TMP"
echo >> "$TMP"
make -C "$ROOT" CC="$CC" run > "$RAW" 2>&1
make_rc=$?
cat "$RAW" >> "$TMP"
echo >> "$TMP"
total_tests="$(grep -c '^== ' "$RAW" || true)"
nonzero_exits="$(grep -E '^exit=[1-9]' "$RAW" | wc -l | tr -d ' ')"
zero_exits="$(grep -c '^exit=0' "$RAW" || true)"
spec_pass="$(grep -c '^verdict=PASS' "$RAW" || true)"
echo "make_pipeline_rc=$make_rc total_test_blocks=$total_tests exit0=$zero_exits nonzero_exit_lines=$nonzero_exits spec_verdict_pass_lines=$spec_pass" >> "$TMP"
verdict="FAIL"
if [ "$nonzero_exits" -eq 0 ] && [ "$zero_exits" -ge 22 ] && [ "$spec_pass" -ge 1 ] && ! grep -qE "$SAN_PAT" "$RAW"; then
    verdict="PASS"
fi
echo "VERDICT: $verdict" >> "$TMP"
mv "$TMP" "$REC"
rm -f "$RAW"
cat "$REC"

# ---------- 记录 6：负面对照，修复前实现必须被拒 ----------
run_gate_record record_6_baseline_rejected.txt \
    "$BUILD/timerfd2_baseline_buggy" "" \
    "负面对照：修复前 timerfd2 跑同一套门必须 FAIL（证明门能抓住原缺陷）" 1

# ---------- 总判定：六份记录全部符合预期 ----------
echo
echo "== 验收记录汇总 =="
overall="PASS"
for rec in "$OUT"/record_*.txt; do
    v="$(grep '^VERDICT:' "$rec" | tail -1 | awk '{print $2}')"
    echo "  $(basename "$rec"): ${v:-MISSING}"
    [ "$v" = "PASS" ] || overall="FAIL"
done
if [ "$overall" = "PASS" ]; then
    echo "ACCEPTANCE: PASS —— C1..C8 全部成立，ASan/UBSan/TSan 干净，Makefile 回归全绿，负面对照被拒"
    exit 0
else
    echo "ACCEPTANCE: FAIL —— 存在未通过的记录，见 $OUT"
    exit 1
fi
