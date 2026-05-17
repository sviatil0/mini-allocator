# mini-allocator
#
# Targets:
#   all     build static + shared libs and the test/bench binaries
#   test    run the unit tests
#   bench   run the microbenchmark
#   clean   remove build artifacts

CC      ?= cc
CFLAGS  ?= -Wall -Wextra -O2 -fPIC -std=c11
CPPFLAGS = -Iinclude
LDFLAGS ?=

BUILD   := build
SRC     := src/allocator.c
OBJ     := $(BUILD)/allocator.o
STATIC  := $(BUILD)/libmini_allocator.a
SHARED  := $(BUILD)/libmini_allocator.so

TEST_BIN  := $(BUILD)/test_allocator
BENCH_BIN := $(BUILD)/bench

.PHONY: all test bench clean
all: $(STATIC) $(SHARED) $(TEST_BIN) $(BENCH_BIN)

$(BUILD):
	@mkdir -p $(BUILD)

$(OBJ): $(SRC) include/allocator.h | $(BUILD)
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

$(STATIC): $(OBJ)
	ar rcs $@ $^

$(SHARED): $(OBJ)
	$(CC) -shared $(LDFLAGS) -o $@ $^

$(TEST_BIN): tests/test_allocator.c $(STATIC)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(STATIC) -o $@

$(BENCH_BIN): bench/bench.c $(STATIC)
	$(CC) $(CFLAGS) $(CPPFLAGS) $< $(STATIC) -o $@

test: $(TEST_BIN)
	./$(TEST_BIN)

bench: $(BENCH_BIN)
	./$(BENCH_BIN)

clean:
	rm -rf $(BUILD)
