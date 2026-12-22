/* SPDX-License-Identifier: MIT */
/*
 * mm_isolate: one piece of work in a process of its own, so that a compiler that dies on one function (an assertion
 * of the host Mesa, a fault) costs that function and not the run. mm-pipelines' MM_PIPELINES_ISOLATE=1 (pipelines.c,
 * make_kernels) makes each kernel so; tests/isolate_test.c is its host test.
 *
 * WORK runs in a child (fork). It returns 0 when it made what it was asked to, or 1 when it did not; then it writes
 * why into WHY (the parent's buffer is the child's copy: the reason comes back through a pipe). Everything the child
 * writes to stderr goes into the same pipe. The parent gets:
 *   MM_ISOLATE_MADE     WORK returned 0
 *   MM_ISOLATE_NOT      WORK returned 1; WHY is its reason
 *   MM_ISOLATE_DIED     the child was killed by a signal (abort, a fault, SECONDS run out: SIGALRM) or exited with
 *                       another status; WHY is "the compiler died: " and the child's assertion line when it printed
 *                       one ("Assertion failed: ...", "... UNREACHABLE ..."), else the signal
 *   MM_ISOLATE_ERROR    no child could be made (fork or pipe failed); WHY says which
 * stdout is flushed before the fork and the child leaves with _exit, so nothing buffered is written twice.
 */
#ifndef MM_ISOLATE_H
#define MM_ISOLATE_H

#include <stddef.h>

enum mm_isolate_result { MM_ISOLATE_MADE, MM_ISOLATE_NOT, MM_ISOLATE_DIED, MM_ISOLATE_ERROR };

typedef int (*mm_isolate_work)(void *arg, char *why, size_t size);

enum mm_isolate_result mm_isolate(mm_isolate_work work, void *arg, unsigned seconds, char *why, size_t size);

/* the line of TEXT that says why a child died: the first assertion or UNREACHABLE line, else NULL (length in *len) */
const char *mm_isolate_death_line(const char *text, size_t *len);

#endif
