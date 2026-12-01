/*
 * skipspike.c -- spike: boolean skipfield vs jump-counting skipfield.
 *
 * Both walk the same synthetic block of N slots with the same erase pattern and
 * sum a payload byte per LIVE element. Nothing here is the hive; it is the two
 * iteration mechanisms in isolation, so the decision to rewrite wb_hive's eraser
 * (which is a real change: run lengths stored at both ends of a run, O(run)
 * erase) rests on a measurement instead of on an article.
 *
 *   boolean:        for i in 0..N: if (!skip[i]) visit(i)          -- one branch/slot
 *   jump-counting:  i = 0; while (i < N) { if (skip[i]) { i += skip[i]; continue; } visit(i); i++; }
 *                   where a run's first and last slots hold the run length
 *
 * Build: make skipspike
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define N 2048

static unsigned char payload[N];
static unsigned char skip_bool[N];    /* 1 = erased */
static unsigned char skip_jump[N];    /* 0 = live, k = jump k slots */

static double now_s(void) { return (double)clock() / (double)CLOCKS_PER_SEC; }

/* Build both skipfields from one deterministic erase pattern. */
static void build(int erased_permille) {
    unsigned long long r = 0x9E3779B97F4A7C15ull;
    memset(skip_bool, 0, N);
    memset(skip_jump, 0, N);
    int64_t want = (int64_t)N * erased_permille / 1000;  /* long is 32-bit on Windows */
    for (long k = 0; k < want; k++) {
        r ^= r << 13; r ^= r >> 7; r ^= r << 17;
        skip_bool[r % (unsigned long long)N] = 1;
    }
    /* jump-counting: walk runs, store the length at the first and last node */
    for (int i = 0; i < N;) {
        if (!skip_bool[i]) { i++; continue; }
        int j = i;
        while (j < N && skip_bool[j]) j++;
        int len = j - i;                       /* run [i, j) */
        if (len > 255) len = 255;              /* uint8 limit; real impl must split */
        skip_jump[i] = (unsigned char)len;
        skip_jump[j - 1] = (unsigned char)len;
        i = j;
    }
}

static unsigned long long scan_boolean(void) {
    unsigned long long s = 0;
    for (int i = 0; i < N; i++)
        if (!skip_bool[i]) s += payload[i];
    return s;
}

static unsigned long long scan_jump(void) {
    unsigned long long s = 0;
    int i = 0;
    while (i < N) {
        if (skip_jump[i]) { i += skip_jump[i]; continue; }
        s += payload[i];
        i++;
    }
    return s;
}

int main(void) {
    for (int i = 0; i < N; i++) payload[i] = (unsigned char)i;

    const int fracs[] = { 0, 250, 500, 750, 900 };
    const int REPS = 200000;
    printf("slots=%d, %d passes per sample, 8-byte payload\n", N, REPS);
    printf("%-12s %12s %12s %10s  %s\n", "erased", "boolean", "jump-count", "ratio", "live slots");
    for (size_t f = 0; f < sizeof fracs / sizeof *fracs; f++) {
        build(fracs[f]);
        int live = 0;
        for (int i = 0; i < N; i++) if (!skip_bool[i]) live++;

        /* Called through a volatile function pointer: without this the compiler
         * proves both scans pure over unchanging data, hoists them out of the
         * repeat loop, and reports 0.00 ns -- which is how this spike first lied. */
        static unsigned long long (*volatile vfn)(void);
        unsigned long long sink = 0;
        vfn = scan_boolean;
        double t0 = now_s();
        for (int r = 0; r < REPS; r++) sink += vfn();
        double tb = now_s() - t0;

        vfn = scan_jump;
        t0 = now_s();
        for (int r = 0; r < REPS; r++) sink += vfn();
        double tj = now_s() - t0;

        if (!live) { printf("%-12d %12s %12s %10s  (no live slots)\n", fracs[f], "-", "-", "-"); continue; }
        double nb = tb * 1e9 / ((double)REPS * live);
        double nj = tj * 1e9 / ((double)REPS * live);
        printf("%-12d %10.2f ns %10.2f ns %9.2fx  %d\n", fracs[f], nb, nj, nb / nj, live);
    }
    return (int)(payload[0] & 0);
}
