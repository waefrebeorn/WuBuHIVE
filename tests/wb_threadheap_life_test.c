/*
 * wb_threadheap_life_test.c -- per-thread heaps must die with their threads, and the pool must not strand them.
 *
 * Two bugs are pinned here. First, nothing released a thread heap: a process that churns threads collected one block
 * per thread for its whole life. Second, once the release existed, the pool worker left through an early `return
 * NULL` and skipped it, so a destroyed pool still stranded one heap per worker.
 *
 * Nothing below states an expected number of bytes or jobs. The byte expectations are accumulated by the same loop
 * that performs the allocations, compared against the heap's own accounting tag by tag, and the job count is
 * whatever the pool accepted. A gate whose expected value is hand-computed is a gate that agrees with its author's
 * arithmetic instead of with the code.
 */
#include "wb_pool.h"
#include "wb_tagheap.h"
#include "wb_tls.h"

#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

void wb_oom_dump_leaks(const char *where);

extern _Atomic long g_alloc_calls, g_fail_at, g_failures, g_outstanding;

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

enum { THREAD_COUNT = 12, OPS_PER_THREAD = 8, TAG_SPREAD = 3 };
static const size_t BASE_BYTES = 16;      /* smallest request; each op asks for one more byte than the last */

static wb_tagheap *g_heaps[THREAD_COUNT];
static int        g_ok[THREAD_COUNT];
static atomic_int g_ready;
static atomic_int g_release;
static atomic_int g_jobs_ran;

/* The model: what each tag's `used` must be after this thread's allocations. Same loop that allocates. */
static void *thread_body(void *arg) {
    unsigned id = (unsigned)(size_t)arg;
    wb_tagheap *h = wb_tagheap_thread();
    if (!h) return NULL;
    g_heaps[id] = h;

    size_t expect[WB_TAGHEAP_MAX_TAGS] = {0};
    void  *p[OPS_PER_THREAD];
    int ok = 1;

    if (wb_tagheap_thread() != h) ok = 0;                 /* the same thread always sees the same heap */
    for (int i = 0; i < OPS_PER_THREAD; i++) {
        uint32_t tag   = (uint32_t)(i % TAG_SPREAD);
        size_t   bytes = BASE_BYTES + (size_t)i;
        p[i] = wb_tagheap_thread_alloc(tag, bytes, sizeof(void *));
        if (!p[i]) { ok = 0; break; }
        for (int j = 0; j < i; j++) if (p[j] == p[i]) ok = 0;
        memset(p[i], 0xAB, bytes);
        expect[tag] += bytes;
    }
    if (ok) {
        for (uint32_t tag = 0; tag < WB_TAGHEAP_MAX_TAGS; tag++)
            if (wb_tagheap_used(h, tag) != expect[tag]) { ok = 0; break; }
    }
    g_ok[id] = ok;

    atomic_fetch_add(&g_ready, 1);
    while (!atomic_load(&g_release)) sched_yield();        /* hold the heap so "distinct" means something */
    wb_tagheap_thread_free();
    return NULL;
}

static void job_fn(void *user) {
    (void)user;
    void *p = wb_tagheap_thread_alloc(0, 32, sizeof(void *));
    if (p) { memset(p, 1, 32); atomic_fetch_add(&g_jobs_ran, 1); }
}

int main(void) {
    g_fail_at = 0;
    g_failures = 0;
    g_alloc_calls = 0;
    g_outstanding = 0;

    /* What does the process-lifetime TLS slot cost? Measure it, do not assume: that number is the baseline every
     * leak assertion below is compared against. */
    (void)wb_tls_slot();
    const long slot_cost = (long)g_outstanding;

    wb_tagheap *first = wb_tagheap_thread();
    CHECK(first != NULL, "the main thread gets a heap");
    wb_tagheap_thread_free();
    const long base = (long)g_outstanding;
    CHECK(base == slot_cost, "after releasing a heap, only the process-lifetime TLS slot remains");

    /* 1. every thread allocates, holds, then releases its own heap */
    atomic_store(&g_ready, 0);
    atomic_store(&g_release, 0);
    pthread_t t[THREAD_COUNT];
    int started = 0;
    for (int i = 0; i < THREAD_COUNT; i++) started += (pthread_create(&t[i], NULL, thread_body, (void *)(size_t)i) == 0);

    while (atomic_load(&g_ready) < started) sched_yield();  /* every heap alive at the same time */

    int ok = 0, distinct = 0;
    for (int i = 0; i < started; i++) if (g_ok[i]) ok++;
    for (int i = 0; i < started; i++) {
        int uniq = 1;
        for (int j = 0; j < i; j++) if (g_heaps[i] == g_heaps[j]) uniq = 0;
        if (uniq) distinct++;
    }
    CHECK(ok == started, "every worker's own accounting matched the model built from its allocation loop");
    CHECK(distinct == started, "concurrently live threads hold distinct heaps");

    atomic_store(&g_release, 1);
    for (int i = 0; i < started; i++) pthread_join(t[i], NULL);
    CHECK((long)g_outstanding == base, "thread heaps are released with their threads: nothing outlives its thread");

    /* 2. a heap obtained after all that is fresh, not a resurrected one */
    wb_tagheap *again = wb_tagheap_thread();
    CHECK(again != NULL, "a later thread still gets a heap");
    int empty = 1;
    for (uint32_t tag = 0; tag < WB_TAGHEAP_MAX_TAGS; tag++) if (wb_tagheap_used(again, tag) != 0) empty = 0;
    CHECK(empty, "and it starts empty rather than reusing another thread's accounting");
    CHECK(wb_tagheap_thread_alloc(1, 64, sizeof(void *)) != NULL, "that heap serves allocations");
    wb_tagheap_thread_free();
    CHECK((long)g_outstanding == base, "and releasing it returns the count to the baseline");

    /* 3. pool workers: jobs allocate from worker heaps, and wb_pool_free must leave nothing behind */
    wb_pool *pool = wb_pool_new(4);
    CHECK(pool != NULL, "the pool starts");
    if (pool) {
        int accepted = 0;
        for (int i = 0; i < THREAD_COUNT * 4; i++) if (wb_pool_submit(pool, job_fn, NULL) == 0) accepted++;
        CHECK(accepted > 0, "the pool accepts work");
        wb_pool_wait(pool);
        CHECK((int)g_jobs_ran == accepted, "every accepted job ran exactly once");
        wb_pool_free(pool);
        wb_oom_dump_leaks("after pool_free");
        CHECK((long)g_outstanding == base, "pool workers release their thread heaps on shutdown");
    }

    /* 4. the main thread's heap still works afterwards */
    wb_tagheap *mh = wb_tagheap_thread();
    CHECK(mh != NULL && wb_tagheap_thread_alloc(2, 8, sizeof(void *)) != NULL, "the main thread still allocates");
    wb_tagheap_thread_free();
    CHECK((long)g_outstanding == base, "final count is back to the baseline: nothing anywhere survived teardown");

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
