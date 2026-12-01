/*
 * wb_tls.c -- thread-local pointer slots, portably. See wb_tls.h.
 */
#include "wb_tls.h"

#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>

struct wb_tls { DWORD idx; };

wb_tls *wb_tls_new(void) {
    DWORD idx = TlsAlloc();
    if (idx == TLS_OUT_OF_INDEXES) return NULL;
    wb_tls *t = (wb_tls *)malloc(sizeof *t);
    if (!t) { TlsFree(idx); return NULL; }
    t->idx = idx;
    return t;
}

void wb_tls_destroy(wb_tls *t) {
    if (!t) return;
    TlsFree(t->idx);
    free(t);
}

void *wb_tls_get(wb_tls *t) { return t ? TlsGetValue(t->idx) : NULL; }
void  wb_tls_set(wb_tls *t, void *p) { if (t) TlsSetValue(t->idx, p); }

/* InitOnceExecuteOnce is Vista+, which is the floor for anything built today;
 * it removes the hand-rolled interlocked spin this replaced. */
static INIT_ONCE   wb_tls_once = INIT_ONCE_STATIC_INIT;
static wb_tls     *wb_tls_singleton;

/* Returning FALSE tells InitOnceExecuteOnce the callback failed: the once-initialiser is NOT latched, and the next
 * caller runs it again. Returning TRUE unconditionally (as this did) latched a permanent NULL -- one allocation
 * failure, anywhere in the process, would disable per-thread heaps for the rest of the run even after memory came
 * back. */
static BOOL CALLBACK wb_tls_init_once(PINIT_ONCE once, PVOID param, PVOID *ctx) {
    (void)once; (void)param; (void)ctx;
    wb_tls_singleton = wb_tls_new();
    return wb_tls_singleton != NULL;
}

wb_tls *wb_tls_slot(void) {
    InitOnceExecuteOnce(&wb_tls_once, wb_tls_init_once, NULL, NULL);
    return wb_tls_singleton;
}

#else /* POSIX */
#include <pthread.h>
#include <stdatomic.h>

struct wb_tls { pthread_key_t key; };

wb_tls *wb_tls_new(void) {
    wb_tls *t = (wb_tls *)malloc(sizeof *t);
    if (!t) return NULL;
    if (pthread_key_create(&t->key, NULL) != 0) { free(t); return NULL; }
    return t;
}

void wb_tls_destroy(wb_tls *t) {
    if (!t) return;
    pthread_key_delete(t->key);
    free(t);
}

void *wb_tls_get(wb_tls *t) { return t ? pthread_getspecific(t->key) : NULL; }
void  wb_tls_set(wb_tls *t, void *p) { if (t) pthread_setspecific(t->key, p); }

/* pthread_once latches its initialiser: if the first call happens while malloc is failing, the process is stuck with
 * a NULL slot forever, exactly like the Windows branch used to be. This is the same contract with a retryable init:
 * an atomic fast path once the slot exists, a mutex only while creating it (or after a failure). */
static _Atomic(wb_tls *) wb_tls_singleton;
static pthread_mutex_t   wb_tls_m = PTHREAD_MUTEX_INITIALIZER;

wb_tls *wb_tls_slot(void) {
    wb_tls *s = atomic_load_explicit(&wb_tls_singleton, memory_order_acquire);
    if (s) return s;
    pthread_mutex_lock(&wb_tls_m);
    s = atomic_load_explicit(&wb_tls_singleton, memory_order_relaxed);
    if (!s) {
        s = wb_tls_new();
        if (s) atomic_store_explicit(&wb_tls_singleton, s, memory_order_release);
    }
    pthread_mutex_unlock(&wb_tls_m);
    return s;
}

#endif
