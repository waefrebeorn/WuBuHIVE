/*
 * compare_brain.c -- the brain's wubu_hive vs canonical wb_hive, same workload.
 *
 * The brain carries its own hive (src/wubu_hive.c: void** slots, fixed 64/block, erase
 * by pointer). Canonical WuBuHIVE stores elements inline, so a hive of pointers is
 * exactly a wb_hive whose element is void* -- same semantics, one less indirection, and
 * a sorted block index instead of a linear scan to find a slot.
 *
 * Identical work for both:
 *   1. fill   N inserts/emits of caller-owned pointers
 *   2. iter   foreach over all live slots, summing the pointee
 *   3. churn  erase every even slot, then re-insert it
 *   4. drain  erase every remaining slot
 *
 * Build: make compare_brain   (links the brain's own wubu_hive.c read-only)
 */
#include "wb_hive.h"
#include "wubu_hive.h"

#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define N 100000

static int *payloads[N];
static void **slots[N];
static volatile unsigned long long sink;
static int stop_after;

static double now_s(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

static int sum_cb(void *ptr, void *user) {
    (void)user;
    if (ptr) sink += (unsigned long long)*(int *)ptr;
    return stop_after;
}

static void bench_brain(void) {
    wubu_hive_t h;
    if (wubu_hive_init(&h) != 0) { printf("brain init failed\n"); return; }
    stop_after = 0;

    double t0 = now_s();
    for (int i = 0; i < N; i++) wubu_hive_insert(&h, payloads[i]);
    double t_fill = now_s() - t0;

    t0 = now_s();
    (void)wubu_hive_foreach(&h, sum_cb, NULL);
    double t_iter = now_s() - t0;

    /* churn: erase-by-pointer is a scan in this implementation */
    t0 = now_s();
    for (int i = 0; i < N; i += 2) wubu_hive_erase(&h, payloads[i]);
    for (int i = 0; i < N; i += 2) wubu_hive_insert(&h, payloads[i]);
    double t_churn = now_s() - t0;

    t0 = now_s();
    for (int i = 1; i < N; i += 2) wubu_hive_erase(&h, payloads[i]);
    double t_drain = now_s() - t0;

    printf("brain  fill %7.1f  iter %6.1f  churn %9.1f  drain %9.1f  ns/op  (%zu live left)\n",
           t_fill * 1e9 / N, t_iter * 1e9 / N, t_churn * 1e9 / N, t_drain * 1e9 / N,
           wubu_hive_live(&h));
    wubu_hive_clear(&h);
}

static void bench_canon(void) {
    wb_hive h;
    if (wb_hive_init(&h, sizeof(void *), 64) != 0) { printf("canon init failed\n"); return; }
    stop_after = 0;

    double t0 = now_s();
    for (int i = 0; i < N; i++) {
        void **slot = (void **)wb_hive_emit(&h);
        *slot = payloads[i];
        slots[i] = slot;
    }
    double t_fill = now_s() - t0;

    t0 = now_s();
    (void)wb_hive_foreach(&h, sum_cb, NULL);
    double t_iter = now_s() - t0;

    t0 = now_s();
    for (int i = 0; i < N; i += 2) wb_hive_drop(&h, slots[i]);
    for (int i = 0; i < N; i += 2) {
        void **slot = (void **)wb_hive_emit(&h);
        *slot = payloads[i];
        slots[i] = slot;
    }
    double t_churn = now_s() - t0;

    t0 = now_s();
    for (int i = 1; i < N; i += 2) wb_hive_drop(&h, slots[i]);
    double t_drain = now_s() - t0;

    printf("canon  fill %7.1f  iter %6.1f  churn %9.1f  drain %9.1f  ns/op  (%zu live left)\n",
           t_fill * 1e9 / N, t_iter * 1e9 / N, t_churn * 1e9 / N, t_drain * 1e9 / N,
           wb_hive_live(&h));
    wb_hive_clear(&h);
}

int main(void) {
    for (int i = 0; i < N; i++) {
        payloads[i] = (int *)malloc(sizeof(int));
        if (!payloads[i]) return 1;
        *payloads[i] = i;
    }
    printf("%d slots, identical work, ns per slot-op\n", N);
    bench_brain();
    bench_canon();
    printf("sink=%llu (both traversals must agree)\n", sink);
    for (int i = 0; i < N; i++) free(payloads[i]);
    return 0;
}
