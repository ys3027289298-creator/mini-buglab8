#!/usr/bin/env bash
# futex3 八条验收目标本地套件。
# 用法：bash verify_futex/run.sh
#   CC=gcc            指定编译器
#   FUTEX_NS_LIMIT=20 覆盖时延阈值（默认 20ns）
# 原生 -O2 跑严格时延；另出 TSAN / ASAN+UBSAN 变体只验证功能与竞争。
set -u
cd "$(dirname "$0")" || exit 2

CC="${CC:-gcc}"
STD="-D_POSIX_C_SOURCE=200809L -std=c11"
INC="-I../include"
SRC="../src/futex3.c"
mkdir -p build

build_and_run() { # name extra-cflags extra-env...
  local name="$1"; shift
  local cflags="$1"; shift
  echo "== build $name ($CC $cflags)"
  # shellcheck disable=SC2086
  "$CC" $STD -O2 -Wall -Wextra $cflags $INC "$SRC" accept_futex.c \
      -lpthread -o "build/$name" || { echo "BUILD FAILED: $name"; exit 2; }
  echo "---- run $name ----"
  env "$@" ./build/"$name"
  local rc=$?
  if [ "$rc" -ne 0 ]; then echo "SUITE FAILED: $name (exit=$rc)"; exit "$rc"; fi
}

# 1) 原生优化：完整八条，含 20ns 时延硬指标。
build_and_run accept_futex ""

# 2) ThreadSanitizer：并发分组无数据竞争/死锁（跳过时延断言）。
#    本机 WSL2 内核下 TSAN 直接运行会报 "unexpected memory mapping"，
#    用 setarch -R 关闭 ASLR 即可（与组件代码无关的环境问题）。
TSAN_PREFIX=()
if command -v setarch >/dev/null 2>&1; then
  TSAN_PREFIX=(setarch "$(uname -m)" -R)
fi
"$CC" $STD -O1 -g -Wall -Wextra -fsanitize=thread $INC "$SRC" \
    accept_futex.c -lpthread -o build/accept_futex_tsan \
  || { echo "BUILD FAILED: tsan"; exit 2; }
echo "---- run accept_futex_tsan ----"
FUTEX_SKIP_LATENCY=1 "${TSAN_PREFIX[@]}" ./build/accept_futex_tsan \
  || { echo "TSAN SUITE FAILED"; exit 1; }

# 3) AddressSanitizer + UndefinedBehaviorSanitizer。
"$CC" $STD -O1 -g -Wall -Wextra -fsanitize=address,undefined -fno-omit-frame-pointer \
    $INC "$SRC" accept_futex.c -lpthread -o build/accept_futex_asan \
  || { echo "BUILD FAILED: asan"; exit 2; }
echo "---- run accept_futex_asan ----"
FUTEX_SKIP_LATENCY=1 ./build/accept_futex_asan || { echo "ASAN SUITE FAILED"; exit 1; }

echo
echo "ALL FUTEX3 ACCEPTANCE SUITES PASSED"
