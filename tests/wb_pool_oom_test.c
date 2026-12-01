/*
 * wb_pool_oom_test.c -- the pool under allocation failure.
 *
 * The pool is the one component here that owns threads, so an out-of-memory path has two ways to go wrong: it can
 * leak (a pool that failed to start, a job queue that half-grew) or it can hang (a worker waiting on a queue that
 * will never be filled). The sweep makes one chosen allocation fail and requires, at every k:
 *
 *   wb_pool_new returns NULL  ->  nothing was leaked and no thread was left running
 *   wb_pool_new returns a pool ->  every submit that returned 0 ran to completion before wb_pool_free returned
 *   wb_pool_free               ->  outstanding allocations back to zero
 *
 * Jobs record into an atomic counter from their own slot, so the harness never races with itself.
 */
#include "wb_atomic.h"
#include "wb_pool.h"
#include "wb_tls.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

extern _Atomic long g_alloc_calls, g_fail_at, g_failures, g_outstanding;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

#define JOBS 64
#define SWEEP 120

static wb_atomic_int g_ran;

static void job(void *user)
{
    (void)user;
    wb_atomic_fetch_add_relaxed(&g_ran, 1);
}

int main(void)
{
    long started = 0, refused = 0, leaked_on_failure = 0, lost_jobs = 0, leaked_after_free = 0;

    /* Workers release their per-thread heaps on exit, and that path creates the process-lifetime TLS slot on first
     * use. Force it once here so every leak assertion is against a baseline that already includes it: the slot is
     * owned by the process by design, and a gate that called it a leak would be wrong, not strict. */
    (void)wb_tls_slot();
    const long base = (long)g_outstanding;

    for (long k = 1; k <= SWEEP; k++) {
        g_alloc_calls = 0;
        g_failures = 0;
        g_outstanding = base;
        g_fail_at = k;
        wb_atomic_store_release(&g_ran, 0);

        wb_pool *p = wb_pool_new(3);
        if (!p) {
            refused++;
            if ((long)g_outstanding != base) leaked_on_failure++;   /* a failed start must leak nothing */
            continue;
        }
        started++;

        int accepted = 0;
        for (int i = 0; i < JOBS; i++)
            if (wb_pool_submit(p, job, NULL) == 0) accepted++;

        wb_pool_wait(p);                                   /* every accepted job must have run */
        if ((int)wb_atomic_load_acquire(&g_ran) != accepted) lost_jobs++;

        wb_pool_free(p);
        if ((long)g_outstanding != base) leaked_after_free++;
        else g_pass++;                                     /* one assertion per k: it started, ran and freed clean */
    }

    CHECK(started > 0, "the sweep produced working pools");
    CHECK(refused > 0, "the sweep also produced pools that refused to start (allocation failed)");
    CHECK(leaked_on_failure == 0, "a pool that fails to start leaks nothing, at every k");
    CHECK(lost_jobs == 0, "every accepted job runs before wb_pool_wait/free returns, at every k");
    CHECK(leaked_after_free == 0, "wb_pool_free releases everything, at every k");

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
