#!/usr/bin/env bash
# rwspin 读写自旋锁 —— 题面八条目标的快速验收（不含 10 分钟完整压测）。
#
# 依次执行：
#   1. verify/rwspin_accept fast  原生 -O2：八条严格判定 + 服务端场景
#   2. tests/test_rwspin.c 原生 -O2  仓库自带八条测试（严格时延断言）
#   3. Makefile ASan/UBSan 构建并运行 tests/test_rwspin
#   4. TSan 竞态检查（本机 WSL2 内核需 setarch -R 关闭 ASLR）
#
# 用法：bash verify/run_fast.sh
# 环境：CC=gcc；RWS_R_NS_LIMIT / RWS_W_NS_LIMIT 覆盖时延阈值。
set -u
cd "$(dirname "$0")" || exit 2

CC="${CC:-gcc}"
STD="-D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -I../include"
mkdir -p build ../artifacts

echo "== [1/4] 编译并运行原生验收套件 rwspin_accept fast"
$CC $STD -O2 ../src/rwspin.c rwspin_accept.c -lpthread -o build/rwspin_accept || {
    echo "BUILD FAILED: rwspin_accept"; exit 2; }
RWS_LOCKTABLE_PATH=../artifacts/rwspin_lock_table_fast.csv \
    ./build/rwspin_accept fast || { echo "FAST ACCEPT FAILED"; exit 1; }

echo "== [2/4] 仓库自带 tests/test_rwspin.c（原生 -O2，严格 20ns/50ns）"
$CC $STD -O2 ../tests/test_rwspin.c ../src/rwspin.c -lpthread \
    -o build/test_rwspin_plain || { echo "BUILD FAILED: test_rwspin_plain"; exit 2; }
./build/test_rwspin_plain || { echo "PLAIN TEST FAILED"; exit 1; }

echo "== [3/4] Makefile ASan+UBSan 构建并运行 test_rwspin"
make -C .. build/asan/test_rwspin >/dev/null || { echo "ASan BUILD FAILED"; exit 2; }
../build/asan/test_rwspin || { echo "ASan TEST FAILED"; exit 1; }

echo "== [4/4] ThreadSanitizer 竞态检查（setarch -R 适配 WSL2）"
$CC $STD -O1 -g -fsanitize=thread ../src/rwspin.c ../tests/test_rwspin.c \
    -lpthread -o build/test_rwspin_tsan || { echo "TSan BUILD FAILED"; exit 2; }
setarch -R timeout 300 ./build/test_rwspin_tsan > build/tsan.log 2>&1
rc=$?
tail -n 3 build/tsan.log
if [ $rc -ne 0 ]; then echo "TSan RUN FAILED (exit=$rc), see verify/build/tsan.log"; exit 1; fi
if grep -q "ThreadSanitizer: data race" build/tsan.log; then
    echo "TSan REPORTED DATA RACE"; exit 1; fi

echo
echo "FAST SUITE OK：八条目标在原生/ASan/TSan 下全部通过。"
echo "完整十分钟规格：bash verify/run_full.sh（或 RWS_STRESS_SEC=5 冒烟）"
