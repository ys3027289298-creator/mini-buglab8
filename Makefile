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

clean:
	rm -rf build

# 容量从 8 到 131072 的每个 2 的幂档位各跑一遍（-O2，含 15ns 阈值）
sweep:
	@mkdir -p build/sweep; fail=0; \
	for cap in 8 16 32 64 128 256 512 1024 2048 4096 8192 16384 32768 65536 131072; do \
	  $(CC) -D_POSIX_C_SOURCE=200809L -std=c11 -Wall -Wextra -Iinclude -O2 \
	    -DEP3_CAP=$$cap src/epoll3.c tests/test_epoll3.c -o build/sweep/test_ep3_$$cap || exit 1; \
	  ./build/sweep/test_ep3_$$cap || fail=1; \
	done; \
	exit $$fail

-include $(wildcard build/*/*.d)

.PHONY: all run clean sweep
