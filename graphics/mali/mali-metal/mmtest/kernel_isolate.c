/* SPDX-License-Identifier: MIT */
/* mm-pipelines' MM_PIPELINES_ISOLATE=1: one compute pipeline made in a child process of its own (isolate.c), so a
 * compiler that asserts, faults or hangs on a kernel costs that kernel, not the run. Nothing made in the child is
 * kept: the parent learns made, not made (with mali-metal's reason) or died (with the assertion). */
#include <stdio.h>
#include <string.h>

#include "mmd_abi.h"
#include "isolate.h"

#define KERNEL_SECONDS 60 /* the slowest kernel of iOS 27.3's libraries compiles in a few seconds on the mini */

struct kernel_job {
   NmbDevice *dev;
   NmbFunction *fn;
};

static int
kernel_in_child(void *arg, char *why, size_t size)
{
   struct kernel_job *job = arg;
   NmbComputePipeline *cp = mmd_compute_pipeline_new(job->dev, job->fn);
   if (cp) {
      mmd_compute_pipeline_release(cp);
      return 0;
   }
   /* refused or failed: the parent tells them apart by the reason, as without isolation */
   snprintf(why, size, "%s", mmd_last_error());
   return 1;
}

enum mm_isolate_result
mm_compute_pipeline_isolated(NmbDevice *dev, NmbFunction *fn, char *why, size_t size)
{
   struct kernel_job job = { dev, fn };
   return mm_isolate(kernel_in_child, &job, KERNEL_SECONDS, why, size);
}
