/*
 * wb_pool_map_oom_test.c -- what wb_pool_map does when an allocation fails mid-panel.
 *
 * wb_pool_map waits for a recycled job record when the queue cannot hand one out. That is the right backpressure when
 * jobs are in flight: a worker will drop its record and wake the producer. It is the wrong thing to do when *nothing*
 * is in flight -- there is no worker to recycle anything, so the wait has no waker and the panel hangs forever.
 *
 * The queue is not fixed capacity (the hive grows), so the only way to reach that branch is an allocation failure:
 * exactly the scenario the OOM shim exists for. This gate fails at the first allocation the map attempt makes, with a
 * watchdog, because "the gate hung" must be reported as a failure by the gate rather than by CI's timeout.
 */
#include "wb_pool.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

extern _Atomic long g_alloc_calls, g_fail_at, g_fail_from, g_failures, g_outstanding;

/* More chunks than one queue block holds, so enqueueing MUST grow the hive and therefore MUST allocate: a scenario
 * that fits in the first block never reaches the allocation-failure path at all (the first draft of this gate used 32
 * chunks, injected a failure that never happened, and passed against a mutant that dropped two thirds of the panel). */
enum { N_SLOTS = (int)WB_POOL_JOBS_CAP + 32, N_ELEMS = N_SLOTS * 100, WORKERS = 2, WATCHDOG_SECONDS = 3 };

static _Atomic int g_done;
static _Atomic int g_ran[N_SLOTS];

static void chunk(int start, int end, int slot, void *user) {
    (void)start; (void)end; (void)user;
    if (slot >= 0 && slot < N_SLOTS) atomic_store(&g_ran[slot], 1);
}

static int ran_slots(void) {
    int n = 0;
    for (int i = 0; i < N_SLOTS; i++) if (atomic_load(&g_ran[i])) n++;
    return n;
}

static void *watchdog(void *arg) {
    (void)arg;
    struct timespec ts = { WATCHDOG_SECONDS, 0 };
    nanosleep(&ts, NULL);
    if (!atomic_load(&g_done)) {
        printf("FAIL: wb_pool_map never returned after an allocation failure with no jobs in flight "
               "(no waker exists, so the wait is a deadlock) -- %d of %d chunks ran\n",
               (int)0, N_SLOTS);
        fflush(stdout);
        _Exit(2);
    }
    return NULL;
}

int main(void) {
    int pass = 0, fail = 0;
#define CHECK(c, m) do { if (c) pass++; else { fail++; printf("FAIL: %s (line %d)\n", (m), __LINE__); } } while (0)

    wb_pool *p = wb_pool_new(WORKERS);
    CHECK(p != NULL, "the pool starts");
    if (!p) { printf("%d checks, %d failed\n", pass, fail); return 1; }

    pthread_t wd;
    if (pthread_create(&wd, NULL, watchdog, NULL) == 0) pthread_detach(wd);

    /* The very first allocation the map attempt makes fails. Nothing is queued yet, so no worker can free a record. */
    g_fail_at = g_alloc_calls + 1;
    int rc = wb_pool_map(p, chunk, N_ELEMS, N_SLOTS, NULL);
    g_fail_at = 0;
    atomic_store(&g_done, 1);

    CHECK((long)atomic_load(&g_failures) >= 1, "the injected allocation really failed (an unused injection proves nothing)");
    CHECK(rc == 0, "map reports completion, not an early stop");

    int ran = 0;
    for (int i = 0; i < N_SLOTS; i++) if (atomic_load(&g_ran[i])) ran++;
    CHECK(ran == N_SLOTS, "every chunk still ran: a failed allocation must not silently drop part of the panel");

    /* Phase 2: the allocation never succeeds again. The retry budget has to end the attempt. If it did not, the
     * watchdog fires -- which is the only way to tell "retries terminate" from "retries spin forever". */
    for (int i = 0; i < N_SLOTS; i++) atomic_store(&g_ran[i], 0);
    atomic_store(&g_done, 0);
    /* A fresh pool: the one above has a freelist full of recycled records, and recycling is exactly what makes a
     * permanent allocation failure survivable. The queue allocates its first record lazily, so on a new pool the
     * very first enqueue needs an allocation, fails, and finds no job in flight to wait for. */
    wb_pool *p2 = wb_pool_new(WORKERS);
    CHECK(p2 != NULL, "a second pool starts for the permanent-failure phase");
    if (p2) {
        g_fail_from = g_alloc_calls + 1;
        int rc2 = wb_pool_map(p2, chunk, N_ELEMS, N_SLOTS, NULL);
        g_fail_from = 0;
        atomic_store(&g_done, 1);
        CHECK(rc2 == -1, "under a permanent allocation failure, map reports -1 instead of waiting or claiming success");
        CHECK(ran_slots() == 0, "and it ran nothing rather than half a panel behind a success return");
        wb_pool_free(p2);
    }

    wb_pool_free(p);
    printf("%d checks, %d failed\n", pass, fail);
    return fail ? 1 : 0;
}
