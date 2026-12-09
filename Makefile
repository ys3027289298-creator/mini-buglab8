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

SRCS := $(wildcard src/*.c)
OBJS := $(SRCS:src/%.c=build/$(MODE)/%.o)
TESTS := $(patsubst tests/test_%.c,build/$(MODE)/test_%,$(wildcard tests/test_*.c))

all: $(TESTS)

build/$(MODE):
	mkdir -p build/$(MODE)

build/$(MODE)/%.o: src/%.c | build/$(MODE)
	$(CC) $(CFLAGS) -c $< -o $@

build/$(MODE)/test_%: tests/test_%.c $(OBJS) | build/$(MODE)
	$(CC) $(CFLAGS) $< $(OBJS) $(LDFLAGS) -lpthread -o $@

run: all
	@for t in $(TESTS); do echo "== $$t"; ./$$t; echo "exit=$$?"; done

# workqueue 专项：严格性能门限基准与长时浸泡（均为 -O2 无消毒构建）
WQ_BENCH := build/wq_bench
WQ_SOAK  := build/wq_soak

$(WQ_BENCH): tests/wq_bench.c src/workqueue.c | build/$(MODE)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra -Iinclude \
		tests/wq_bench.c src/workqueue.c -lpthread -o $@

$(WQ_SOAK): tests/wq_soak.c src/workqueue.c | build/$(MODE)
	$(CC) -D_POSIX_C_SOURCE=200809L -std=c11 -O2 -Wall -Wextra -Iinclude \
		tests/wq_soak.c src/workqueue.c -lpthread -o $@

wq-bench: $(WQ_BENCH)
	./$(WQ_BENCH)

wq-soak: $(WQ_SOAK)
	./$(WQ_SOAK) $(WQ_SOAK_SECONDS) $(WQ_SOAK_CAP) $(WQ_SOAK_CONS)

# 八条目标全模式验收（O2/O0/asan/tsan + 严格性能门限）
wq-verify:
	bash scripts/verify_workqueue.sh

clean:
	rm -rf build

-include $(wildcard build/*/*.d)

.PHONY: all run clean wq-bench wq-soak wq-verify
