/* SPDX-License-Identifier: MIT */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "mm_test.h"

unsigned mm_test_failures, mm_test_checks;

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
   mm_test_scratch();
   mm_test_encoder();
   mm_test_objects();
   mm_test_queue();
   mm_test_drm();
   mm_test_replay();
   mm_test_m3();
   mm_test_compute();
   mm_test_visible();
   mm_test_n5();
   mm_test_n71();
   mm_test_n8();
   mm_test_n9();
   mm_test_n10();
   mm_test_n11();
   mm_cpu_shadows = 1; /* N11-N13 check the CPU path, which MM_CPU_SHADOWS=1 keeps (G1: tests/test_g1_conv.c) */
   mm_test_n11_xr();
   mm_test_n12_planes();
   mm_test_n13_ycbcr();
   mm_test_p5();
   mm_test_pmerge();
   mm_test_afbc();
   mm_cpu_shadows = -1;
   mm_test_g1_conv();
   mm_test_lazy();
   mm_test_depth();
   mm_test_msaa();
   mm_test_cube();
   mm_test_swizzle();
   mm_test_array();
   mm_test_loop_blocks();
   mm_test_ra_livelist();
   mm_test_position();
   mm_test_clip();
   if (mm_test_failures) {
      fprintf(stderr, "mali-metal: %u of %u checks FAILED\n", mm_test_failures, mm_test_checks);
      return 1;
   }
   printf("mali-metal: all %u checks passed\n", mm_test_checks);
   return 0;
}
