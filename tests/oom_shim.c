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
#include <stdlib.h>

long g_alloc_calls;      /* every t_* call so far, reset by the harness */
long g_fail_at;          /* fail when g_alloc_calls reaches this ordinal; 0 = never */
long g_failures;         /* how many times a failure was actually injected */
long g_outstanding;      /* successful allocations minus frees: nonzero after a teardown is a leak */

static int should_fail(void)
{
    g_alloc_calls++;
    if (g_fail_at > 0 && g_alloc_calls == g_fail_at) { g_failures++; return 1; }
    return 0;
}

void *t_malloc(size_t n)
{
    if (should_fail()) return NULL;
    void *p = malloc(n);
    if (p) g_outstanding++;
    return p;
}

void *t_calloc(size_t n, size_t sz)
{
    if (should_fail()) return NULL;
    void *p = calloc(n, sz);
    if (p) g_outstanding++;
    return p;
}

void *t_realloc(void *p, size_t n)
{
    if (should_fail()) return NULL;
    void *q = realloc(p, n);
    if (q && !p) g_outstanding++;      /* realloc(NULL, n) is an allocation */
    return q;
}

void t_free(void *p)
{
    if (p) g_outstanding--;
    free(p);
}
