/* SPDX-License-Identifier: MIT */
/*
 * The GPU on the phone (M1): mm_gpu_ops over Panfrost's DRM requests, as starbite-drm carries them to the kernel's
 * StarbiteMali (tools/ios27/mesa-ios/starbite-drm: drmOpenWithType, drmIoctl, the sync objects, IMPORT_HOST). The
 * same requests and structures as PanVK's, so the kernel sees nothing new:
 *
 *   bo_new     CREATE_BO (PANFROST_BO_NOEXEC unless the buffer holds code), MMAP_BO; on iOS the "mmap offset" is the
 *              address the kernel mapped the buffer at (starbite-drm's convention), elsewhere it is mmap()'d
 *   bo_import  starbite_drm_import_host of the 16 KiB pages around the caller's bytes (the kernel takes whole 16 KiB
 *              pages only: newBufferWithBytesNoCopy:'s lengths need not be), the buffer at the caller's offset in them
 *   bo_free    munmap where we mapped, GEM_CLOSE
 *   submit     the vertex/tiler chain, then the fragment chain (PANFROST_JD_REQ_FS) waiting on the first's sync object,
 *              each with every live buffer in its list (M1; M2 lists the pass's own)
 *   wait       the fragment chain's sync object (StarbiteMali completes a chain inside SUBMIT today, so this returns at
 *              once; with an asynchronous kernel it is the real wait)
 *
 * Imported memory is the caller's own, cacheable pages, and the Mali does not snoop the processors' caches (StarbiteMali
 * maps them for the GPU and does no cache maintenance on them; HakiosMali's 0x7a request has no StarbiteMali twin). So
 * every imported buffer's lines are cleaned and invalidated (DC CIVAC) before a submission, for what the processors wrote,
 * and again after its wait, so that the processors read what the GPU wrote rather than lines they held before: the first
 * phone run (N1, 9 December) read back its own 0x5a fill from the cache over a correctly cleared target. Since M2 the
 * caller syncs (gpu.sync_by_caller): only the ranges each pass names, through ops->sync, clipped to each import; submit
 * and wait sync everything only when the caller does not (the probe).
 *
 * The host tests link this file against a stand-in kernel (tests/test_drm.c) instead of starbite-drm.
 */
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "drm-uapi/panfrost_drm.h"
#include "mali_metal.h"
#include "xf86drm.h"

#if defined(__APPLE__) && !defined(MM_DRM_MMAP_IS_ADDRESS)
#define MM_DRM_MMAP_IS_ADDRESS 1
#endif

#define MM_DRM_MAX_INFLIGHT 512
/* StarbiteMali's IMPORT_HOST: a start and a length on 16 KiB (the kernel's page) */
#define MM_DRM_IMPORT_PAGE_MASK 16383u

struct mm_drm_bo {
   uint32_t handle;
   uint64_t gpu, base_gpu, lo, hi, map_tag;
   void *cpu;
   uint64_t size;
   unsigned refs;
   bool mapped; /* mmap()'d by us (not iOS, not an import) */
   bool host;   /* the caller's own pages (IMPORT_HOST): cached, kept coherent by hand */
   bool stale;  /* mapping changed after import: do not match in import cache */
   uint8_t kind; /* MM_BO_KIND_* */
};

struct mm_drm_gpu {
   struct mm_gpu gpu;
   int fd;
   struct mm_drm_bo *bos; /* every live buffer (each submission lists them): grown as needed, no limit but memory's */
   unsigned nr_bos, cap_bos, nr_host_bos;
   uint32_t *handles;
   unsigned cap_handles;
   uint32_t vtc_sync;
   uint32_t syncobj[MM_DRM_MAX_INFLIGHT]; /* per submission, the fragment chain's */
   uint64_t seqno;
   /* The buffer list and the sync objects: buffers come and go on the encoding threads while the completion
    * threads submit. */
   pthread_mutex_t lock;
   struct mm_drm_stats stats;
};

static uint64_t
now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

/* One walk of imported memory: only what is mapped readable now (N10.1: backboardd's SIGSEGV in DC CIVAC, a buffer of
 * 1.13 MiB whose owner had unmapped it, 80 KiB of something else at its address). What is not is counted and named
 * (the first few times), not touched. */
static uint64_t
drm_clean(struct mm_drm_gpu *g, const struct mm_drm_bo *bo, const char *when, uint64_t offset, uint64_t size)
{
   static int named;
   uint64_t skipped = 0;
   const uint64_t done = mm_cache_clean_invalidate_mapped((const char *)bo->cpu + offset, size, &skipped);
   if (skipped) {
      g->stats.host_sync_unmapped += skipped;
      if (__atomic_fetch_add(&named, 1, __ATOMIC_RELAXED) < 4)
         mm_log("mali-metal: drm: %s: %llu of %llu bytes at %p (imported buffer at %p, %llu bytes, GPU 0x%llx) are not "
                "mapped readable now: not touched (their owner unmapped them while the buffer was still listed)",
                when, (unsigned long long)skipped, (unsigned long long)size, (const char *)bo->cpu + offset, bo->cpu,
                (unsigned long long)bo->size, (unsigned long long)bo->gpu);
   }
   return done;
}

/* Imported buffers' lines out of the processors' caches (called with the lock held): every one (ranges NULL), or the
 * part of each that the ranges cover; either way only what is mapped (drm_clean). */
static void
drm_host_sync_ranges(struct mm_drm_gpu *g, const char *when, const struct mm_range *ranges, unsigned n)
{
   if (!g->nr_host_bos)
      return;
   uint64_t bytes = 0;
   const uint64_t t0 = now_us();
   for (unsigned i = 0; i < g->nr_bos; i++) {
      const struct mm_drm_bo *bo = &g->bos[i];
      if (!bo->host || !bo->cpu)
         continue;
      if (!ranges) {
         bytes += drm_clean(g, bo, when, 0, bo->size);
         continue;
      }
      uint64_t min_off = bo->size, max_off = 0;
      for (unsigned r = 0; r < n; r++) {
         const uint64_t lo = ranges[r].gpu > bo->gpu ? ranges[r].gpu : bo->gpu;
         const uint64_t hi_r = ranges[r].gpu + ranges[r].size, hi_b = bo->gpu + bo->size;
         const uint64_t hi = hi_r < hi_b ? hi_r : hi_b;
         if (lo < hi) {
            if (lo - bo->gpu < min_off)
               min_off = lo - bo->gpu;
            if (hi - bo->gpu > max_off)
               max_off = hi - bo->gpu;
         }
      }
      if (min_off >= max_off)
         continue;
      /* Verify the covered span of this imported buffer is mapped once per BO instead of per range (vm_region_64). */
      const bool all_mapped =
         mm_readable_bytes((const char *)bo->cpu + min_off, max_off - min_off) == max_off - min_off;
      for (unsigned r = 0; r < n; r++) {
         const uint64_t lo = ranges[r].gpu > bo->gpu ? ranges[r].gpu : bo->gpu;
         const uint64_t hi_r = ranges[r].gpu + ranges[r].size, hi_b = bo->gpu + bo->size;
         const uint64_t hi = hi_r < hi_b ? hi_r : hi_b;
         if (lo < hi) {
            if (all_mapped) {
               mm_cache_clean_invalidate((const char *)bo->cpu + (lo - bo->gpu), hi - lo);
               bytes += hi - lo;
            } else {
               bytes += drm_clean(g, bo, when, lo - bo->gpu, hi - lo);
            }
         }
      }
   }
   if (bytes) {
      g->stats.host_syncs++;
      g->stats.host_sync_bytes += bytes;
   }
   if (mm_verbose && bytes)
      fprintf(mm_verbose_out(), "mali-metal: drm: %s: cleaned and invalidated %llu bytes of imported memory in %llu us\n", when,
              (unsigned long long)bytes, (unsigned long long)(now_us() - t0));
}

static void
drm_host_sync(struct mm_drm_gpu *g, const char *when)
{
   if (!g->gpu.sync_by_caller)
      drm_host_sync_ranges(g, when, NULL, 0);
}

/* ops->sync: the caller's ranges (a pass's), under the buffer list's lock */
static void
drm_sync(void *impl, const struct mm_range *ranges, unsigned n)
{
   struct mm_drm_gpu *g = impl;
   pthread_mutex_lock(&g->lock);
   drm_host_sync_ranges(g, ranges ? "a pass's ranges" : "every imported buffer", ranges, n);
   pthread_mutex_unlock(&g->lock);
}

static bool
drm_param(struct mm_drm_gpu *g, uint32_t param, uint64_t *value)
{
   struct drm_panfrost_get_param p = {.param = param};
   if (drmIoctl(g->fd, DRM_IOCTL_PANFROST_GET_PARAM, &p)) {
      mm_set_error("mali-metal: GET_PARAM %u: %s", param, strerror(errno));
      return false;
   }
   *value = p.value;
   return true;
}

static bool
drm_track(struct mm_drm_gpu *g, const struct mm_drm_bo *bo)
{
   if (g->nr_bos == g->cap_bos) {
      const unsigned cap = g->cap_bos ? 2 * g->cap_bos : 256;
      struct mm_drm_bo *bos = realloc(g->bos, cap * sizeof(*bos));
      if (!bos) {
         mm_set_error("mali-metal: out of memory (%u buffers)", g->nr_bos);
         return false;
      }
      g->bos = bos;
      g->cap_bos = cap;
   }
   g->bos[g->nr_bos++] = *bo;
   return true;
}

static void
drm_close_unlocked(struct mm_drm_gpu *g, struct mm_drm_bo *bo)
{
#if !MM_DRM_MMAP_IS_ADDRESS
   if (bo->mapped && bo->cpu)
      munmap(bo->cpu, bo->size);
#endif
   if (bo->handle)
      drmCloseBufferHandle(g->fd, bo->handle);
}

static void
drm_close(struct mm_drm_gpu *g, struct mm_drm_bo *bo)
{
   if (bo->handle)
      g->stats.closes++;
   drm_close_unlocked(g, bo);
}

static bool
drm_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   struct mm_drm_gpu *g = impl;
   (void)name;
   if (size == 0 || size > UINT32_MAX) {
      mm_set_error("mali-metal: a buffer of %llu bytes", (unsigned long long)size);
      return false;
   }
   struct drm_panfrost_create_bo c = {.size = (uint32_t)size, .flags = exec ? 0 : PANFROST_BO_NOEXEC};
   if (drmIoctl(g->fd, DRM_IOCTL_PANFROST_CREATE_BO, &c)) {
      mm_set_error("mali-metal: CREATE_BO of %llu bytes: %s", (unsigned long long)size, strerror(errno));
      return false;
   }
   struct mm_drm_bo bo = {.handle = c.handle, .gpu = c.offset, .base_gpu = c.offset, .size = size, .refs = 1,
                          .kind = (uint8_t)mm_bo_kind(name)};
   struct drm_panfrost_mmap_bo m = {.handle = c.handle};
   if (drmIoctl(g->fd, DRM_IOCTL_PANFROST_MMAP_BO, &m)) {
      mm_set_error("mali-metal: MMAP_BO: %s", strerror(errno));
      drm_close(g, &bo);
      return false;
   }
#if MM_DRM_MMAP_IS_ADDRESS
   bo.cpu = (void *)(uintptr_t)m.offset;
#else
   bo.cpu = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, g->fd, (off_t)m.offset);
   if (bo.cpu == MAP_FAILED) {
      mm_set_error("mali-metal: mmap of a buffer: %s", strerror(errno));
      bo.cpu = NULL;
      drm_close(g, &bo);
      return false;
   }
   bo.mapped = true;
#endif
   pthread_mutex_lock(&g->lock);
   g->stats.creates++;
   g->stats.creates_kind[bo.kind < MM_BO_KINDS ? bo.kind : MM_BO_KIND_OTHER]++;
   const bool tracked = bo.cpu && drm_track(g, &bo);
   pthread_mutex_unlock(&g->lock);
   if (!tracked) {
      drm_close(g, &bo);
      return false;
   }
   *out = (struct mm_bo){.cpu = bo.cpu, .gpu = bo.gpu, .size = size, .exec = exec, .name = name};
   return true;
}

static bool
drm_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   struct mm_drm_gpu *g = impl;
   /* StarbiteMali imports whole 16 KiB pages only (a start and a length on 16 KiB, else kIOReturnBadArgument); Metal's
    * no-copy buffers start on a page but their lengths need not be whole pages (N9: 46 of them, 4096 to 1478656
    * bytes, refused). The kernel gets the 16 KiB window around the caller's bytes (pages of the caller's own mapping:
    * iOS maps memory in 16 KiB pages), the buffer is the caller's part of it; the list keeps the caller's range, so
    * bo_free finds it and the cache maintenance touches only the caller's bytes. */
   const uintptr_t lo = (uintptr_t)cpu & ~(uintptr_t)MM_DRM_IMPORT_PAGE_MASK;
   const uintptr_t end = (uintptr_t)cpu + size;
   if (size == 0 || end < (uintptr_t)cpu || end > UINTPTR_MAX - MM_DRM_IMPORT_PAGE_MASK) {
      mm_set_error("mali-metal: IMPORT_HOST of %llu bytes at %p: not a range", (unsigned long long)size, cpu);
      return false;
   }
   /* N10.2: the caller's length is not trusted beyond its mapping: every byte of it mapped readable, or refused */
   const uint64_t readable = mm_readable_bytes(cpu, size);
   if (readable < size) {
      pthread_mutex_lock(&g->lock);
      g->stats.host_sync_unmapped += size - readable;
      pthread_mutex_unlock(&g->lock);
      mm_set_error("mali-metal: IMPORT_HOST of %llu bytes at %p: only the first %llu are mapped readable",
                   (unsigned long long)size, cpu, (unsigned long long)readable);
      return false;
   }
   const uintptr_t hi = (end + MM_DRM_IMPORT_PAGE_MASK) & ~(uintptr_t)MM_DRM_IMPORT_PAGE_MASK;
   const uint64_t skip = (uintptr_t)cpu - lo;
   const uint64_t tag = mm_mapping_tag(cpu, size);

   /* Cache hit across live imports covering [cpu, cpu + size) whose backing VM mapping has not changed. */
   pthread_mutex_lock(&g->lock);
   for (unsigned i = 0; i < g->nr_bos; i++) {
      struct mm_drm_bo *b = &g->bos[i];
      if (!b->host || b->stale || (uintptr_t)cpu < (uintptr_t)b->cpu || end > (uintptr_t)b->cpu + b->size)
         continue;
      const uint64_t cur_tag = (b->cpu == cpu && b->size == size) ? tag : mm_mapping_tag(b->cpu, b->size);
      if (cur_tag != 0 && b->map_tag == cur_tag) {
         b->refs++;
         g->stats.import_hits++;
         const uint64_t gpu = b->base_gpu + ((uintptr_t)cpu - b->lo);
         pthread_mutex_unlock(&g->lock);
         *out = (struct mm_bo){.cpu = cpu, .gpu = gpu, .size = size, .imported = true, .name = name};
         return true;
      }
      b->stale = true;
   }
   pthread_mutex_unlock(&g->lock);

   struct mm_drm_bo bo = {.cpu = cpu, .size = size, .lo = lo, .hi = hi, .map_tag = tag, .refs = 1, .host = true,
                          .kind = MM_BO_KIND_IMPORT};
   if (starbite_drm_import_host(g->fd, (void *)lo, hi - lo, &bo.handle)) {
      mm_set_error("mali-metal: IMPORT_HOST of %llu bytes at %p (the %llu-byte window at %p): %s",
                   (unsigned long long)size, cpu, (unsigned long long)(hi - lo), (void *)lo, strerror(errno));
      return false;
   }
   struct drm_panfrost_get_bo_offset o = {.handle = bo.handle};
   if (drmIoctl(g->fd, DRM_IOCTL_PANFROST_GET_BO_OFFSET, &o)) {
      mm_set_error("mali-metal: GET_BO_OFFSET: %s", strerror(errno));
      pthread_mutex_lock(&g->lock);
      g->stats.imports++;
      drm_close(g, &bo);
      pthread_mutex_unlock(&g->lock);
      return false;
   }
   bo.base_gpu = o.offset;
   bo.gpu = o.offset + skip;
   pthread_mutex_lock(&g->lock);
   g->stats.imports++;
   const bool tracked = drm_track(g, &bo);
   if (tracked)
      g->nr_host_bos++;
   pthread_mutex_unlock(&g->lock);
   if (!tracked) {
      pthread_mutex_lock(&g->lock);
      drm_close(g, &bo);
      pthread_mutex_unlock(&g->lock);
      return false;
   }
   *out = (struct mm_bo){.cpu = cpu, .gpu = bo.gpu, .size = size, .imported = true, .name = name};
   return true;
}

static void
drm_bo_free(void *impl, struct mm_bo *bo)
{
   struct mm_drm_gpu *g = impl;
   pthread_mutex_lock(&g->lock);
   for (unsigned i = 0; i < g->nr_bos; i++) {
      struct mm_drm_bo *b = &g->bos[i];
      const bool hit = b->gpu == bo->gpu ||
                       (b->host && bo->gpu >= b->base_gpu && bo->gpu < b->base_gpu + (b->hi - b->lo));
      if (!hit)
         continue;
      if (--b->refs == 0) {
         struct mm_drm_bo gone = *b;
         if (gone.host && g->nr_host_bos)
            g->nr_host_bos--;
         g->bos[i] = g->bos[--g->nr_bos];
         if (gone.handle)
            g->stats.closes++;
         pthread_mutex_unlock(&g->lock);
         drm_close_unlocked(g, &gone);
         memset(bo, 0, sizeof(*bo));
         return;
      }
      pthread_mutex_unlock(&g->lock);
      memset(bo, 0, sizeof(*bo));
      return;
   }
   pthread_mutex_unlock(&g->lock);
}

static bool
drm_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   struct mm_drm_gpu *g = impl;
   pthread_mutex_lock(&g->lock); /* one submission at a time, in seqno order */
   if (g->cap_handles < g->nr_bos) {
      const unsigned cap = g->nr_bos ? g->nr_bos : 1;
      uint32_t *h = realloc(g->handles, cap * sizeof(uint32_t));
      if (!h) {
         pthread_mutex_unlock(&g->lock);
         mm_set_error("mali-metal: out of memory");
         return false;
      }
      g->handles = h;
      g->cap_handles = cap;
   }
   uint32_t *handles = g->handles;
   bool ok = false;
   for (unsigned i = 0; i < g->nr_bos; i++)
      handles[i] = g->bos[i].handle;
   drm_host_sync(g, "before the submit");
   g->stats.submits++;
   g->stats.last_submit_vtc = g->stats.last_submit_frag = 0;
   g->stats.last_submit_errno = 0;

   const uint64_t n = g->seqno + 1;
   uint32_t *slot = &g->syncobj[n % MM_DRM_MAX_INFLIGHT];
   if (!*slot && drmSyncobjCreate(g->fd, 0, slot)) {
      mm_set_error("mali-metal: no sync object: %s", strerror(errno));
      goto out;
   }
   if (vtc_jc && frag_jc && !g->vtc_sync && drmSyncobjCreate(g->fd, 0, &g->vtc_sync)) {
      mm_set_error("mali-metal: no sync object: %s", strerror(errno));
      goto out;
   }
   const uint32_t vtc_out = frag_jc ? g->vtc_sync : *slot;
   if (vtc_jc) {
      struct drm_panfrost_submit s = {
         .jc = vtc_jc,
         .out_sync = vtc_out,
         .bo_handles = (uintptr_t)handles,
         .bo_handle_count = g->nr_bos,
      };
      const int r = drmIoctl(g->fd, DRM_IOCTL_PANFROST_SUBMIT, &s);
      g->stats.last_submit_vtc = r;
      if (mm_verbose)
         fprintf(mm_verbose_out(), "mali-metal: drm: SUBMIT vertex/tiler chain 0x%llx, %u buffers -> %d%s%s\n",
                 (unsigned long long)vtc_jc, g->nr_bos, r, r ? ": " : "", r ? strerror(errno) : "");
      if (r) {
         g->stats.last_submit_errno = errno;
         mm_set_error("mali-metal: SUBMIT of the vertex/tiler chain: %s", strerror(errno));
         goto out;
      }
   }
   if (frag_jc) {
      struct drm_panfrost_submit s = {
         .jc = frag_jc,
         .in_syncs = vtc_jc ? (uintptr_t)&g->vtc_sync : 0,
         .in_sync_count = vtc_jc ? 1 : 0,
         .out_sync = *slot,
         .bo_handles = (uintptr_t)handles,
         .bo_handle_count = g->nr_bos,
         .requirements = PANFROST_JD_REQ_FS,
      };
      const int r = drmIoctl(g->fd, DRM_IOCTL_PANFROST_SUBMIT, &s);
      g->stats.last_submit_frag = r;
      if (mm_verbose)
         fprintf(mm_verbose_out(), "mali-metal: drm: SUBMIT fragment chain 0x%llx (after the vertex/tiler chain: %s) -> %d%s%s\n",
                 (unsigned long long)frag_jc, vtc_jc ? "yes" : "none", r, r ? ": " : "", r ? strerror(errno) : "");
      if (r) {
         g->stats.last_submit_errno = errno;
         mm_set_error("mali-metal: SUBMIT of the fragment chain: %s", strerror(errno));
         goto out;
      }
   }
   g->seqno = n;
   *seqno = n;
   ok = true;
out:
   pthread_mutex_unlock(&g->lock);
   return ok;
}

static int
drm_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   struct mm_drm_gpu *g = impl;
   pthread_mutex_lock(&g->lock);
   const uint64_t last = g->seqno;
   uint32_t h = g->syncobj[seqno % MM_DRM_MAX_INFLIGHT];
   pthread_mutex_unlock(&g->lock);
   if (seqno == 0 || seqno > last) {
      mm_set_error("mali-metal: no submission %llu", (unsigned long long)seqno);
      return -1;
   }
   if (last - seqno >= MM_DRM_MAX_INFLIGHT)
      return 0; /* its sync object may be reused already: it was waited for (or the chain is long done) */
   /* drmSyncobjWait's timeout is an absolute CLOCK_MONOTONIC time (starbite-drm's relative_timeout()). */
   int64_t t = INT64_MAX;
   if (timeout_ns < (uint64_t)INT64_MAX) {
      struct timespec ts;
      clock_gettime(CLOCK_MONOTONIC, &ts);
      const int64_t now = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
      t = (int64_t)timeout_ns > INT64_MAX - now ? INT64_MAX : now + (int64_t)timeout_ns;
   }
   const uint64_t t0 = now_us();
   const int r = drmSyncobjWait(g->fd, &h, 1, t, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT, NULL);
   const int err = r ? errno : 0;
   pthread_mutex_lock(&g->lock);
   g->stats.waits++;
   g->stats.last_wait = r;
   g->stats.last_wait_errno = err;
   g->stats.last_wait_us = now_us() - t0;
   if (mm_verbose)
      fprintf(mm_verbose_out(), "mali-metal: drm: wait for submission %llu (sync object %u) -> %d%s%s in %llu us\n",
              (unsigned long long)seqno, h, r, r ? ": " : "", r ? strerror(err) : "",
              (unsigned long long)g->stats.last_wait_us);
   if (r == 0)
      drm_host_sync(g, "after the wait");
   pthread_mutex_unlock(&g->lock);
   if (r) {
      if (err == ETIME || err == ETIMEDOUT)
         return 1;
      mm_set_error("mali-metal: waiting for submission %llu: %s", (unsigned long long)seqno, strerror(err));
      return -1;
   }
   return 0;
}

static const struct mm_gpu_ops drm_ops = {
   .bo_new = drm_bo_new,
   .bo_import = drm_bo_import,
   .bo_free = drm_bo_free,
   .submit = drm_submit,
   .wait = drm_wait,
   .sync = drm_sync,
};

struct mm_gpu *
mm_drm_gpu_open(void)
{
   struct mm_drm_gpu *g = calloc(1, sizeof(*g));
   if (!g) {
      mm_set_error("mali-metal: out of memory");
      return NULL;
   }
   pthread_mutex_init(&g->lock, NULL);
   g->fd = drmOpenWithType("panfrost", NULL, DRM_NODE_RENDER);
   if (g->fd < 0) {
      mm_set_error("mali-metal: no Panfrost device (starbite-drm): %s", strerror(errno));
      pthread_mutex_destroy(&g->lock);
      free(g);
      return NULL;
   }
   uint64_t prod = 0, rev = 0, tiler = 0;
   if (!drm_param(g, DRM_PANFROST_PARAM_GPU_PROD_ID, &prod) || !drm_param(g, DRM_PANFROST_PARAM_GPU_REVISION, &rev) ||
       !drm_param(g, DRM_PANFROST_PARAM_TILER_FEATURES, &tiler)) {
      close(g->fd);
      pthread_mutex_destroy(&g->lock);
      free(g);
      return NULL;
   }
   g->gpu = (struct mm_gpu){
      .ops = &drm_ops,
      .impl = g,
      .gpu_id = (prod << 16) | (rev & 0xffff),
      .tiler_features = (uint32_t)tiler,
   };
   /* What workgroup local storage is sized by (panfrost_kmod.c's queries). Optional: a kernel that does not answer
    * leaves 0 and the encoder's Bifrost maxima, which over-allocate and never under-allocate. */
   struct drm_panfrost_get_param p = {.param = DRM_PANFROST_PARAM_SHADER_PRESENT};
   if (!drmIoctl(g->fd, DRM_IOCTL_PANFROST_GET_PARAM, &p))
      g->gpu.shader_present = p.value;
   p = (struct drm_panfrost_get_param){.param = DRM_PANFROST_PARAM_MAX_THREADS};
   if (!drmIoctl(g->fd, DRM_IOCTL_PANFROST_GET_PARAM, &p))
      g->gpu.max_threads_per_core = (uint32_t)p.value;
   p = (struct drm_panfrost_get_param){.param = DRM_PANFROST_PARAM_THREAD_MAX_WORKGROUP_SZ};
   if (!drmIoctl(g->fd, DRM_IOCTL_PANFROST_GET_PARAM, &p))
      g->gpu.max_threads_per_wg = (uint32_t)p.value;
   p = (struct drm_panfrost_get_param){.param = DRM_PANFROST_PARAM_THREAD_FEATURES};
   if (!drmIoctl(g->fd, DRM_IOCTL_PANFROST_GET_PARAM, &p))
      g->gpu.max_tasks_per_core = (uint32_t)(p.value >> 24);
   return &g->gpu;
}

void
mm_drm_gpu_stats(struct mm_gpu *gpu, struct mm_drm_stats *out)
{
   struct mm_drm_gpu *g = gpu->impl;
   pthread_mutex_lock(&g->lock);
   *out = g->stats;
   memset(out->live_bos, 0, sizeof(out->live_bos));
   memset(out->live_bytes, 0, sizeof(out->live_bytes));
   for (unsigned i = 0; i < g->nr_bos; i++) {
      const unsigned k = g->bos[i].kind < MM_BO_KINDS ? g->bos[i].kind : MM_BO_KIND_OTHER;
      out->live_bos[k]++;
      out->live_bytes[k] += g->bos[i].host ? g->bos[i].hi - g->bos[i].lo : g->bos[i].size;
   }
   pthread_mutex_unlock(&g->lock);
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

void
mm_drm_gpu_close(struct mm_gpu *gpu)
{
   if (!gpu)
      return;
   struct mm_drm_gpu *g = gpu->impl;
   if (g->vtc_sync)
      drmSyncobjDestroy(g->fd, g->vtc_sync);
   for (unsigned i = 0; i < MM_DRM_MAX_INFLIGHT; i++) {
      if (g->syncobj[i])
         drmSyncobjDestroy(g->fd, g->syncobj[i]);
   }
   while (g->nr_bos)
      drm_close(g, &g->bos[--g->nr_bos]);
   free(g->handles);
   free(g->bos);
   close(g->fd); /* starbite-drm's descriptor is /dev/null's; the connection stays the process's */
   pthread_mutex_destroy(&g->lock);
   free(g);
}
