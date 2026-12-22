/* SPDX-License-Identifier: MIT */
/* Host test of mmtest/isolate.c (tools/mm-isolate-test.sh): made, refused, an assertion, a fault, a hang, a flood */
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "../mmtest/isolate.h"

static int fails;

static void
expect(int ok, const char *what, const char *why)
{
   if (!ok) {
      printf("isolate_test: FAIL %s (why: \"%s\")\n", what, why);
      fails++;
   }
}

static int made(void *arg, char *why, size_t size) { (void)arg; (void)why; (void)size; return 0; }
static int refused(void *arg, char *why, size_t size)
{
   (void)arg;
   fprintf(stderr, "a warning the compiler printed\n");
   snprintf(why, size, "not supported: %s", "a vector of six");
   return 1;
}
static int asserts(void *arg, char *why, size_t size)
{
   (void)arg; (void)why; (void)size;
   fprintf(stderr, "Unhandled intrinsic image_size\n");
   fprintf(stderr, "Assertion failed: (0), function bi_emit_intrinsic, file bifrost_compile.c, line 2232.\n");
   abort();
}
static int faults(void *arg, char *why, size_t size)
{
   (void)arg; (void)why; (void)size;
   raise(SIGSEGV);
   return 0;
}
static int hangs(void *arg, char *why, size_t size) { (void)arg; (void)why; (void)size; for (;;) pause(); return 0; }
static int floods(void *arg, char *why, size_t size)
{
   (void)arg; (void)why; (void)size;
   fprintf(stderr, "Assertion failed: (first), function f, file x.c, line 1.\n");
   for (int i = 0; i < 20000; i++)
      fprintf(stderr, "noise line %d that fills the pipe well past its buffer\n", i);
   abort();
}
static int odd_exit(void *arg, char *why, size_t size) { (void)arg; (void)why; (void)size; return 7; }
static int exits_1(void *arg, char *why, size_t size) { (void)arg; (void)why; (void)size; exit(1); }
static int counts(void *arg, char *why, size_t size) { (void)why; (void)size; (*(int *)arg)++; return 0; }

int
main(void)
{
   char why[256];
   size_t len;
   int n = 0;

   expect(mm_isolate(made, NULL, 10, why, sizeof(why)) == MM_ISOLATE_MADE && !why[0], "made", why);
   expect(mm_isolate(refused, NULL, 10, why, sizeof(why)) == MM_ISOLATE_NOT &&
          !strcmp(why, "not supported: a vector of six"), "refused, with its reason and not the child's stderr", why);
   expect(mm_isolate(asserts, NULL, 10, why, sizeof(why)) == MM_ISOLATE_DIED &&
          !strcmp(why, "the compiler died: Assertion failed: (0), function bi_emit_intrinsic, file bifrost_compile.c, "
                       "line 2232."), "an assertion, named", why);
   expect(mm_isolate(faults, NULL, 10, why, sizeof(why)) == MM_ISOLATE_DIED &&
          !strcmp(why, "the compiler died: signal 11"), "a fault, its signal", why);
   expect(mm_isolate(hangs, NULL, 1, why, sizeof(why)) == MM_ISOLATE_DIED && strstr(why, "out of time"),
          "a hang, cut at its seconds", why);
   expect(mm_isolate(floods, NULL, 10, why, sizeof(why)) == MM_ISOLATE_DIED &&
          strstr(why, "Assertion failed: (first)"), "a child that floods its stderr: read through, first assertion kept", why);
   expect(mm_isolate(odd_exit, NULL, 10, why, sizeof(why)) == MM_ISOLATE_DIED && strstr(why, "exit 3"),
          "any other return is a death", why);
   expect(mm_isolate(exits_1, NULL, 10, why, sizeof(why)) == MM_ISOLATE_DIED && strstr(why, "exit 1"),
          "a runtime's (or a sanitizer's) own exit 1 is a death, not a refusal", why);
   expect(mm_isolate(counts, &n, 10, why, sizeof(why)) == MM_ISOLATE_MADE && n == 0,
          "the work runs in the child: the parent's memory is not touched", why);
   expect(mm_isolate(refused, NULL, 10, why, 8) == MM_ISOLATE_NOT && strlen(why) == 7, "a short buffer is cut", why);

   expect(mm_isolate_death_line("x\nfoo UNREACHABLE(\"bad\")\nAssertion failed: y\n", &len) != NULL && len == 22,
          "UNREACHABLE is a death line", "");
   expect(mm_isolate_death_line("nothing here\n", &len) == NULL && len == 0, "no death line in plain text", "");

   /* nothing buffered before a fork comes out twice: run in a pipe, count the lines */
   printf("isolate_test: one line\n");
   mm_isolate(made, NULL, 10, why, sizeof(why));
   if (fails)
      return 1;
   printf("isolate_test: all good\n");
   return 0;
}
