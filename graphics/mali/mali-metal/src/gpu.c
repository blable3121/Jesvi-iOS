/* SPDX-License-Identifier: MIT */
/* The GPU of the system this runs on, and what its backends have in common. */
#include <stdio.h>
#include <string.h>

#include "mali_metal.h"

struct mm_gpu *(*mm_gpu_remote)(void);

/* HakiOS's service, or where there is none Panfrost's requests (the Mali-G72's phones, under Scion). MM_NO_DRM: a
 * library for HakiOS alone, without the second. */
struct mm_gpu *
mm_gpu_open(void)
{
   struct mm_gpu *gpu = mm_hakios_gpu_open();
#ifndef MM_NO_DRM
   if (!gpu) {
      char why[256];
      snprintf(why, sizeof(why), "%s", mm_last_error());
      gpu = mm_drm_gpu_open();
      if (!gpu) {
         char other[256];
         snprintf(other, sizeof(other), "%s", mm_last_error());
         mm_set_error("%s; %s", other, why);
      }
   }
#endif
   return gpu;
}

void
mm_drm_gpu_close(struct mm_gpu *gpu)
{
   if (gpu)
      gpu->ops->close(gpu->impl);
}

void
mm_drm_gpu_stats(struct mm_gpu *gpu, struct mm_drm_stats *out)
{
   memset(out, 0, sizeof(*out));
   if (gpu->ops->stats)
      gpu->ops->stats(gpu->impl, out);
}

const char *const mm_bo_kind_names[MM_BO_KINDS] = {"pass", "state", "code", "texture", "buffer", "heap", "import",
                                                   "other"};

unsigned
mm_bo_kind(const char *name)
{
   if (!name)
      return MM_BO_KIND_OTHER;
   if (!strcmp(name, "mm-pass") || !strcmp(name, "mm-compute"))
      return MM_BO_KIND_PASS;
   if (!strcmp(name, "mm-state"))
      return MM_BO_KIND_STATE;
   if (!strcmp(name, "mm-code"))
      return MM_BO_KIND_CODE;
   if (!strncmp(name, "mmd-texture", 11))
      return MM_BO_KIND_TEXTURE;
   if (!strncmp(name, "mmd-buffer", 10))
      return MM_BO_KIND_BUFFER;
   if (!strcmp(name, "mm-tiler-heap"))
      return MM_BO_KIND_HEAP;
   return MM_BO_KIND_OTHER;
}
