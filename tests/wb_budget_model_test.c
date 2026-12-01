/*
 * wb_budget_model_test.c -- named budgets against an arithmetic model.
 *
 * wb_budget is the cheapest regression test in the tree: it turns "a bit over" into a red build. That
 * makes its own rules load-bearing, and they are all arithmetic, so they can be checked exactly against
 * a reference model rather than with a handful of examples:
 *
 *   used  += charge, and refund CLAMPS at zero (never wraps to SIZE_MAX, which would make a budget
 *           permanently over and block every later frame)
 *   peak   = the high-water mark; reset does NOT lower it (it is history, not state)
 *   over   = sticky within an epoch once used > limit; reset starts a new epoch
 *   limit  = 0 means unlimited, so used can exceed it forever without ever being over
 *   unknown names and NULL sets are safe no-ops, not crashes
 *
 * A deterministic pseudo-random op stream drives both the real budget and the model; every field is
 * compared after every op. Same generator and same seed every run, so a failure is reproducible.
 */
#include "wb_budget.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

static int g_pass = 0, g_fail = 0;
#define CHECK(cond, msg) do { if (cond) g_pass++; else { g_fail++; \
    printf("FAIL: %s (line %d)\n", (msg), __LINE__); } } while (0)

/* xorshift32: deterministic, no library, no seed() surprises across platforms */
static uint32_t g_rng = 0x9E3779B9u;
static uint32_t next_u32(void)
{
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return g_rng = x;
}
static uint32_t next_below(uint32_t n) { return n ? next_u32() % n : 0; }

typedef struct { size_t used, peak; int over; size_t limit; } ref_budget;

static void ref_charge(ref_budget *r, size_t bytes)
{
    r->used += bytes;
    if (r->used > r->peak) r->peak = r->used;
    if (r->limit && r->used > r->limit) r->over = 1;
}
static void ref_refund(ref_budget *r, size_t bytes)
{
    r->used = bytes > r->used ? 0 : r->used - bytes;
}
static void ref_reset(ref_budget *r) { r->used = 0; r->over = 0; }

int main(void)
{
    wb_budget_set set;
    wb_budget_init(&set);

    /* --- declaration rules --- */
    wb_budget *frame = wb_budget_add(&set, "frame", 4096);
    wb_budget *audio = wb_budget_add(&set, "audio", 1024);
    wb_budget *scratch = wb_budget_add(&set, "scratch", 0);      /* 0 = unlimited */
    CHECK(frame && audio && scratch, "three named budgets are declared");
    CHECK(wb_budget_add(&set, "frame", 999) == frame, "re-adding a name returns the same budget");
    CHECK(frame->limit == 4096, "and does not overwrite its limit");
    CHECK(set.n == 3, "re-adding does not consume a table slot");
    CHECK(wb_budget_find(&set, "nope") == NULL, "an unknown name is not found");

    /* --- refund clamps instead of wrapping (a wrap makes a budget permanently over) --- */
    wb_budget_charge(&set, "frame", 100);
    wb_budget_refund(&set, "frame", 300);
    CHECK(wb_budget_used(&set, "frame") == 0, "an over-refund clamps used at zero, never wraps");
    CHECK(wb_budget_over(&set, "frame") == 0, "and a clamped refund does not set over");

    /* --- peak is history; reset does not rewrite it --- */
    wb_budget_charge(&set, "frame", 2000);
    wb_budget_refund(&set, "frame", 2000);
    CHECK(wb_budget_used(&set, "frame") == 0, "used returns to zero");
    CHECK(wb_budget_peak(&set, "frame") == 2000, "peak keeps the high-water mark after a refund");
    wb_budget_reset(&set, "frame");
    CHECK(wb_budget_peak(&set, "frame") == 2000, "peak survives reset");

    /* --- over is sticky inside an epoch and cleared by reset --- */
    wb_budget_charge(&set, "audio", 2000);                       /* limit 1024 */
    CHECK(wb_budget_over(&set, "audio") == 1, "crossing the limit sets over");
    CHECK(wb_budget_ok(&set, "audio") == 0, "ok() agrees with over()");
    CHECK(wb_budget_any_over(&set) == 1, "any_over sees it");
    wb_budget_refund(&set, "audio", 2000);
    CHECK(wb_budget_used(&set, "audio") == 0, "the charge is refunded");
    CHECK(wb_budget_over(&set, "audio") == 1, "over stays set for the rest of the epoch");
    wb_budget_reset(&set, "audio");
    CHECK(wb_budget_over(&set, "audio") == 0, "reset clears over (new epoch)");
    CHECK(wb_budget_any_over(&set) == 0, "and the build gate clears with it");

    /* --- limit 0 is unlimited --- */
    wb_budget_charge(&set, "scratch", 1u << 20);
    CHECK(wb_budget_over(&set, "scratch") == 0, "an unlimited budget never goes over");
    wb_budget_refund(&set, "scratch", 1u << 20);

    /* --- unknown names and NULL sets are no-ops --- */
    wb_budget_charge(&set, "ghost", 100);
    wb_budget_refund(&set, "ghost", 100);
    wb_budget_reset(&set, "ghost");
    CHECK(wb_budget_used(&set, "ghost") == 0, "charging an unknown name is a no-op");
    CHECK(wb_budget_ok(&set, "ghost") == 1, "an unknown name counts as ok");
    CHECK(wb_budget_over(&set, "ghost") == 0, "an unknown name is never over");
    CHECK(wb_budget_used(NULL, "frame") == 0, "a NULL set reports used 0");
    CHECK(wb_budget_ok(NULL, "frame") == 1, "a NULL set is ok");
    wb_budget_charge(NULL, "frame", 100);
    wb_budget_reset(NULL, "frame");
    CHECK(wb_budget_add(NULL, "x", 1) == NULL, "adding to a NULL set returns NULL");
    CHECK(set.n == 3, "no-op paths did not touch the table");

    /* --- table exhaustion is a refusal, not an overflow --- */
    {
        wb_budget_set full;
        wb_budget_init(&full);
        static char names[WB_BUDGET_MAX + 4][8];
        int added = 0;
        for (int i = 0; i < WB_BUDGET_MAX + 4; i++) {
            names[i][0] = 'b'; names[i][1] = (char)('0' + i / 10); names[i][2] = (char)('0' + i % 10);
            names[i][3] = 0;
            if (wb_budget_add(&full, names[i], 100)) added++;
        }
        CHECK(added == WB_BUDGET_MAX, "the table takes exactly WB_BUDGET_MAX budgets");
        CHECK(wb_budget_add(&full, "overflow", 100) == NULL, "the next declaration is refused");
        CHECK(wb_budget_find(&full, "overflow") == NULL, "and is not half-inserted");
    }

    /* --- differential: 2000 ops against the model, four fields each --- */
    wb_budget_set d;
    wb_budget_init(&d);
    static const size_t limits[3] = { 0, 512, 2048 };
    static const char *const dnames[3] = { "zero", "small", "large" };
    ref_budget ref[3];
    for (int i = 0; i < 3; i++) {
        wb_budget_add(&d, dnames[i], limits[i]);
        ref[i].used = ref[i].peak = 0; ref[i].over = 0; ref[i].limit = limits[i];
    }

    for (int op = 0; op < 2000; op++) {
        uint32_t pick = next_below(3);
        uint32_t kind = next_below(100);
        if (kind < 60) {
            size_t bytes = next_below(700);
            wb_budget_charge(&d, dnames[pick], bytes);
            ref_charge(&ref[pick], bytes);
        } else if (kind < 85) {
            size_t bytes = next_below(500);
            wb_budget_refund(&d, dnames[pick], bytes);
            ref_refund(&ref[pick], bytes);
        } else {
            wb_budget_reset(&d, dnames[pick]);
            ref_reset(&ref[pick]);
        }
        int opbad = 0;
        for (int i = 0; i < 3; i++) {
            if (wb_budget_used(&d, dnames[i]) != ref[i].used) opbad = 1;
            if (wb_budget_peak(&d, dnames[i]) != ref[i].peak) opbad = 1;
            if (wb_budget_over(&d, dnames[i]) != ref[i].over) opbad = 1;
            if (wb_budget_ok(&d, dnames[i]) != !ref[i].over) opbad = 1;
        }
        if (opbad) { g_fail++; printf("FAIL: model divergence at op %d\n", op); break; }
        g_pass++;   /* one assertion per op: used, peak, over and ok agree on all three budgets */
    }
    CHECK(wb_budget_any_over(&d) == (ref[0].over || ref[1].over || ref[2].over),
          "any_over is exactly the OR of the three budgets' over flags");

    printf("%d checks, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
