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
# C11. MinGW GCC, GCC and Clang all build it, on Windows and on POSIX.
#
# Everything the recipes touch is chosen per platform below. Directory creation uses
# the shell's own builtin on Windows instead of an external mkdir: on this box
# `mkdir.exe` (and `sh.exe`) from a bundled toolchain sit ahead of the real ones on
# PATH and die with "Access is denied", which aborted the build before the first file
# compiled. A build must not depend on which mkdir PATH happens to win.

ifeq ($(OS),Windows_NT)
  EXE        := .exe
  # Which make is this? A Windows-native make (mingw32-make) has to be driven by cmd.exe:
  # its default sh.exe can be the unusable bundle on PATH, and make only applies its /c
  # special-casing when SHELL is the plain name. A POSIX make (MSYS2 / Cygwin, MAKE_HOST
  # x86_64-pc-msys|cygwin) always invokes "SHELL -c", so handing it cmd.exe makes cmd print
  # a banner, echo the recipe and exit 0 -- a green build that compiled nothing at all.
  WIN_POSIX_MAKE := $(strip $(or $(findstring cygwin,$(MAKE_HOST)),$(findstring msys,$(MAKE_HOST))))
  ifeq ($(WIN_POSIX_MAKE),)
    SHELL      := cmd.exe
    MKBUILD    := if not exist build mkdir build
    MKSAN      := if not exist build\san mkdir build\san
    CLEAN      := if exist build rmdir /s /q build
    # winpthreads on MinGW: this machine's Code Integrity policy blocks
    # libwinpthread-1.dll, so threaded gates link winpthreads statically -- only
    # -static removes the dependency (the static libpthread.a still imports it
    # through emutls).
    PTHREAD    := -static
    # cmd wants backslashes and no leading ./
    RUN        :=
    WINPATH     = $(subst /,\,$(1))
  else
    MKBUILD    := mkdir -p build
    MKSAN      := mkdir -p build/san
    CLEAN      := rm -rf build
    PTHREAD    := -pthread
    RUN        := ./
    WINPATH     = $(1)
  endif
  WINPATHS    = $(foreach p,$(1),$(call WINPATH,$(p)))
else
  EXE        :=
  MKBUILD    := mkdir -p build
  MKSAN      := mkdir -p build/san
  CLEAN      := rm -rf build
  PTHREAD    := -pthread
  RUN        := ./
  WINPATH     = $(1)
  WINPATHS    = $(foreach p,$(1),$(call WINPATH,$(p)))
endif

# make's built-in CC default is `cc`, which does not exist on this box; set it
# explicitly. A command-line `make CC=clang` still overrides this.
# `CC = gcc` lets PATH choose the compiler, and PATH is not always kind: a second toolchain
# earlier on it can answer -dumpversion (and even report a libasan path) while being unable to
# spawn its own cc1 -- every compile then dies with "cannot execute 'cc1': CreateProcess: No such
# file or directory", which reads like a source error and stops the build before it starts.
# Probe with a real front-end run once, and fall back to the MSYS2 mingw64 compiler when the
# ambient one cannot compile a one-line file.
CC = gcc
# origin is `file` here (the assignment above) unless the caller passed CC=... on the command line
ifeq ($(origin CC),file)
  # Ask the compiler where its own cc1 is rather than compiling a probe file: no shell quoting
  # is involved (make's $(shell) runs under cmd.exe on Windows, which passes quotes through and
  # makes a correct gcc look broken), and the path gcc names is exactly the one it fails to
  # CreateProcess when a second toolchain is earlier on PATH.
  CC1_PATH := $(strip $(shell $(CC) -print-prog-name=cc1))
  ifeq ($(wildcard $(CC1_PATH)),)
    CC_FALLBACK := $(firstword $(wildcard C:/msys64/mingw64/bin/gcc.exe) $(wildcard /c/msys64/mingw64/bin/gcc.exe))
    ifneq ($(CC_FALLBACK),)
      CC := $(CC_FALLBACK)
      $(info note: $(CC1_PATH) does not exist -- the gcc on PATH cannot spawn its cc1; using $(CC_FALLBACK))
    endif
  endif
endif
AR ?= ar
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra
CFLAGS  += -Iinclude
LDLIBS  += -lm

SRC      := src/wb_hive.c src/wb_tagheap.c src/wb_budget.c src/wb_frame.c src/wb_tls.c src/wb_pack.c
THREAD_SRC := src/wb_pool.c
POOL_DEPS  := src/wb_pool.c src/wb_hive.c src/wb_tagheap.c src/wb_tls.c

LIB      := build/libwubuhive.a
OBJ      := $(patsubst src/%.c,build/%.o,$(SRC) $(THREAD_SRC))

# The gate roster lives HERE and nowhere else: tools/gates.sh asks make for these two lists instead of keeping a
# second copy that drifts. Dashes here, underscores in the binary names; gates.sh translates.
COUNTED_GATES := test-hive test-hive-model test-tagheap test-tagheap-model test-budget test-frame test-atomic \
                 test-tls test-hive-oom test-pool-oom test-tagheap-oom test-threadheap-life test-pool \
                 test-pool-model test-pool-map-oom test-budget-model test-atomic-model test-frame-model test-threadheap \
                 test-pack
# Binaries that stand alone and assert internally: gates.sh runs these and only checks the exit status.
EXIT_GATES    := spatial_hash check_vendored
GATES    := $(COUNTED_GATES) test-vendored test-examples

.PHONY: all test check check-all print-gates print-exit-gates $(GATES) clean starter bench skipspike examples san compare_brain

all: $(LIB)

$(LIB): $(OBJ)
	ar rcs $@ $^

build/%.o: src/%.c | build
	$(CC) $(CFLAGS) -c $(call WINPATH,$<) -o $(call WINPATH,$@)

build:
	@$(MKBUILD)

# ---- gates ----------------------------------------------------------------

test: $(GATES)

# check: everything that can fail *on this toolchain*, in one word. The starter
# template is what ships to users, so it has to compile too. Sanitizers are a separate
# target because a toolchain without an ASan runtime (this box's MSYS2 gcc has no
# libasan/libubsan) cannot run them at all -- see check-all and the probe below.
# strict: the whole substrate must compile warning-free under the flags that actually find bugs, with -Werror so
# the build fails instead of printing a warning nobody reads. -fsyntax-only compiles every source in one command,
# which keeps this shell-free (the Windows build runs under cmd.exe).
STRICT_WARN := -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow -Wcast-align                -Wstrict-prototypes -Wmissing-prototypes -Werror
strict:
	$(CC) -std=c11 -fsyntax-only -Iinclude $(STRICT_WARN) $(wildcard src/*.c)
	@echo "strict: src/*.c is warning-free under -Wconversion -Wshadow -Wcast-align -Wpedantic"


print-gates:
	@echo $(COUNTED_GATES)
print-exit-gates:
	@echo $(EXIT_GATES)

check: test starter
	@echo check: all gates green -- sanitizers are a separate target, see 'make san'

# test-hive: the substrate itself
build/test_hive$(EXE): tests/wb_hive_test.c src/wb_hive.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-hive: build/test_hive$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-hive-model: the hive against a reference model that cannot be wrong. Deterministic
# op streams (emit / drop / drop_at / double-drop / handle probes) over three block
# configurations; every operation is cross-checked with the hive's own validator.
build/test_hive_model$(EXE): tests/wb_hive_model_test.c src/wb_hive.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-hive-model: build/test_hive_model$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-hive-oom: one chosen allocation is made to fail, sweeping its ordinal across the workload. The hive
# must stay consistent wherever the failure lands -- validate() clean, live accounting exact, no aliasing.
# The module is compiled in tests/oom_hive.c with malloc renamed, so nothing else sees the hooks.
build/test_hive_oom$(EXE): tests/wb_hive_oom_test.c tests/oom_hive.c tests/oom_shim.c | build
	$(CC) $(CFLAGS) -Iinclude $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-hive-oom: build/test_hive_oom$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-tagheap: tagged lifetimes, budgets, per-thread heaps
build/test_tagheap$(EXE): tests/wb_tagheap_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-tagheap: build/test_tagheap$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-tagheap-model: the tag heap against a model of what it promises. No free(ptr) means
# two live allocations may never share a byte; a 256-byte block with 40-byte requests forces
# the block-switch path that a single 128+128 case never reaches.
build/test_tagheap_model$(EXE): tests/wb_tagheap_model_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-tagheap-model: build/test_tagheap_model$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-budget: named byte budgets
build/test_budget$(EXE): tests/wb_budget_test.c src/wb_budget.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-budget: build/test_budget$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-pack: register stacking size table. The load-bearing case is the partial word:
# rounding element counts DOWN to whole words makes a budget look satisfied and then OOMs.
build/test_pack$(EXE): tests/wb_pack_test.c src/wb_pack.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-pack: build/test_pack$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-budget-model: the ordering contract, where it is load-bearing. Exact sums under 8-thread
# contention over three rounds, the multiset of fetch_add previous values (a sum alone can be right
# while two threads claim one predecessor), 400 release/acquire two-field hand-offs, and 1000
# single-threaded ops against an arithmetic model.
build/test_atomic_model$(EXE): tests/wb_atomic_model_test.c | build
	$(CC) $(CFLAGS) -pthread $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-atomic-model: build/test_atomic_model$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-frame: the per-frame bump allocator
build/test_frame$(EXE): tests/wb_frame_test.c src/wb_frame.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-frame: build/test_frame$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-frame-model: the invariants per allocation, not examples. Alignment on a deliberately
# misaligned buffer, bounds, used == (ptr - base) + bytes, refusal inertness, disjointness, and the
# documented determinism (same request sequence, same addresses) -- plus 2000 random allocations.
build/test_frame_model$(EXE): tests/wb_frame_model_test.c src/wb_frame.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-frame-model: build/test_frame_model$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-atomic: memory-ordering wrappers
build/test_atomic$(EXE): tests/wb_atomic_test.c | build
	$(CC) $(CFLAGS) $(PTHREAD) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-atomic: build/test_atomic$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-tls: the portable thread-local slot
build/test_tls$(EXE): tests/wb_tls_test.c src/wb_tls.c | build
	$(CC) $(CFLAGS) $(PTHREAD) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-tls: build/test_tls$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-pool: worker pool on hive memory (threaded)
build/test_pool$(EXE): tests/wb_pool_test.c $(POOL_DEPS) | build
	$(CC) $(CFLAGS) $(PTHREAD) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-pool: build/test_pool$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-pool-model: the pool's contract is the partition, not the threading. Every element of
# [0,n) exactly once, contiguous chunks, the same split at any thread count -- and the chunk
# math must survive nslots near n (it used `long`, which is 32 bits on Windows).
build/test_pool_model$(EXE): tests/wb_pool_model_test.c $(POOL_DEPS) | build
	$(CC) $(CFLAGS) $(PTHREAD) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-pool-model: build/test_pool_model$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-pool-oom: the pool under allocation failure. A failed start must leak nothing and leave no thread
# running; a working pool must run every accepted job before wait/free returns; free must release everything.
build/test_pool_oom$(EXE): tests/wb_pool_oom_test.c tests/oom_pool.c tests/oom_shim.c | build
	$(CC) $(CFLAGS) -pthread -Iinclude $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-pool-oom: build/test_pool_oom$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-pool-map-oom: a failed allocation during wb_pool_map must be retried, not waited on forever, and a
# partial panel must be reported (-1) rather than silently truncated. Watchdog: a hang fails the gate.
build/test_pool_map_oom$(EXE): tests/wb_pool_map_oom_test.c tests/oom_pool.c tests/oom_shim.c | build
	$(CC) $(CFLAGS) -pthread -Iinclude $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-pool-map-oom: build/test_pool_map_oom$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-threadheap-life: per-thread heaps must die with their threads, and a destroyed pool must not strand one heap
# per worker. Counted through the allocation hooks, with every expectation derived from the same loop that allocates.
build/test_threadheap_life$(EXE): tests/wb_threadheap_life_test.c tests/oom_threadheap.c tests/oom_shim.c | build
	$(CC) $(CFLAGS) -pthread -Iinclude $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-threadheap-life: build/test_threadheap_life$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-tagheap-oom: the tagged heap under allocation failure. No free(ptr) here -- a tag owns its bytes until
# reset_tag -- so the failure paths must keep other tags' live bytes untouched while still releasing everything.
build/test_tagheap_oom$(EXE): tests/wb_tagheap_oom_test.c tests/oom_tagheap.c tests/oom_shim.c | build
	$(CC) $(CFLAGS) -Iinclude $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-tagheap-oom: build/test_tagheap_oom$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-budget-model: budgets are arithmetic, so they are checkable against a model. 2000 mixed
# charge/refund/reset ops on three budgets (unlimited, small, large) compared field by field.
build/test_budget_model$(EXE): tests/wb_budget_model_test.c src/wb_budget.c | build
	$(CC) $(CFLAGS) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-budget-model: build/test_budget_model$(EXE)
	$(RUN)$(call WINPATH,$<)

# test-threadheap: per-thread tag heaps (threaded)
build/test_threadheap$(EXE): tests/wb_threadheap_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build
	$(CC) $(CFLAGS) $(PTHREAD) $(call WINPATHS,$^) -o $(call WINPATH,$@)
test-threadheap: build/test_threadheap$(EXE)
	$(RUN)$(call WINPATH,$<)

clean:
	@$(CLEAN)

# The starter template is part of what ships: if it does not build, the docs are lying.
starter: $(call WINPATH,templates/starter/main.c) $(call WINPATH,src/wb_hive.c) $(call WINPATH,src/wb_frame.c) | build
	$(CC) $(CFLAGS) -o build/starter$(EXE) $(call WINPATH,templates/starter/main.c) $(call WINPATH,src/wb_hive.c) $(call WINPATH,src/wb_frame.c)

# Numbers for the README. A benchmark nobody runs is a claim; this one is a target.
bench: $(call WINPATH,tools/bench.c) $(call WINPATH,src/wb_hive.c) | build
	$(CC) $(CFLAGS) -o build/bench$(EXE) $(call WINPATH,tools/bench.c) $(call WINPATH,src/wb_hive.c)

# Spike: boolean vs jump-counting skipfield, to decide whether the eraser rewrite pays.
skipspike: $(call WINPATH,tools/skipspike.c) | build
	$(CC) $(CFLAGS) -O2 -o build/skipspike$(EXE) $(call WINPATH,tools/skipspike.c)

# Examples are built AND run by the gate: an example that does not run is documentation.
EXAMPLES := build/spatial_hash$(EXE)

examples: $(EXAMPLES)

build/spatial_hash$(EXE): $(call WINPATH,examples/spatial_hash.c) $(call WINPATH,src/wb_hive.c) | build
	$(CC) $(CFLAGS) -o $@ $(call WINPATH,examples/spatial_hash.c) $(call WINPATH,src/wb_hive.c)

# A consumer that vendors this module must hold byte-identical copies. Exit 77 (no
# consumer on this machine) is a skip, not a pass: the tool prints SKIP and the gate does
# not claim success; drift still fails. This used to be tools/check_vendored.sh -- it is
# C now so the gate also runs under cmd.exe, where `sh` on PATH is not executable here.
#   make test-vendored WUBU_HIVE_CONSUMERS="/path/a /path/b"
build/check_vendored$(EXE): $(call WINPATH,tools/check_vendored.c) | build
	$(CC) $(CFLAGS) $(call WINPATH,$<) -o $(call WINPATH,$@)
test-vendored: build/check_vendored$(EXE)
	$(RUN)$(call WINPATH,$<) --skip-ok

# foreach rather than a shell `for`, so the same recipe runs under cmd and sh.
test-examples: examples
	@$(foreach e,$(EXAMPLES),echo == $(e) && $(RUN)$(call WINPATH,$(e)) && ) cd .

# Sanitizers: the same gates, built with ASan+UBSan. A clean run is evidence; a check
# nobody can re-run is folklore. The suite's own first sanitizer run found a real leak
# (elements dropped while still owning memory), which is why this target exists.
#
# Capability probe, not a guess: `gcc -print-file-name` echoes the bare name back when
# the library is absent, so a wildcard on it answers the question without a test link.
ASAN_A  := $(shell $(CC) -print-file-name=libasan.a)
ASAN_SO := $(shell $(CC) -print-file-name=libasan.so)
HAVE_ASAN := $(if $(or $(wildcard $(ASAN_A)),$(wildcard $(ASAN_SO))),yes,no)

SANFLAGS := -std=c11 -g -O1 -fsanitize=address,undefined -fno-omit-frame-pointer -Iinclude
SAN_BINS := build/san/wb_hive_test$(EXE) build/san/test_hive_model$(EXE) build/san/wb_tagheap_test$(EXE)             build/san/test_tagheap_model$(EXE) build/san/test_pool_model$(EXE) build/san/test_budget_model$(EXE)             build/san/test_frame_model$(EXE) build/san/test_atomic_model$(EXE) build/san/wb_budget_test$(EXE)             build/san/wb_frame_test$(EXE) build/san/wb_atomic_test$(EXE) build/san/wb_tls_test$(EXE)             build/san/wb_pool_test$(EXE) build/san/wb_threadheap_test$(EXE) build/san/test_hive_oom$(EXE) build/san/test_pool_map_oom$(EXE) build/san/test_pool_oom$(EXE) build/san/test_threadheap_life$(EXE) build/san/test_tagheap_oom$(EXE) build/san/spatial_hash$(EXE)

ifeq ($(HAVE_ASAN),no)
# A skip that looks like a pass is how "verified" becomes a lie, so this exits 2 and
# names what is missing. `make check` does not depend on it; CI runs the real thing.
san:
	@echo san: SKIPPED -- this toolchain has no sanitizer runtime.
	@echo      $(CC) -print-file-name=libasan.so reports: $(ASAN_SO)
	@echo      Install libasan/libubsan (MSYS2: pacman -S mingw-w64-x86_64-gcc), or run
	@echo      'make san' on Linux / in CI, where the runtime exists.
	@exit 2
else
# Each binary prints its own ASan/UBSan report on failure, so the loop needs no
# printf/tail (neither exists in cmd).
san: $(SAN_BINS)
	@echo san: $(words $(SAN_BINS)) binaries under $(SANFLAGS)
	@$(foreach b,$(SAN_BINS),$(RUN)$(call WINPATH,$(b)) && ) cd .
	@echo san: all $(words $(SAN_BINS)) binaries clean

check-all: check san
	@echo check-all: gates + sanitizers green
endif

build/san/wb_hive_test$(EXE):      tests/wb_hive_test.c      src/wb_hive.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/test_hive_model$(EXE): tests/wb_hive_model_test.c src/wb_hive.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/wb_tagheap_test$(EXE):   tests/wb_tagheap_test.c   src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^ $(PTHREAD)
build/san/test_tagheap_model$(EXE): tests/wb_tagheap_model_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/wb_budget_test$(EXE):    tests/wb_budget_test.c    src/wb_budget.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/test_budget_model$(EXE): tests/wb_budget_model_test.c src/wb_budget.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/wb_frame_test$(EXE):     tests/wb_frame_test.c     src/wb_frame.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/test_frame_model$(EXE): tests/wb_frame_model_test.c src/wb_frame.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/wb_atomic_test$(EXE):    tests/wb_atomic_test.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $<
build/san/test_atomic_model$(EXE): tests/wb_atomic_model_test.c | build/san
	@$(CC) $(SANFLAGS) -pthread -o $@ $^
build/san/test_hive_oom$(EXE): tests/wb_hive_oom_test.c tests/oom_hive.c tests/oom_shim.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/test_pool_oom$(EXE): tests/wb_pool_oom_test.c tests/oom_pool.c tests/oom_shim.c | build/san
	@$(CC) $(SANFLAGS) -pthread -o $@ $^
build/san/test_tagheap_oom$(EXE): tests/wb_tagheap_oom_test.c tests/oom_tagheap.c tests/oom_shim.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^
build/san/wb_tls_test$(EXE):       tests/wb_tls_test.c       src/wb_tls.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^ $(PTHREAD)
build/san/wb_pool_test$(EXE):      tests/wb_pool_test.c      $(POOL_DEPS) | build/san
	@$(CC) $(SANFLAGS) -o $@ $^ $(PTHREAD)
build/san/test_pool_model$(EXE): tests/wb_pool_model_test.c $(POOL_DEPS) | build/san
	@$(CC) $(SANFLAGS) $(PTHREAD) -o $@ $^
build/san/wb_threadheap_test$(EXE): tests/wb_threadheap_test.c src/wb_tagheap.c src/wb_hive.c src/wb_tls.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^ $(PTHREAD)
build/san/test_pool_map_oom$(EXE): tests/wb_pool_map_oom_test.c tests/oom_pool.c tests/oom_shim.c | build/san
	@$(CC) $(SANFLAGS) $(PTHREAD) -o $@ $^
build/san/test_threadheap_life$(EXE): tests/wb_threadheap_life_test.c tests/oom_threadheap.c tests/oom_shim.c | build/san
	@$(CC) $(SANFLAGS) $(PTHREAD) -o $@ $^
build/san/spatial_hash$(EXE):      examples/spatial_hash.c   src/wb_hive.c | build/san
	@$(CC) $(SANFLAGS) -o $@ $^

build/san:
	@$(MKSAN)

# Comparison against the brain's own hive (read-only consumer, linked not copied).
# The skip is decided here, at parse time, instead of by `test -d` inside a recipe.
BRAIN ?= $(HOME)/wubuos/src/brain
ifeq ($(wildcard $(BRAIN)/include),)
compare_brain:
	@echo skip: no brain checkout at $(BRAIN) -- set BRAIN=/path/to/brain
else
compare_brain: tools/compare_brain.c src/wb_hive.c | build
	$(CC) $(CFLAGS) -I$(call WINPATH,$(BRAIN)/include) -o build/compare_brain$(EXE) tools/compare_brain.c src/wb_hive.c $(call WINPATH,$(BRAIN)/src/wubu_hive.c)
	$(RUN)$(call WINPATH,build/compare_brain$(EXE))
endif
