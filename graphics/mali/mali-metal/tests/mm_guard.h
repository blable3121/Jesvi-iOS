/* SPDX-License-Identifier: MIT */
/* tests/test_guard.c: a slow GPU over a backend's ops that checks that no queued chain's memory changes or goes. */
#ifndef MM_GUARD_H
#define MM_GUARD_H
#include <stdint.h>

#include "mali_metal.h"

struct mm_guard_stats {
   uint64_t submits, ran, waits, creates, frees, ranges, ranges_dropped, missing, deepest;
   uint64_t freed_in_flight;     /* a buffer a queued chain names freed (or gone by the time it ran) */
   uint64_t rewritten_in_flight; /* a descriptor's bytes changed between the submit and the run */
   uint64_t scribbled;           /* job headers the guard changed (mm_guard_scribble) */
   uint64_t failed_creates;      /* bo_new calls the guard refused (mm_guard_fail_creates) */
   char first[256];              /* the first violation */
};

/* Each submission runs on the guard's thread, in order, delay_min_us..delay_max_us after the one before. */
void mm_guard_install(struct mm_gpu *gpu, unsigned delay_min_us, unsigned delay_max_us);
/* Every `every`-th bo_new of a buffer whose name starts with `prefix` fails (0: none), as CREATE_BO does when the
 * kernel is out of memory. */
void mm_guard_fail_creates(unsigned every, const char *prefix);
/* The first job header of every `every`-th submission changed as it runs (another writer's stand-in; 0: none). */
void mm_guard_scribble(unsigned every);
void mm_guard_stats(struct mm_guard_stats *out);
/* Waits for what is queued, then gives the backend its ops back. */
void mm_guard_remove(void);
#endif
