#!/usr/bin/env bash
# 构建并运行 sema2 八条目标的快速验收套件（不含 10 分钟压测）。
# 用法：bash verify/run_fast.sh
# 环境：CC 可指定编译器；SEMA_NS_LIMIT 可覆盖时延阈值（默认 25ns）。
set -u
cd "$(dirname "$0")" || exit 2

CC="${CC:-gcc}"
INC="-I../include"
SRC="../src/sema2.c"
STD="-D_POSIX_C_SOURCE=200809L -std=c11"
OPT="${OPT:--O2}"
WARN="-Wall -Wextra"
mkdir -p build

build() { # name  extra?
  local name="$1"; shift
  echo "== build $name ($CC $OPT)"
  "$CC" $STD $OPT $WARN $INC "$SRC" "$name.c" -lpthread -o "build/$name" "$@"
  if [ $? -ne 0 ]; then echo "BUILD FAILED: $name"; exit 2; fi
}

run() {
  local name="$1"
  echo "---- run $name ----"
  "./build/$name"
  local rc=$?
  if [ $rc -ne 0 ]; then echo "SUITE FAILED: $name (exit=$rc)"; exit $rc; fi
}

build overquota
build concurrency
build cycles
build retry_idem
build latency
build stress10m

run overquota
run concurrency
run cycles
run retry_idem
run latency

echo
echo "Fast suite done. Full goal-6 run (10 threads x 10 min, cap=1):"
echo "  SEMA_STRESS_SEC=600 ./verify/build/stress10m"
echo "Quick stress smoke (5s):"
echo "  SEMA_STRESS_SEC=5 ./verify/build/stress10m"
