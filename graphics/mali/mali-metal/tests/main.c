/* SPDX-License-Identifier: MIT */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "mm_test.h"

unsigned mm_test_failures, mm_test_checks;

static const struct {
   const char *name;
   void (*run)(void);
   bool cpu_shadows;
} groups[] = {
#if PAN_ARCH < 9
   {"scratch", mm_test_scratch, false},
   {"encoder", mm_test_encoder, false},
#endif
   {"objects", mm_test_objects, false},
   {"queue", mm_test_queue, false},
   {"drm", mm_test_drm, false},
   {"hakios", mm_test_hakios, false},
   {"replay", mm_test_replay, false},
   {"m3", mm_test_m3, false},
#if PAN_ARCH < 9
   {"compute", mm_test_compute, false},
   {"visible", mm_test_visible, false},
   {"n5", mm_test_n5, false},
   {"n71", mm_test_n71, false},
   {"n8", mm_test_n8, false},
#endif
   {"n9", mm_test_n9, false},
#if PAN_ARCH < 9
   {"n10", mm_test_n10, false},
   {"n11", mm_test_n11, false},
#endif
   {"n11_xr", mm_test_n11_xr, true},
   {"n12_planes", mm_test_n12_planes, true},
   {"n13_ycbcr", mm_test_n13_ycbcr, true},
   {"p5", mm_test_p5, true},
   {"pmerge", mm_test_pmerge, true},
   {"afbc", mm_test_afbc, true},
   {"g1_conv", mm_test_g1_conv, false},
   {"lazy", mm_test_lazy, false},
#if PAN_ARCH < 9
   {"depth", mm_test_depth, false},
   {"msaa", mm_test_msaa, false},
   {"cube", mm_test_cube, false},
#endif
   {"swizzle", mm_test_swizzle, false},
   {"array", mm_test_array, false},
   {"loop_blocks", mm_test_loop_blocks, false},
   {"ra_livelist", mm_test_ra_livelist, false},
   {"position", mm_test_position, false},
   {"clip", mm_test_clip, false},
#if PAN_ARCH >= 9
   {"valhall", mm_test_valhall, false},
#endif
};

static bool
named(const char *list, const char *name)
{
   const size_t n = strlen(name);
   for (const char *p = list; p; p = strchr(p, ','), p = p ? p + 1 : NULL)
      if (!strncmp(p, name, n) && (p[n] == ',' || !p[n]))
         return true;
   return false;
}

int
main(int argc, char **argv)
{
   if (argc > 1 && !strcmp(argv[1], "--queue-case"))
      return mm_test_queue_child(argc, argv);
   static char self[4096];
   mm_test_self = realpath(argv[0], self) ? self : argv[0];
   /* AFBC is on by default (PR 533); the checks written before it expect linear private targets (CPU blits read back
    * after a draw), so they run with MM_AFBC=0 unless the caller set it. test_afbc.c sets its own and puts it back. */
   setenv("MM_AFBC", "0", 0);
   /* --only NAME[,NAME...]: these groups; several of this program may run at once, each with its own */
   const char *only = argc > 2 && !strcmp(argv[1], "--only") ? argv[2] : NULL;
   if (argc > 1 && !strcmp(argv[1], "--list")) {
      for (unsigned i = 0; i < sizeof(groups) / sizeof(groups[0]); i++)
         puts(groups[i].name);
      return 0;
   }
   for (unsigned i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
      if (only && !named(only, groups[i].name))
         continue;
      /* N11-N13 check the CPU path, which MM_CPU_SHADOWS=1 keeps (G1: tests/test_g1_conv.c) */
      mm_cpu_shadows = groups[i].cpu_shadows ? 1 : -1;
      groups[i].run();
   }
   if (mm_test_failures) {
      fprintf(stderr, "mali-metal: %u of %u checks FAILED\n", mm_test_failures, mm_test_checks);
      return 1;
   }
   printf("mali-metal: all %u checks passed\n", mm_test_checks);
   return 0;
}
