# WuBuHIVE -- the hive memory substrate, extracted for reuse across all wubu.
#
#   hive     linked fixed blocks + skipfield + freelist: stable slots, O(1)
#            amortised insert, O(1) erase, cache-friendly iteration
#   tagheap  Naughty Dog tagged-lifetime heaps over hive memory, per-thread
#   budget   named byte budgets that fail the build when exceeded
#   frame    bump allocator reset once per frame
#   tls      one pointer per thread, portably
#   pool     worker pool whose job queue is hive memory
#
# C11. MinGW GCC, GCC and Clang all build it.

# make's built-in CC default is `cc`, which does not exist on this box; set it
# explicitly. A command-line `make CC=clang` still overrides this.
CC = gcc
AR ?= ar
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra
CFLAGS  += -Iinclude
LDLIBS  += -lm

# pthreads: winpthreads on MinGW. This machine's Code Integrity policy blocks
# libwinpthread-1.dll, so any gate that links threads must link winpthreads
# statically -- only -static removes the dependency (the static libpthread.a
# still imports it through emutls).
PTHREAD := -static

SRC      := src/wb_hive.c src/wb_tagheap.c src/wb_budget.c src/wb_frame.c src/wb_tls.c
THREAD_SRC := src/wb_pool.c

LIB      := build/libwubuhive.a
OBJ      := $(patsubst src/%.c,build/%.o,$(SRC) $(THREAD_SRC))

GATES    := test-vendored test-examples test-hive test-tagheap test-budget test-frame test-atomic test-tls \
            test-pool test-threadheap

.PHONY: all test $(GATES) clean

all: $(LIB)

$(LIB): $(OBJ)
	ar rcs $@ $^

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -c $< -o $@

build:
	mkdir -p build

# ---- gates ----------------------------------------------------------------

test: $(GATES)

# test-hive: the substrate itself
build/test_hive.exe: tests/wb_hive_test.c src/wb_hive.c | build
	$(CC) $(CFLAGS) $^ -o $@
test-hive: build/test_hive.exe
	./$<

# test-tagheap: tagged lifetimes, budgets, per-thread heaps
build/test_tagheap.exe: tests/wb_tagheap_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build
	$(CC) $(CFLAGS) $^ -o $@
test-tagheap: build/test_tagheap.exe
	./$<

# test-budget: named byte budgets
build/test_budget.exe: tests/wb_budget_test.c src/wb_budget.c | build
	$(CC) $(CFLAGS) $^ -o $@
test-budget: build/test_budget.exe
	./$<

# test-frame: the per-frame bump allocator
build/test_frame.exe: tests/wb_frame_test.c src/wb_frame.c | build
	$(CC) $(CFLAGS) $^ -o $@
test-frame: build/test_frame.exe
	./$<

# test-atomic: memory-ordering wrappers
build/test_atomic.exe: tests/wb_atomic_test.c | build
	$(CC) $(CFLAGS) $(PTHREAD) $^ -o $@
test-atomic: build/test_atomic.exe
	./$<

# test-tls: the portable thread-local slot
build/test_tls.exe: tests/wb_tls_test.c src/wb_tls.c | build
	$(CC) $(CFLAGS) $(PTHREAD) $^ -o $@
test-tls: build/test_tls.exe
	./$<

# test-pool: worker pool on hive memory (threaded)
build/test_pool.exe: tests/wb_pool_test.c src/wb_pool.c src/wb_hive.c | build
	$(CC) $(CFLAGS) $(PTHREAD) $^ -o $@
test-pool: build/test_pool.exe
	./$<

# test-threadheap: per-thread tag heaps (threaded)
build/test_threadheap.exe: tests/wb_threadheap_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build
	$(CC) $(CFLAGS) $(PTHREAD) $^ -o $@
test-threadheap: build/test_threadheap.exe
	./$<

clean:
	rm -rf build

# The starter template is part of what ships: if it does not build, the docs are lying.
starter: templates/starter/main.c src/wb_hive.c src/wb_frame.c
	$(CC) $(CFLAGS) -Iinclude -o build/starter templates/starter/main.c src/wb_hive.c src/wb_frame.c

.PHONY: starter

# Numbers for the README. A benchmark nobody runs is a claim; this one is a target.
bench: tools/bench.c src/wb_hive.c
	$(CC) $(CFLAGS) -Iinclude -o build/bench tools/bench.c src/wb_hive.c

.PHONY: bench

# Spike: boolean vs jump-counting skipfield, to decide whether the eraser rewrite pays.
skipspike: tools/skipspike.c
	$(CC) $(CFLAGS) -O2 -o build/skipspike tools/skipspike.c

.PHONY: skipspike

# Examples are built AND run by the gate: an example that does not run is documentation.
EXAMPLES := build/spatial_hash

examples: $(EXAMPLES)

build/spatial_hash: examples/spatial_hash.c src/wb_hive.c | build
	$(CC) $(CFLAGS) -Iinclude -o $@ examples/spatial_hash.c src/wb_hive.c

# A consumer that vendors this module must hold byte-identical copies. Exit 77 (no
# consumer on this machine) is a skip, not a pass -- see tools/check_vendored.sh.
test-vendored:
	@sh tools/check_vendored.sh; rc=$$?; [ $$rc -eq 77 ] && exit 0; exit $$rc

test-examples: examples
	@for e in $(EXAMPLES); do echo "== $$e"; ./$$e; done

.PHONY: examples test-examples

# Sanitizers: the same gates, built with ASan+UBSan. A clean run is evidence; a check
# nobody can re-run is folklore. The suite's own first sanitizer run found a real leak
# (elements dropped while still owning memory), which is why this target exists.
SANFLAGS := -std=c11 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude
SAN_BINS := build/san/wb_hive_test.exe build/san/wb_tagheap_test.exe build/san/wb_budget_test.exe \
            build/san/wb_frame_test.exe build/san/wb_atomic_test.exe build/san/wb_tls_test.exe \
            build/san/wb_pool_test.exe build/san/wb_threadheap_test.exe build/san/spatial_hash.exe

san: $(SAN_BINS)
	@for b in $(SAN_BINS); do printf '%-26s ' $$b; if ./$$b >/dev/null 2>build/san/err.txt; then echo OK; else echo FAIL; tail -5 build/san/err.txt; exit 1; fi; done

build/san/wb_hive_test.exe:      tests/wb_hive_test.c      src/wb_hive.c | build/san
	@gcc $(SANFLAGS) -o $@ $^
build/san/wb_tagheap_test.exe:   tests/wb_tagheap_test.c   src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build/san
	@gcc $(SANFLAGS) -o $@ $^ -pthread
build/san/wb_budget_test.exe:    tests/wb_budget_test.c    src/wb_budget.c | build/san
	@gcc $(SANFLAGS) -o $@ $^
build/san/wb_frame_test.exe:     tests/wb_frame_test.c     src/wb_frame.c | build/san
	@gcc $(SANFLAGS) -o $@ $^
build/san/wb_atomic_test.exe:    tests/wb_atomic_test.c | build/san
	@gcc $(SANFLAGS) -o $@ $<
build/san/wb_tls_test.exe:       tests/wb_tls_test.c       src/wb_tls.c | build/san
	@gcc $(SANFLAGS) -o $@ $^
build/san/wb_pool_test.exe:      tests/wb_pool_test.c      src/wb_pool.c src/wb_hive.c | build/san
	@gcc $(SANFLAGS) -o $@ $^ -pthread
build/san/wb_threadheap_test.exe: tests/wb_threadheap_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build/san
	@gcc $(SANFLAGS) -o $@ $^ -pthread
build/san/spatial_hash.exe:      examples/spatial_hash.c   src/wb_hive.c | build/san
	@gcc $(SANFLAGS) -o $@ $^

build/san:
	@mkdir -p build/san

.PHONY: san

# Comparison against the brain's own hive (read-only consumer, linked not copied).
compare_brain: tools/compare_brain.c src/wb_hive.c
	@test -d $(BRAIN) || { echo "skip: no brain at $(BRAIN)"; exit 0; }
	$(CC) $(CFLAGS) -Iinclude -I$(BRAIN)/include -o build/compare_brain tools/compare_brain.c src/wb_hive.c $(BRAIN)/src/wubu_hive.c
	./build/compare_brain

BRAIN ?= $(HOME)/wubuos/src/brain
.PHONY: compare_brain
