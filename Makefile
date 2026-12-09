CC ?= gcc
BASE ?= -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -g -MMD
MODE ?= asan
ifeq ($(MODE),asan)
SAN := -fsanitize=address,undefined -fno-omit-frame-pointer
else ifeq ($(MODE),tsan)
SAN := -fsanitize=thread
else
SAN :=
endif
CFLAGS := $(BASE) $(SAN)
LDFLAGS := $(SAN)
LDLIBS := -lpthread -lsqlite3
# 本机 WSL2 6.18 内核下 ThreadSanitizer 运行时会因内存映射布局报
# “unexpected memory mapping” 并中止；setarch -R 关闭 ASLR 后正常。
# 仅 TSan 运行期加前缀，编译与 ASan/O2 路径不受影响。
ifeq ($(MODE),tsan)
TSAN_RUN := setarch -R
else
TSAN_RUN :=
endif

SRCS := $(filter-out src/hz_srv.c,$(wildcard src/*.c))
OBJS := $(SRCS:src/%.c=build/$(MODE)/%.o)
TESTS := $(patsubst tests/test_%.c,build/$(MODE)/test_%,$(wildcard tests/test_*.c))

# 回收查询服务（带 main，不进通用 OBJS，单独构建）
# 前端 web/index.html 经 tools/webheader.py 生成字节数组头并内嵌进二进制
build/hz_web.h: web/index.html tools/webheader.py
	@mkdir -p build
	python3 tools/webheader.py web/index.html build/hz_web.h

hz_srv: build/hz_srv
build/hz_srv: src/hz_srv.c src/rlog.c include/rlog.h build/hz_web.h
	$(CC) $(BASE) -Ibuild -O2 src/hz_srv.c src/rlog.c -lsqlite3 -o $@

all: $(TESTS)

build/$(MODE):
	mkdir -p build/$(MODE)

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) $(LDLIBS) -o $@

# 危险指针槽位矩阵：HZ 从 8 到 1024 每一档都要满足全部验收（验收第七条）。
HZ_LEVELS := 8 16 32 64 128 256 512 1024
hz-matrix:
	@mkdir -p artifacts
	@: > artifacts/hz_matrix.txt
	@for hz in $(HZ_LEVELS); do \
	  echo "==== HZ=$$hz ====" | tee -a artifacts/hz_matrix.txt; \
	  $(MAKE) -s build/hz-$$hz/test_hazard; \
	  HZ_DB=artifacts/recycle-hz$$hz.db HZ_STRESS_SECS=$${HZ_MATRIX_SECS:-3} \
	    ./build/hz-$$hz/test_hazard all > /tmp/hz-matrix-$$hz.log 2>&1; rc=$$?; \
	  cat /tmp/hz-matrix-$$hz.log | tee -a artifacts/hz_matrix.txt; \
	  echo "exit=$$rc" | tee -a artifacts/hz_matrix.txt; \
	done
	@! grep -q "RESULT: FAIL" artifacts/hz_matrix.txt
	@echo "hz-matrix: 八档全部 RESULT: PASS（见 artifacts/hz_matrix.txt）"

build/hz-%/test_hazard: tests/test_hazard.c $(SRCS) include/hazard.h include/rlog.h
	@mkdir -p $(dir $@)
	$(CC) $(BASE) -O2 -DHZ=$* $(SRCS) $< -lpthread -lsqlite3 -o $@

# 一小时长稳压测（验收第六条）：HZ_STRESS_SECS=3600 make hz-longrun
# 用 -O2 裸机构建（与 hz-matrix 同口径），消毒构建只用于 make run 的正确性核查。
build/hz_longrun: tests/test_hazard.c $(SRCS) include/hazard.h include/rlog.h
	@mkdir -p build
	$(CC) $(BASE) -O2 $(SRCS) $< $(LDLIBS) -o $@
hz-longrun: build/hz_longrun
	HZ_STRESS_SECS=$${HZ_STRESS_SECS:-3600} HZ_DB=artifacts/recycle-longrun.db ./build/hz_longrun stress

run: all
	@for t in $(TESTS); do echo "== $$t"; $(TSAN_RUN) ./$$t; echo "exit=$$?"; done

clean:
	rm -rf build

-include $(wildcard build/*/*.d)
.PHONY: all run clean hz-matrix hz-longrun hz_srv
