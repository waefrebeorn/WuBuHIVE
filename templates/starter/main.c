/*
 * main.c -- WuBuHIVE starter: the four things a project does with the hive.
 *
 *   1. a stable-address entity store
 *   2. churn: emit/drop in a loop, with a surplus of drops
 *   3. erase during a sweep, using drop_at (the O(1) form)
 *   4. clear_with, for elements that own memory
 *
 * Build: make      Run: ./starter
 */
#include "wb_hive.h"
#include "wb_frame.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* 1. the element owns a heap string -- so teardown must destruct, not just clear */
typedef struct {
    int   id;
    int   alive;
    char *name;
    float pos[2];
} entity;

static int g_next_id = 0;

/* strdup is POSIX, not C11: under -std=c11 it is not declared, the implicit
 * declaration returns int, and the truncated pointer segfaults. Six lines here
 * instead of a feature-test macro, because the library is strict C11. */
static char *dup_str(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

static void entity_dtor(void *elem) {
    entity *e = (entity *)elem;
    free(e->name);
    e->name = NULL;
}

static entity *spawn(wb_hive *h, const char *name) {
    entity *e = (entity *)wb_hive_emit(h);
    if (!e) return NULL;
    /* emit does NOT zero: a recycled slot still holds the previous tenant's bytes,
       so every field is written here. This is the #1 hive bug. */
    e->id = g_next_id++;
    e->alive = 1;
    e->name = dup_str(name);
    e->pos[0] = 0.0f;
    e->pos[1] = 0.0f;
    return e;
}

/* 3. sweep that drops the dead in place, without a second pass over pointers */
static size_t sweep(wb_hive *h) {
    size_t killed = 0;
    for (wb_hive_block *blk = h->head; blk; blk = blk->next)
        for (size_t s = 0; s < blk->cap; s++) {
            if (blk->skip[s]) continue;                       /* hole: nothing live here */
            entity *e = (entity *)(blk->elems + s * h->elem_size);
            if (!e->alive) { wb_hive_drop_at(h, blk, s); killed++; }
        }
    return killed;
}

static int count_cb(void *elem, void *user) {
    (void)elem;
    (*(size_t *)user)++;
    return 0;
}

int main(void) {
    wb_hive ents;
    if (wb_hive_init(&ents, sizeof(entity), 8) != 0) return 1;   /* 8 slots per block */

    /* 1. stable addresses: keep every pointer, then prove them after churn */
    entity *keeper = spawn(&ents, "keeper");

    /* 2. churn: 400 emits with 300 drops -- the freelist does the recycling */
    for (int i = 0; i < 400; i++) {
        entity *e = spawn(&ents, "temp");
        if (!e) return 1;
        wb_hive_drop(&ents, e);
    }
    printf("after churn: live=%zu capacity=%zu allocs=%zu reuses=%zu\n",
           wb_hive_live(&ents), wb_hive_capacity(&ents), ents.allocs, ents.reuses);

    /* the address handed out before the churn is still valid and still itself */
    printf("keeper survived churn: id=%d name=%s\n", keeper->id, keeper->name);

    /* 3. sweep: kill everything whose name is "temp" */
    size_t live = 0;
    wb_hive_foreach(&ents, count_cb, &live);
    entity *victim = spawn(&ents, "temp");
    victim->alive = 0;
    size_t killed = sweep(&ents);
    printf("sweep killed %zu, live now %zu\n", killed, wb_hive_live(&ents));
    printf("validate: %d (0 = every invariant holds)\n", wb_hive_validate(&ents));

    /* 4. teardown that frees the owned strings */
    wb_hive_clear_with(&ents, entity_dtor);
    printf("after clear_with: live=%zu empty=%d\n", wb_hive_live(&ents), wb_hive_empty(&ents));

    /* per-frame scratch: one reset, no frees */
    static char frame_buf[1 << 16];
    wb_frame f;
    wb_frame_init(&f, frame_buf, sizeof frame_buf);      /* caller owns the storage */
    int *a = (int *)wb_frame_alloc(&f, 64 * sizeof(int), 4);
    printf("frame scratch: %s\n", a ? "allocated" : "failed");
    wb_frame_reset(&f);                                  /* O(1) release of the whole frame */
    return 0;
}
