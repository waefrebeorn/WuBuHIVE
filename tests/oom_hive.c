/* oom_hive.c -- wb_hive + wb_tls compiled with allocation renamed to the injection hooks.
 * One TU, so no build-flag trickery and nothing else in the tree is affected. */
#include "oom_alloc.h"
#include "../src/wb_hive.c"
#include "../src/wb_tls.c"
