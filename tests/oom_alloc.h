/* oom_alloc.h -- rename the allocator for the module under test only.
 *
 * Including this before a module's source means every malloc/calloc/realloc/free inside that module resolves
 * to the hooks in oom_shim.c, which can make a chosen allocation fail. libc's own declarations are renamed by
 * the same macros, so the compiler still sees consistent prototypes. Nothing else in the build sees this
 * header; the gate is a separate TU that never links the real module.
 */
#ifndef WB_OOM_ALLOC_H
#define WB_OOM_ALLOC_H
#include <stddef.h>
void *t_malloc(size_t);
void *t_calloc(size_t, size_t);
void *t_realloc(void *, size_t);
void  t_free(void *);
#define malloc  t_malloc
#define calloc  t_calloc
#define realloc t_realloc
#define free    t_free
#endif
