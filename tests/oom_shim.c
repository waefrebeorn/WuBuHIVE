/*
 * oom_shim.c -- allocation hooks for the fault-injection gate.
 *
 * Compiled WITHOUT -Dmalloc=..., so these are the only functions that reach the real allocator. The module
 * under test is compiled with malloc/calloc/realloc/free renamed to t_malloc/t_calloc/t_realloc/t_free, so
 * every allocation it makes is counted and one chosen allocation can be made to fail.
 *
 * Failure is injected by ordinal, not by size: "fail the k-th allocation" makes the sweep deterministic and
 * reproducible from the printed k alone.
 */
#include <stddef.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

/* Atomics, not plain longs: the pool and thread-heap gates call these hooks from several threads at once, and a
 * racy counter made "outstanding" wander (the same run reported 1, 2 and 27) -- which the gate reported as a leak
 * that was really its own arithmetic. */
_Atomic long g_alloc_calls;      /* every t_* call so far, reset by the harness */
_Atomic long g_fail_at;          /* fail when g_alloc_calls reaches this ordinal; 0 = never */
_Atomic long g_fail_from;        /* fail every allocation from this ordinal onward; 0 = never (persistent mode) */
_Atomic long g_failures;         /* how many times a failure was actually injected */
_Atomic long g_outstanding;      /* successful allocations minus frees: nonzero after a teardown is a leak */

/* Optional leak dump: with WB_OOM_DUMP=1 a gate can ask where the surviving allocations came from by size. A bare
 * "outstanding=13" says nothing; "13 live: 4x128, 4x16, 4x56" points straight at a hive block that was never cleared. */
#define WB_OOM_LIVE_MAX 16384
static struct { void *p; size_t n; } g_live[WB_OOM_LIVE_MAX];
static long g_live_n;
static atomic_flag g_live_lock = ATOMIC_FLAG_INIT;

static void live_note(void *p, size_t n) {
    while (atomic_flag_test_and_set(&g_live_lock)) { }
    if (g_live_n < WB_OOM_LIVE_MAX) { g_live[g_live_n].p = p; g_live[g_live_n].n = n; g_live_n++; }
    atomic_flag_clear(&g_live_lock);
}
static long live_find(void *p) {
    if (!p) return -1;
    while (atomic_flag_test_and_set(&g_live_lock)) { }
    long found = -1;
    for (long i = 0; i < g_live_n; i++) if (g_live[i].p == p) { found = i; break; }
    atomic_flag_clear(&g_live_lock);
    return found;
}
static void live_remove_at(long idx) {
    if (idx < 0) return;
    while (atomic_flag_test_and_set(&g_live_lock)) { }
    if (idx < g_live_n) { g_live[idx] = g_live[g_live_n - 1]; g_live_n--; }
    atomic_flag_clear(&g_live_lock);
}
static void live_forget(void *p) {
    if (!p) return;
    while (atomic_flag_test_and_set(&g_live_lock)) { }
    for (long i = 0; i < g_live_n; i++)
        if (g_live[i].p == p) { g_live[i] = g_live[g_live_n - 1]; g_live_n--; break; }
    atomic_flag_clear(&g_live_lock);
}

void wb_oom_dump_leaks(const char *where) {
    const char *on = getenv("WB_OOM_DUMP");
    if (!on || on[0] == '0') return;
    fprintf(stderr, "[oom] %s: %ld live allocation(s)\n", where, g_live_n);
    for (long i = 0; i < g_live_n; i++)
        fprintf(stderr, "[oom]   %p  %zu bytes\n", g_live[i].p, g_live[i].n);
    fflush(stderr);
}

static int should_fail(void)
{
    long n  = atomic_fetch_add(&g_alloc_calls, 1) + 1;
    long at = atomic_load(&g_fail_at);
    if (at > 0 && n == at) { atomic_fetch_add(&g_failures, 1); return 1; }
    /* Persistent mode: every allocation from g_fail_from on fails. A one-shot failure can always be survived by
     * retrying once, so a retry loop's termination cannot be tested with it. */
    long from = atomic_load(&g_fail_from);
    if (from > 0 && n >= from) { atomic_fetch_add(&g_failures, 1); return 1; }
    return 0;
}

void *t_malloc(size_t n)
{
    if (should_fail()) return NULL;
    void *p = malloc(n);
    if (p) { atomic_fetch_add(&g_outstanding, 1); live_note(p, n); }
    return p;
}

void *t_calloc(size_t n, size_t sz)
{
    if (should_fail()) return NULL;
    void *p = calloc(n, sz);
    if (p) { atomic_fetch_add(&g_outstanding, 1); live_note(p, n); }
    return p;
}

void *t_realloc(void *p, size_t n)
{
    if (should_fail()) return NULL;
    /* Find the old entry BEFORE realloc: afterwards the old pointer is dead, and comparing it is exactly the
     * use-after-free this bookkeeping exists to catch. */
    long idx = live_find(p);
    void *q = realloc(p, n);
    if (q) {
        if (!p) atomic_fetch_add(&g_outstanding, 1);        /* realloc(NULL, n) is an allocation */
        live_remove_at(idx);
        live_note(q, n);
    }
    return q;
}

void t_free(void *p)
{
    if (p) { atomic_fetch_sub(&g_outstanding, 1); live_forget(p); }
    free(p);
}
