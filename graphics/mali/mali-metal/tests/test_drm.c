/* SPDX-License-Identifier: MIT */
/*
 * The phone's backend (src/drm_gpu.c) against a stand-in kernel: starbite-drm's calls (drmOpenWithType, drmIoctl,
 * the sync objects, IMPORT_HOST) answered here the way StarbiteMali answers them, with the fake GPU's address space
 * as the kernel's memory. The frame of tests/test_objects.c goes through it; then the requests are checked: the
 * device's parameters, NOEXEC on every data buffer, IMPORT_HOST's 16 KiB rule, two SUBMITs per pass (the fragment
 * chain with PANFROST_JD_REQ_FS, waiting on the vertex/tiler chain's sync object), every live buffer in each list,
 * the chains decoded by pandecode, and nothing left open when the device goes.
 */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <signal.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "drm-uapi/panfrost_drm.h"
#include "mm_test.h"
#include "mmd_abi.h"
#include "xf86drm.h"

#define K_FD        K.fd
#define K_MAX_BOS   1536
#define K_MAX_SUBS  64
#define K_MAX_SYNCS 256

struct k_submit {
   uint64_t jc;
   uint32_t requirements, in_count, in0, out, bo_count;
   bool bos_ok, in_signalled;
};

static struct {
   struct mm_fake_gpu *mem;
   int fd; /* /dev/null's, as starbite-drm's */
   bool no_device, fail_submit;
   struct mm_bo bo[K_MAX_BOS];
   bool live[K_MAX_BOS], noexec[K_MAX_BOS], imported[K_MAX_BOS];
   unsigned nr_bos, params, bad, imports, misaligned, waits;
   struct k_submit sub[K_MAX_SUBS];
   unsigned nr_subs;
   bool sync_live[K_MAX_SYNCS], sync_signalled[K_MAX_SYNCS];
   uint32_t nr_syncs;
   int64_t last_timeout;
   bool leave_jobs; /* the GPU ran nothing: job headers left as encoded */
   unsigned leave_sub_lo, leave_sub_hi; /* leave jobs unwritten for submissions in [lo, hi) (1-based) */
   unsigned stop_after; /* N10: the GPU finished this many jobs of each chain, then hung (0: no hang) */
   void (*on_close)(void *ctx);
   void *on_close_ctx;
} K;

static unsigned
k_live_bos(void)
{
   unsigned n = 0;
   for (unsigned i = 0; i < K.nr_bos; i++)
      n += K.live[i];
   return n;
}

static struct mm_bo *
k_bo(uint32_t handle)
{
   return handle && handle <= K.nr_bos && K.live[handle - 1] ? &K.bo[handle - 1] : NULL;
}

static bool
k_sync(uint32_t h)
{
   return h && h < K_MAX_SYNCS && K.sync_live[h];
}

int
drmOpenWithType(const char *name, const char *busid, int type)
{
   (void)busid;
   if (K.no_device || !name || strcmp(name, "panfrost") != 0 || type != DRM_NODE_RENDER) {
      errno = ENODEV;
      return -1;
   }
   K.fd = open("/dev/null", O_RDWR);
   return K.fd;
}

static uint32_t
k_new_handle(const struct mm_bo *bo, bool noexec, bool imported)
{
   if (K.nr_bos == K_MAX_BOS)
      return 0;
   K.bo[K.nr_bos] = *bo;
   K.live[K.nr_bos] = true;
   K.noexec[K.nr_bos] = noexec;
   K.imported[K.nr_bos] = imported;
   return ++K.nr_bos;
}

static int
k_submit(struct drm_panfrost_submit *s)
{
   if (K.fail_submit) {
      errno = EIO;
      return -1;
   }
   if (K.nr_subs == K_MAX_SUBS || !k_sync(s->out_sync))
      return K.bad++, errno = EINVAL, -1;
   struct k_submit *r = &K.sub[K.nr_subs++];
   const uint32_t *in = (const uint32_t *)(uintptr_t)s->in_syncs;
   const uint32_t *h = (const uint32_t *)(uintptr_t)s->bo_handles;
   *r = (struct k_submit){.jc = s->jc, .requirements = s->requirements, .in_count = s->in_sync_count,
                          .out = s->out_sync, .bo_count = s->bo_handle_count, .in_signalled = true};
   if (s->in_sync_count)
      r->in0 = in[0];
   for (unsigned i = 0; i < s->in_sync_count; i++)
      r->in_signalled &= k_sync(in[i]) && K.sync_signalled[in[i]];
   /* Every live buffer, each once. */
   r->bos_ok = s->bo_handle_count == k_live_bos();
   for (unsigned i = 0; i < s->bo_handle_count; i++) {
      r->bos_ok &= k_bo(h[i]) != NULL;
      for (unsigned j = 0; j < i; j++)
         r->bos_ok &= h[i] != h[j];
   }
   /* The chain runs to completion inside SUBMIT (StarbiteMali); the decode reads it from the kernel's memory. */
   struct mm_fake_gpu *m = K.mem;
   if (s->requirements & PANFROST_JD_REQ_FS) {
      if (m->nr_submits && !m->submits[m->nr_submits - 1].frag_jc)
         m->submits[m->nr_submits - 1].frag_jc = s->jc;
      else if (m->nr_submits < MM_FAKE_MAX_SUBMITS)
         m->submits[m->nr_submits++] = (struct mm_fake_submit){0, s->jc};
   } else if (m->nr_submits < MM_FAKE_MAX_SUBMITS) {
      m->submits[m->nr_submits++] = (struct mm_fake_submit){s->jc, 0};
   }
   /* The GPU marks each job it ran done in its header (exception status 0x01), as the driver checks after the wait. */
   const bool leave = K.leave_jobs || (K.leave_sub_hi && K.nr_subs >= K.leave_sub_lo && K.nr_subs < K.leave_sub_hi);
   unsigned ran = 0;
   for (uint64_t job = s->jc; job && !leave && !(K.stop_after && ran++ == K.stop_after);) {
      uint32_t *hdr = mm_fake_gpu_cpu(m, job, 32);
      if (!hdr)
         break;
      hdr[0] = 0x01;
      uint64_t next;
      memcpy(&next, hdr + 6, sizeof(next));
      job = next == job ? 0 : next;
   }
   K.sync_signalled[s->out_sync] = true;
   return 0;
}

int
drmIoctl(int fd, unsigned long request, void *arg)
{
   if (fd != K_FD)
      return K.bad++, errno = EBADF, -1;
   if (request == DRM_IOCTL_PANFROST_GET_PARAM) {
      struct drm_panfrost_get_param *p = arg;
      K.params++;
      switch (p->param) {
      case DRM_PANFROST_PARAM_GPU_PROD_ID: p->value = MM_GPU_ID >> 16; return 0;
      case DRM_PANFROST_PARAM_GPU_REVISION: p->value = 0x0010; return 0; /* the phone's (N1, 9 December) */
      case DRM_PANFROST_PARAM_TILER_FEATURES: p->value = 0x809; return 0;
      /* what a kernel's threadgroup memory is sized by: the stand-in's own values, not read off the phone */
      case DRM_PANFROST_PARAM_SHADER_PRESENT: p->value = 0x3f3f3f; return 0;
      case DRM_PANFROST_PARAM_MAX_THREADS: p->value = 384; return 0;
      case DRM_PANFROST_PARAM_THREAD_MAX_WORKGROUP_SZ: p->value = 384; return 0;
      case DRM_PANFROST_PARAM_THREAD_FEATURES: p->value = 0x02000000 | 0x8000; return 0;
      default: return errno = EINVAL, -1;
      }
   }
   if (request == DRM_IOCTL_PANFROST_CREATE_BO) {
      struct drm_panfrost_create_bo *c = arg;
      struct mm_bo bo;
      const bool noexec = c->flags & PANFROST_BO_NOEXEC;
      if (c->flags & ~PANFROST_BO_NOEXEC)
         return K.bad++, errno = EINVAL, -1;
      if (!K.mem->gpu.ops->bo_new(K.mem->gpu.impl, c->size, !noexec, "kernel", &bo))
         return errno = ENOMEM, -1;
      c->handle = k_new_handle(&bo, noexec, false);
      c->offset = bo.gpu;
      return c->handle ? 0 : (errno = ENOMEM, -1);
   }
   if (request == DRM_IOCTL_PANFROST_MMAP_BO) {
      struct drm_panfrost_mmap_bo *m = arg;
      struct mm_bo *bo = k_bo(m->handle);
      if (!bo)
         return K.bad++, errno = ENOENT, -1;
      m->offset = (uintptr_t)bo->cpu; /* starbite-drm: the "offset" is the kernel's mapping */
      return 0;
   }
   if (request == DRM_IOCTL_PANFROST_GET_BO_OFFSET) {
      struct drm_panfrost_get_bo_offset *o = arg;
      struct mm_bo *bo = k_bo(o->handle);
      if (!bo)
         return K.bad++, errno = ENOENT, -1;
      o->offset = bo->gpu;
      return 0;
   }
   if (request == DRM_IOCTL_PANFROST_SUBMIT)
      return k_submit(arg);
   if (request == DRM_IOCTL_GEM_CLOSE) {
      struct drm_gem_close *c = arg;
      struct mm_bo *bo = k_bo(c->handle);
      if (!bo)
         return K.bad++, errno = ENOENT, -1;
      K.mem->gpu.ops->bo_free(K.mem->gpu.impl, bo);
      K.live[c->handle - 1] = false;
      return 0;
   }
   K.bad++;
   errno = ENOSYS;
   return -1;
}

int
drmCloseBufferHandle(int fd, uint32_t handle)
{
   if (K.on_close)
      K.on_close(K.on_close_ctx);
   struct drm_gem_close c = {.handle = handle};
   return drmIoctl(fd, DRM_IOCTL_GEM_CLOSE, &c);
}

int
starbite_drm_import_host(int fd, void *addr, uint64_t size, uint32_t *handle)
{
   struct mm_bo bo;
   if (fd != K_FD)
      return K.bad++, errno = EBADF, -1;
   K.imports++;
   if (((uintptr_t)addr | size) & 16383) {
      K.misaligned++;
      return errno = EINVAL, -1;
   }
   if (!K.mem->gpu.ops->bo_import(K.mem->gpu.impl, addr, size, "import", &bo))
      return errno = ENOMEM, -1;
   *handle = k_new_handle(&bo, true, true);
   return *handle ? 0 : (errno = ENOMEM, -1);
}

int
drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle)
{
   if (fd != K_FD || flags || K.nr_syncs + 1 >= K_MAX_SYNCS)
      return K.bad++, errno = EINVAL, -1;
   *handle = ++K.nr_syncs;
   K.sync_live[*handle] = true;
   K.sync_signalled[*handle] = false;
   return 0;
}

int
drmSyncobjDestroy(int fd, uint32_t handle)
{
   if (fd != K_FD || !k_sync(handle))
      return K.bad++, errno = EINVAL, -1;
   K.sync_live[handle] = false;
   return 0;
}

int
drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
               uint32_t *first_signaled)
{
   K.last_timeout = timeout_nsec; /* absolute, CLOCK_MONOTONIC (starbite-drm's relative_timeout()) */
   (void)flags;
   (void)first_signaled;
   if (fd != K_FD)
      return K.bad++, errno = EBADF, -1;
   K.waits++;
   for (unsigned i = 0; i < num_handles; i++) {
      if (!k_sync(handles[i]))
         return K.bad++, errno = EINVAL, -1;
      if (!K.sync_signalled[handles[i]])
         return errno = ETIME, -1;
   }
   return 0;
}

static struct mm_fake_gpu *
kernel_memory(struct NmbDevice *d)
{
   (void)d;
   return K.mem;
}

static void
k_reset(void)
{
   if (K.mem)
      mm_fake_gpu_destroy(K.mem);
   memset(&K, 0, sizeof(K));
   K.fd = -1;
   K.mem = mm_fake_gpu_new();
}

static void
test_frame_on_drm(void)
{
   k_reset();
   mm_test_frame("panfrost", kernel_memory);

   CHECK(K.params == 7, "GET_PARAM: product, revision, tiler features, then cores and thread limits (%u)", K.params);
   CHECK(K.bad == 0, "%u requests the kernel would refuse", K.bad);
   CHECK(K.imports == 1 && K.misaligned == 0, "one IMPORT_HOST, 16 KiB aligned (%u, %u misaligned)", K.imports,
         K.misaligned);
   unsigned exec = 0, data = 0;
   for (unsigned i = 0; i < K.nr_bos; i++) {
      exec += !K.noexec[i];
      data += K.noexec[i] && !K.imported[i];
   }
   CHECK(exec >= 1 && data >= 3, "code in executable buffers only (%u code, %u data)", exec, data);

   CHECK(K.nr_subs == 2, "one pass: two SUBMITs (%u)", K.nr_subs);
   if (K.nr_subs == 2) {
      const struct k_submit *v = &K.sub[0], *f = &K.sub[1];
      CHECK(v->requirements == 0 && v->in_count == 0 && v->jc, "the vertex/tiler chain first, waiting on nothing");
      CHECK(f->requirements == PANFROST_JD_REQ_FS && f->jc, "then the fragment chain, as fragment work");
      CHECK(f->in_count == 1 && f->in0 == v->out && f->in_signalled, "the fragment chain waits on the first's sync");
      CHECK(v->bos_ok && f->bos_ok && v->bo_count > 3, "every live buffer in each list, once (%u)", v->bo_count);
   }
   CHECK(k_live_bos() == 0, "every buffer closed with the device (%u left)", k_live_bos());
   CHECK(K.fd > 0 && fcntl(K.fd, F_GETFD) == -1, "the descriptor closed with the device");
   unsigned syncs = 0;
   for (unsigned i = 0; i < K_MAX_SYNCS; i++)
      syncs += K.sync_live[i];
   CHECK(syncs == 0, "every sync object destroyed with the device (%u left)", syncs);
}

static void
test_failures(void)
{
   k_reset();
   K.no_device = true;
   CHECK(!mmd_device_open("panfrost", NULL) && strstr(mmd_last_error(), "no Panfrost device"),
         "no device: %s", mmd_last_error());

   k_reset();
   struct mm_gpu *g = mm_drm_gpu_open();
   CHECK(g && g->gpu_id == MM_GPU_ID && g->tiler_features == 0x809, "the GPU's id and tiler features");
   if (!g)
      return;
   struct mm_bo bo;
   CHECK(g->ops->bo_new(g->impl, 4096, false, "t", &bo) && bo.cpu && bo.gpu, "a buffer");
   uint64_t seqno = 0;
   CHECK(g->ops->submit(g->impl, bo.gpu, 0, &seqno) && g->ops->wait(g->impl, seqno, 1000000) == 0,
         "a vertex-only submission completes");
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   const int64_t now = (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
   CHECK(K.last_timeout >= now + 900000 && K.last_timeout <= now + 1000000, "a 1 ms wait: an absolute deadline 1 ms on (%lld)",
         (long long)(K.last_timeout - now));
   CHECK(g->ops->wait(g->impl, seqno, UINT64_MAX) == 0 && K.last_timeout == INT64_MAX, "no timeout: INT64_MAX");
   CHECK(g->ops->wait(g->impl, seqno + 1, 0) == -1, "a wait for a submission never made fails");
   /* Imported pages are cached and the Mali does not snoop: their lines are cleaned and invalidated around the GPU. */
   void *host = aligned_alloc(16384, 32768);
   struct mm_bo hb;
   struct mm_drm_stats st0, st1;
   mm_drm_gpu_stats(g, &st0);
   CHECK(host && g->ops->bo_import(g->impl, host, 32768, "host", &hb) && hb.imported, "a no-copy buffer");
   CHECK(g->ops->submit(g->impl, bo.gpu, 0, &seqno) && g->ops->wait(g->impl, seqno, 1000000) == 0, "a submission");
   mm_drm_gpu_stats(g, &st1);
   CHECK(st1.host_syncs - st0.host_syncs == 2 && st1.host_sync_bytes - st0.host_sync_bytes == 2 * 32768,
         "the imported pages synced before the submit and after the wait (%llu, %llu bytes)",
         (unsigned long long)(st1.host_syncs - st0.host_syncs), (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));
   CHECK(st1.submits - st0.submits == 1 && st1.waits - st0.waits == 1 && st1.last_submit_vtc == 0 && st1.last_wait == 0,
         "the submit and wait return values kept for mmtest --verbose");
   /* M2: the caller syncs a pass's ranges (sync_by_caller): submit and wait sync nothing, ops->sync only the part of
    * each import a range covers (here the second 16 KiB of the 32, and a range in no import). */
   g->sync_by_caller = true;
   mm_drm_gpu_stats(g, &st0);
   CHECK(g->ops->submit(g->impl, bo.gpu, 0, &seqno) && g->ops->wait(g->impl, seqno, 1000000) == 0, "a submission");
   const struct mm_range part[2] = {{.gpu = hb.gpu + 16384, .size = 65536, .written = true}, {.gpu = bo.gpu, .size = 64}};
   g->ops->sync(g->impl, part, 2);
   mm_drm_gpu_stats(g, &st1);
   CHECK(st1.host_syncs - st0.host_syncs == 1 && st1.host_sync_bytes - st0.host_sync_bytes == 16384,
         "synced by the caller: only the range's part of the import (%llu, %llu bytes)",
         (unsigned long long)(st1.host_syncs - st0.host_syncs), (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));
   g->ops->sync(g->impl, NULL, 0);
   mm_drm_gpu_stats(g, &st0);
   CHECK(st0.host_sync_bytes - st1.host_sync_bytes == 32768, "synced by the caller, every import: all of it");
   g->sync_by_caller = false;
   g->ops->bo_free(g->impl, &hb);
   free(host);
   K.fail_submit = true;
   CHECK(!g->ops->submit(g->impl, 0, bo.gpu, &seqno) && strstr(mm_last_error(), "SUBMIT of the fragment chain"),
         "a refused SUBMIT: %s", mm_last_error());
   K.fail_submit = false;
   /* N9: newBufferWithBytesNoCopy: lengths that are not whole 16 KiB pages (4096 to 1478656 bytes) were refused by
    * StarbiteMali's IMPORT_HOST. The kernel gets the 16 KiB window around them, the buffer is the caller's bytes. */
   char *pages = aligned_alloc(16384, 49152);
   for (unsigned i = 0; pages && i < 49152; i++)
      pages[i] = (char)(i * 7 + 1);
   const struct {
      uint64_t at, size, window;
   } odd[] = {{0, 4096, 16384}, {0, 8192, 16384}, {4096, 8192, 16384}, {12288, 8192, 32768}, {0, 40960, 49152},
              {0, 16384, 16384}};
   for (unsigned i = 0; pages && i < sizeof(odd) / sizeof(odd[0]); i++) {
      struct mm_bo imp;
      const unsigned imports0 = K.imports, misaligned0 = K.misaligned;
      CHECK(g->ops->bo_import(g->impl, pages + odd[i].at, odd[i].size, "odd", &imp) && imp.imported &&
               imp.cpu == pages + odd[i].at && imp.size == odd[i].size,
            "%llu bytes at +%llu imported: %s", (unsigned long long)odd[i].size, (unsigned long long)odd[i].at,
            mm_last_error());
      CHECK(K.imports - imports0 == 1 && K.misaligned == misaligned0, "through one whole-page IMPORT_HOST");
      const struct mm_bo *k = mm_fake_gpu_find(K.mem, imp.gpu - odd[i].at % 16384, odd[i].window);
      CHECK(k && k->size == odd[i].window && k->cpu == pages + odd[i].at - odd[i].at % 16384,
            "the kernel's buffer is the %llu-byte window", (unsigned long long)odd[i].window);
      const char *seen = mm_fake_gpu_cpu(K.mem, imp.gpu, odd[i].size);
      CHECK(seen == pages + odd[i].at && seen[odd[i].size - 1] == pages[odd[i].at + odd[i].size - 1],
            "the buffer's GPU address is the caller's first byte, its last byte the caller's last");
      mm_drm_gpu_stats(g, &st0);
      const struct mm_range all = {.gpu = imp.gpu - 65536, .size = 1u << 20};
      g->sync_by_caller = true;
      g->ops->sync(g->impl, &all, 1);
      g->sync_by_caller = false;
      mm_drm_gpu_stats(g, &st1);
      CHECK(st1.host_sync_bytes - st0.host_sync_bytes == odd[i].size, "cache maintenance of the caller's bytes only (%llu)",
            (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));
      const unsigned live = k_live_bos();
      g->ops->bo_free(g->impl, &imp);
      CHECK(k_live_bos() == live - 1, "freed by its own address");
      /* twin: the caller's range as it is, which is what N9 asked: the stand-in kernel refuses it like StarbiteMali */
      uint32_t h = 0;
      if (odd[i].size % 16384 || odd[i].at % 16384)
         CHECK(starbite_drm_import_host(K_FD, pages + odd[i].at, odd[i].size, &h) == -1 && errno == EINVAL &&
                  K.misaligned == misaligned0 + 1,
               "twin: the raw %llu bytes refused by the kernel", (unsigned long long)odd[i].size);
   }
   free(pages);
   g->ops->bo_free(g->impl, &bo);
   mm_drm_gpu_close(g);
   CHECK(k_live_bos() == 0 && K.bad == 0, "closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* mm_log's lines (mm_set_log_hook), as the frontend's console gets them */
static struct {
   char text[16384];
   unsigned lines;
} L;

static void
k_log(const char *line)
{
   const size_t n = strlen(L.text);
   snprintf(L.text + n, sizeof(L.text) - n, "%s\n", line);
   L.lines++;
}

static void
k_log_reset(void)
{
   L.text[0] = 0;
   L.lines = 0;
}

/* N10: N9's hang (the kernel: "async chain ... req 0 FAILED after 2000 ms: js_status 0x8", every frame; mali-metal:
 * "a job of pass 0 did not complete") said nothing of which job. Now the first such pass of a process is reported,
 * whatever MM_VERBOSE says: here the stand-in GPU stops part way through a chain of three draws, as a GPU that hangs
 * on one job leaves its header and every later one unwritten. */
static void
test_hang_report(void)
{
   k_reset();
   mm_set_log_hook(k_log);
   mm_hang_report_rearm();
   NmbDevice *dev = mmd_device_open("panfrost", NULL);
   CHECK(dev != NULL, "a device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbLibrary *lib = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_vs_pos_uv") : NULL;
   NmbFunction *fs = lib ? mmd_function_new(lib, "mm_fs_solid") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(vbo && target && rp, "objects: %s", mmd_last_error());
   /* stop_after: 0 every job done; 2: draw 0's two jobs, then draw 1's vertex job hangs; 3: its tiler job; the
    * last round hangs again, and says nothing (once a process) */
   const struct {
      unsigned stop;
      const char *first_bad, *draw;
      unsigned lines_after;
   } rounds[] = {
      {0, NULL, NULL, 0},
#if PAN_ARCH >= 9 /* a job a draw */
      {1, "vertex/tiler job 1 at", "the job's draw 1 of 3", 1},
      {2, "vertex/tiler job 2 at", "the job's draw 2 of 3", 1},
      {1, NULL, NULL, 0},
#else
      {2, "vertex/tiler job 2 at", "the vertex job's draw 1 of 3", 1},
      {3, "vertex/tiler job 3 at", "the tiler job's draw 1 of 3", 1},
      {2, NULL, NULL, 0},
#endif
   };
   for (unsigned r = 0; r < sizeof(rounds) / sizeof(rounds[0]) && rp; r++) {
      if (r == 2)
         mm_hang_report_rearm();
      k_log_reset();
      K.stop_after = rounds[r].stop;
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = 64, .height = 32};
      pass.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
      NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
      CHECK(enc && mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
               mmd_render_draw(enc, 4, 0, 4, 1, 0) && mmd_render_draw(enc, 4, 0, 4, 3, 0) &&
               mmd_render_draw(enc, 4, 1, 3, 1, 0) && mmd_encoder_end(enc) && mmd_command_buffer_commit(cb) &&
               mmd_command_buffer_wait(cb, 1000) == 0,
            "three draws committed: %s", mmd_last_error());
      const bool failed = mmd_command_buffer_status(cb) == 5;
      CHECK(failed == (rounds[r].stop != 0), "round %u: %s", r, failed ? "failed" : "completed");
      if (rounds[r].first_bad) {
         char want[96];
         snprintf(want, sizeof(want), "%s", rounds[r].first_bad);
         const char *bad = strstr(L.text, "<- the first not done");
         const char *line = bad;
         while (line && line > L.text && line[-1] != '\n')
            line--;
         CHECK(bad && strstr(line, want) && strstr(line, "index ") && strstr(line, "(not run)"),
               "round %u: the first unfinished job named (%s):\n%s", r, want, L.text);
         CHECK(strstr(L.text, rounds[r].draw) && strstr(L.text, "built-in / built-in"),
               "round %u: and its draw (%s) and pipeline", r, rounds[r].draw);
         CHECK(strstr(L.text, "pass 0 of 1 of command buffer") && strstr(L.text, PAN_ARCH >= 9 ? "3 draws, 4 jobs" : "3 draws, 7 jobs") &&
                  strstr(L.text, "target 0: format") && strstr(L.text, "tiler: heap 0x") &&
                  strstr(L.text, "fragment chain 0x"),
               "round %u: the pass, its target, the tiler heap and both chains:\n%s", r, L.text);
         char counts[64];
         const unsigned jobs = PAN_ARCH >= 9 ? 3 : 6;
         snprintf(counts, sizeof(counts), "%u jobs, %u done, %u not run", jobs, rounds[r].stop, jobs - rounds[r].stop);
         CHECK(strstr(L.text, counts), "round %u: the chain's jobs counted (%s)", r, counts);
         /* twin: the draw the report blames is the one whose job hung, not the one before or after */
         CHECK(!strstr(L.text, "draw 0 of 3:") && !strstr(L.text, strstr(rounds[r].draw, "draw 1") ? "draw 2 of 3:" : "draw 1 of 3:"),
               "round %u: no other draw blamed", r);
      } else {
         CHECK(!strstr(L.text, "hang:"), "round %u: no report (%u lines)", r, L.lines);
      }
      mmd_command_buffer_release(cb);
   }
   K.stop_after = 0;
   /* the instanced draw's padded size and its encoding, as the report gives them */
   if (rp) {
      mm_hang_report_rearm();
      k_log_reset();
      K.stop_after = PAN_ARCH >= 9 ? 1 : 2;
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = 64, .height = 32};
      pass.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
      NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
      CHECK(enc && mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
               mmd_render_draw(enc, 4, 0, 4, 1, 0) && mmd_render_draw(enc, 4, 0, 13, 5, 0) && mmd_encoder_end(enc) &&
               mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
            "an instanced draw committed: %s", mmd_last_error());
      CHECK(strstr(L.text, PAN_ARCH >= 9 ? "vertices 0+13, instances 5" : "vertices 0+13, instances 5 (padded 14)") &&
               (PAN_ARCH >= 9 || strstr(L.text, "invocation: 65 invocations")),
            "the hung draw's instances, padded size and invocations:\n%s", L.text);
      mmd_command_buffer_release(cb);
      K.stop_after = 0;
   }
   mm_set_log_hook(NULL);
   free(rpd);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_texture_release(target);
   mmd_buffer_release(vbo);
   mmd_queue_release(q);
   mmd_device_release(dev);
   CHECK(k_live_bos() == 0, "closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* N10: the experiment switches (mtl2-env lines): each leaves out what it names and nothing else, and none set is
 * N9's driver. */
/* N10.1: mm_log's lines (the hang report) also go to MM_LOG_FILE when it is set, hook or none: on the phone the hook was
 * never found (the library's export list lacked it) and the report went to standard error. Twin: without MM_LOG_FILE the
 * file is not written. */
static char log_copy_seen[256];
static void
log_copy_hook(const char *line)
{
   snprintf(log_copy_seen, sizeof(log_copy_seen), "%s", line);
}

static void
test_log_copy(void)
{
   char path[] = "/tmp/mm-logcopy-XXXXXX";
   const int fd = mkstemp(path);
   if (fd >= 0)
      close(fd);
   for (unsigned twin = 0; twin < 2; twin++) {
      if (twin)
         unsetenv("MM_LOG_FILE");
      else
         setenv("MM_LOG_FILE", path, 1);
      mm_switches_reread();
      log_copy_seen[0] = 0;
      mm_set_log_hook(log_copy_hook);
      mm_log("mali-metal: hang: probe %u", twin);
      mm_set_log_hook(NULL);
      mm_log("mali-metal: hang: probe %u, no hook", twin);
      char text[512] = "";
      FILE *f = fopen(path, "r");
      if (f) {
         text[fread(text, 1, sizeof(text) - 1, f)] = 0;
         fclose(f);
      }
      CHECK(!strcmp(log_copy_seen, twin ? "mali-metal: hang: probe 1" : "mali-metal: hang: probe 0"),
            "log copy %u: the hook saw \"%s\"", twin, log_copy_seen);
      if (!twin)
         CHECK(strstr(text, "mali-metal: hang: probe 0\n") && strstr(text, "mali-metal: hang: probe 0, no hook\n"),
               "MM_LOG_FILE has mm_log's lines, with and without a hook: %.200s", text);
      else
         CHECK(!strstr(text, "probe 1"), "twin: without MM_LOG_FILE the file was written: %.200s", text);
   }
   unlink(path);
   mm_switches_reread();
}

static void
test_switches(void)
{
   k_reset();
   NmbDevice *dev = mmd_device_open("panfrost", NULL);
   CHECK(dev != NULL, "a device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   const uint16_t idx[4] = {0, 1, 2, 3};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v), *ibo = mmd_buffer_new(dev, sizeof(idx), 0, idx);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbLibrary *lib = mmd_library_new(dev, MM_BUILTIN_LIBRARY, strlen(MM_BUILTIN_LIBRARY), false);
   NmbFunction *vs = lib ? mmd_function_new(lib, "mm_vs_pos_uv") : NULL;
   NmbFunction *fs = lib ? mmd_function_new(lib, "mm_fs_solid") : NULL;
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   CHECK(vbo && ibo && target && rp, "objects: %s", mmd_last_error());
   char logpath[] = "/tmp/mm-switch-XXXXXX";
   const int lfd = mkstemp(logpath);
   if (lfd >= 0)
      close(lfd);
   /* name=value pairs (NULL: none set), the draws and jobs one command buffer of four draws -- plain, instanced,
    * indexed, plain -- encodes in its only pass, and its passes run */
   const struct {
      const char *env[3];
      unsigned draws, jobs;
   } cases[] = {
      {{NULL}, 4, 9},
      {{"MM_DRAW_LIMIT=1"}, 1, 3},
      {{"MM_SKIP_INSTANCED=1"}, 3, 7},
      {{"MM_SKIP_INDEXED=1"}, 3, 7},
      {{"MM_SKIP_PIPELINES=nothing,mm_vs"}, 4, 9}, /* built-ins are named "built-in": nothing left out */
      {{"MM_SKIP_PIPELINES=nothing,built-in"}, 0, 1},
      {{"MM_NO_TILER=1"}, 4, 5},
      {{"MM_SKIP_INSTANCED=1", "MM_SKIP_INDEXED=1", "MM_DRAW_LIMIT=2"}, 1, 3}, /* the limit counts Metal's draws */
      {{"MM_VERBOSE=1", "MM_LOG_FILE=", "MM_TILER_HEAP_MB=32"}, 4, 9},
      {{NULL}, 4, 9}, /* twin: everything back */
   };
   const char *names[] = {"MM_DRAW_LIMIT", "MM_SKIP_INSTANCED", "MM_SKIP_INDEXED", "MM_SKIP_PIPELINES", "MM_NO_TILER",
                          "MM_VERBOSE", "MM_LOG_FILE", "MM_TILER_HEAP_MB"};
   for (unsigned c = 0; c < sizeof(cases) / sizeof(cases[0]) && rp; c++) {
      for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
         unsetenv(names[i]);
      for (unsigned i = 0; i < 3 && cases[c].env[i]; i++) {
         char nv[128];
         snprintf(nv, sizeof(nv), "%s%s", cases[c].env[i], strcmp(cases[c].env[i], "MM_LOG_FILE=") ? "" : logpath);
         char *eq = strchr(nv, '=');
         *eq = 0;
         setenv(nv, eq + 1, 1);
      }
      mm_verbose = 0;
      mm_switches_reread();
      K.nr_subs = 0; /* the stand-in's record of submissions: not looked at here, and finite */
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = 64, .height = 32};
      pass.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
      NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
      CHECK(enc && mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
               mmd_render_draw(enc, 4, 0, 4, 1, 0) && mmd_render_draw(enc, 4, 0, 4, 3, 0) &&
               mmd_render_draw_indexed(enc, 4, 4, 0, ibo, 0, 1, 0, 0) && mmd_render_draw(enc, 4, 1, 3, 1, 0),
            "case %u: four draws: %s", c, mmd_last_error());
      struct mm_pass_stats st = {0};
      mm_objects_encoder_stats(enc, &st);
      const unsigned jobs = PAN_ARCH >= 9 ? cases[c].draws + 1 /* a job a draw, and the fragment job */ : cases[c].jobs;
      CHECK(st.draws == cases[c].draws && st.jobs + 1 == jobs,
            "case %u (%s): %u draws and %u jobs encoded (want %u, %u)", c, cases[c].env[0] ? cases[c].env[0] : "none",
            st.draws, st.jobs + 1, cases[c].draws, jobs);
      CHECK(mmd_encoder_end(enc) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 &&
               mmd_command_buffer_status(cb) == 4,
            "case %u: completed (%llu)", c, (unsigned long long)mmd_command_buffer_status(cb));
      char err[256] = "";
      mmd_command_buffer_error(cb, err, sizeof(err));
      CHECK(!err[0], "case %u: %s", c, err);
      mmd_command_buffer_release(cb);
   }
   FILE *lf = fopen(logpath, "r");
   char text[4096] = "";
   if (lf) {
      text[fread(text, 1, sizeof(text) - 1, lf)] = 0;
      fclose(lf);
   }
   CHECK(strstr(text, "mali-metal: pass 0: 4 draws"), "MM_VERBOSE's lines in MM_LOG_FILE: %.200s", text);
   unlink(logpath);
   for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++)
      unsetenv(names[i]);
   mm_verbose = 0;
   mm_switches_reread();
   free(rpd);
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lib);
   mmd_texture_release(target);
   mmd_buffer_release(vbo);
   mmd_buffer_release(ibo);
   mmd_queue_release(q);
   mmd_device_release(dev);
   CHECK(k_live_bos() == 0, "closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* A pass whose jobs the GPU did not finish fails its command buffer by name (the phone's first runs said "faults 0"). */
static void
test_unfinished_jobs(void)
{
   k_reset();
   NmbDevice *dev = mmd_device_open("panfrost", NULL);
   CHECK(dev != NULL, "a device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   const uint32_t w = 64, h = 32, pitch = (uint32_t)mmd_device_linear_bytes_per_row(dev, 80, w);
   void *mem = aligned_alloc(16384, 16384);
   NmbBuffer *buf = mmd_buffer_new_no_copy(dev, mem, 16384, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = w, .height = h, .levels = 1, .samples = 1};
   NmbTexture *tex = buf ? mmd_texture_new_on_buffer(buf, &td, 0, pitch, true) : NULL;
   mm_set_log_hook(k_log);
   for (unsigned leave = 0; leave < 2 && tex; leave++) {
      K.leave_jobs = leave;
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {.width = w, .height = h};
      pass.colors[0] = (struct NmbPassAttachment){.texture = tex, .load = 2, .store = 1, .clear = {0, 0, 0, 1}};
      NmbEncoder *enc = mmd_render_encoder_new(cb, &pass);
      CHECK(enc && mmd_encoder_end(enc) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0,
            "a clear committed");
      char err[160] = "";
      mmd_command_buffer_error(cb, err, sizeof(err));
      if (leave)
         CHECK(mmd_command_buffer_status(cb) == 5 && strstr(err, "did not complete"),
               "a job the GPU left unfinished fails the command buffer: %s", err);
      else
         CHECK(mmd_command_buffer_status(cb) == 4, "jobs the GPU marked done complete it (%s)", err);
      mmd_command_buffer_release(cb);
   }
   K.leave_jobs = false;
   mm_set_log_hook(NULL);
   mmd_texture_release(tex);
   mmd_buffer_release(buf);
   free(mem);
   mmd_queue_release(q);
   mmd_device_release(dev);
   CHECK(k_live_bos() == 0, "closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* Twin of the backend's 1024-buffer limit: a session's live buffers and textures are more than that (each its own
 * buffer, and backboardd's layers are many); the list grows now. */
static void
test_many_buffers(void)
{
   k_reset();
   struct mm_gpu *g = mm_drm_gpu_open();
   CHECK(g, "the backend: %s", mmd_last_error());
   if (!g)
      return;
   enum { N = 1100 };
   struct mm_bo *bos = calloc(N, sizeof(*bos));
   unsigned made = 0;
   for (unsigned i = 0; i < N; i++)
      made += g->ops->bo_new(g->impl, 4096, false, "n9", &bos[i]);
   CHECK(made == N, "%u of %u live buffers (it stopped at 1024): %s", made, N, mmd_last_error());
   CHECK(k_live_bos() == made, "each one the kernel's (%u)", k_live_bos());
   for (unsigned i = 0; i < made; i++)
      g->ops->bo_free(g->impl, &bos[i]);
   CHECK(k_live_bos() == 0, "every one closed (%u left)", k_live_bos());
   free(bos);
   mm_drm_gpu_close(g);
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}


/* DC CIVAC's access check on the host: every 64-byte line read (DC CIVAC from EL0 faults where the process may not
 * read, as backboardd's did). */
static void
k_touch_lines(const void *cpu, uint64_t size)
{
   for (uintptr_t a = (uintptr_t)cpu & ~(uintptr_t)63; a < (uintptr_t)cpu + size; a += 64)
      (void)*(volatile const char *)a;
}

static void
k_fault(int sig)
{
   _exit(100 + sig);
}

/* In a child: the cache maintenance through k_touch_lines; how the child ended (the fault's signal, or 0). */
static int
k_walk_in_child(struct mm_gpu *g, const char *buf, uint64_t size, int how)
{
   fflush(NULL);
   const pid_t pid = fork();
   if (pid == 0) {
      /* the fault as an exit status (a sanitizer's handler would report it its own way) */
      struct sigaction sa = {.sa_handler = k_fault};
      sigaction(SIGSEGV, &sa, NULL);
      sigaction(SIGBUS, &sa, NULL);
      mm_cache_clean_hook = k_touch_lines;
      if (how == 0)
         mm_cache_clean_invalidate(buf, size); /* the walk before N10.2: the length as listed */
      else if (how == 1)
         mm_cache_clean_invalidate_mapped(buf, size, NULL);
      else
         g->ops->sync(g->impl, NULL, 0); /* every imported buffer, whole: N10.1's crash site */
      _exit(0);
   }
   int status = 0;
   if (pid < 0 || waitpid(pid, &status, 0) != pid)
      return -1;
   return WIFSIGNALED(status) ? WTERMSIG(status) : WEXITSTATUS(status) > 100 ? WEXITSTATUS(status) - 100 : WEXITSTATUS(status) ? 1000 : 0;
}

/* N10.1: backboardd's completion thread took SIGSEGV in DC CIVAC (mm_cache_clean_invalidate <- drm_host_sync_ranges <-
 * drm_sync <- mo_complete): a pass of more than 128 ranges synced the whole of every imported buffer of the process,
 * one of them 1.13 MiB at an address where only 80 KiB of something else was mapped by then -- its owner had unmapped
 * it while the buffer was still listed. A buffer with a guard page after it, then its owner unmapping its tail, stand
 * in for that: the import refuses a length past the mapping, every walk stops where the mapping does. Twins: the walk
 * as it was faults on the same memory, and nothing is trimmed while it is all mapped. */
static void
test_unmapped_import(void)
{
   k_reset();
   struct mm_gpu *g = mm_drm_gpu_open();
   CHECK(g, "the backend: %s", mmd_last_error());
   if (!g)
      return;
   const size_t P = 16384;
   char *raw = mmap(NULL, 6 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   CHECK(raw != MAP_FAILED, "memory");
   if (raw == MAP_FAILED)
      return;
   char *buf = (char *)(((uintptr_t)raw + P - 1) & ~(uintptr_t)(P - 1)); /* 3 pages, then the guard */
   memset(buf, 0x5a, 3 * P);
   CHECK(mprotect(buf + 3 * P, P, PROT_NONE) == 0, "the guard page");
   CHECK(mm_readable_bytes(buf, 4 * P) == 3 * P && mm_readable_bytes(buf, 3 * P) == 3 * P,
         "readable: up to the guard (%llu)", (unsigned long long)mm_readable_bytes(buf, 4 * P));

   struct mm_drm_stats st0, st1;
   struct mm_bo past = {0}, bo = {0};
   const unsigned imports0 = K.imports;
   CHECK(!g->ops->bo_import(g->impl, buf, 4 * P, "past", &past) &&
            strstr(mm_last_error(), "only the first 49152 are mapped readable") && K.imports == imports0,
         "an import of a length past the mapping: refused before the kernel (%s)", mm_last_error());
   CHECK(g->ops->bo_import(g->impl, buf, 3 * P, "n10.1", &bo), "twin: the buffer's own length imports: %s",
         mm_last_error());

   /* all mapped: every byte cleaned, nothing skipped; the walk as it was is fine too (twin) */
   g->sync_by_caller = true;
   mm_drm_gpu_stats(g, &st0);
   g->ops->sync(g->impl, NULL, 0);
   mm_drm_gpu_stats(g, &st1);
   CHECK(st1.host_sync_bytes - st0.host_sync_bytes == 3 * P && st1.host_sync_unmapped == st0.host_sync_unmapped,
         "all mapped: %llu bytes cleaned (want %llu), %llu skipped",
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes), (unsigned long long)(3 * P),
         (unsigned long long)(st1.host_sync_unmapped - st0.host_sync_unmapped));
   CHECK(k_walk_in_child(g, buf, 3 * P, 0) == 0 && k_walk_in_child(g, buf, 3 * P, 2) == 0,
         "twin: while it is all mapped, every walk reads every line");

   /* its owner unmaps pages 1 and 2 while the buffer is still listed */
   CHECK(munmap(buf + P, 2 * P) == 0, "the owner unmaps the tail");
   mm_drm_gpu_stats(g, &st0);
   g->ops->sync(g->impl, NULL, 0);
   const struct mm_range whole = {.gpu = bo.gpu, .size = 3 * P, .written = true};
   g->ops->sync(g->impl, &whole, 1);
   const struct mm_range head = {.gpu = bo.gpu, .size = P, .written = true};
   g->ops->sync(g->impl, &head, 1);
   mm_drm_gpu_stats(g, &st1);
   CHECK(st1.host_sync_bytes - st0.host_sync_bytes == 3 * P && st1.host_sync_unmapped - st0.host_sync_unmapped == 4 * P,
         "unmapped tail: the whole walk, the buffer's range and its head cleaned %llu bytes (want %llu: the head "
         "each time), %llu skipped (want %llu)",
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes), (unsigned long long)(3 * P),
         (unsigned long long)(st1.host_sync_unmapped - st0.host_sync_unmapped), (unsigned long long)(4 * P));
   CHECK(k_walk_in_child(g, buf, 3 * P, 1) == 0 && k_walk_in_child(g, buf, 3 * P, 2) == 0,
         "the walks touch only the mapped head");
   const int as_was = k_walk_in_child(g, buf, 3 * P, 0);
   CHECK(as_was == SIGSEGV || as_was == SIGBUS, "twin: the walk as it was faults there (N10.1), ended by %d", as_was);

   /* something else mapped at page 1 by then, unreadable (N10.1: 80 KiB of another mapping): not touched either */
   char *other = mmap(buf + P, P, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
   CHECK(other == buf + P, "another mapping at page 1");
   mm_drm_gpu_stats(g, &st0);
   g->ops->sync(g->impl, NULL, 0);
   mm_drm_gpu_stats(g, &st1);
   CHECK(st1.host_sync_bytes - st0.host_sync_bytes == P && st1.host_sync_unmapped - st0.host_sync_unmapped == 2 * P,
         "an unreadable mapping in the buffer's place: %llu cleaned, %llu skipped",
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes),
         (unsigned long long)(st1.host_sync_unmapped - st0.host_sync_unmapped));
   CHECK(k_walk_in_child(g, buf, 3 * P, 2) == 0, "the whole walk does not read it");
   g->sync_by_caller = false;

   g->ops->bo_free(g->impl, &bo);
   munmap(raw, 6 * P);
   mm_drm_gpu_close(g);
   CHECK(k_live_bos() == 0 && K.bad == 0, "closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* P1: a multi-pass pure-GPU command buffer waits once for the whole run (not once per pass); twin A: an intervening CPU
 * blit splits it into two waits; twin B: a job left incomplete on pass 1 of 3 still names pass 1 in the hang report. */
static void
test_chained_passes(void)
{
   k_reset();
   NmbDevice *dev = mmd_device_open("panfrost", NULL);
   CHECK(dev != NULL, "chained drm device: %s", mmd_last_error());
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbBuffer *b0 = mmd_buffer_new(dev, 64, 0, NULL);
   NmbBuffer *b1 = mmd_buffer_new(dev, 64, 0, NULL);
   CHECK(q && target && b0 && b1, "chained drm objects");

   for (unsigned split = 0; split < 2 && q && target && b0 && b1; split++) {
      K.nr_subs = K.waits = 0;
      struct mm_drm_stats st0, st1;
      mm_drm_gpu_stats(mm_objects_gpu(dev), &st0);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor rp = {.width = 64, .height = 32};
      rp.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
      for (unsigned p = 0; p < 3; p++) {
         if (split && p == 1) {
            NmbEncoder *be = mmd_blit_encoder_new(cb);
            CHECK(be && mmd_blit_copy_buffer(be, b0, 0, b1, 0, 16) && mmd_encoder_end(be), "split blit");
         }
         NmbEncoder *enc = mmd_render_encoder_new(cb, &rp);
         CHECK(enc && mmd_encoder_end(enc), "chained pass %u", p);
      }
      CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 && mmd_command_buffer_status(cb) == 4,
            "chained cb completed (split=%u)", split);
      mm_drm_gpu_stats(mm_objects_gpu(dev), &st1);
      CHECK(st1.submits - st0.submits == 3 && st1.waits - st0.waits == (split ? 2u : 1u) &&
               K.waits == (split ? 2u : 1u),
            "3 passes: 3 submits, %u wait(s) (split=%u: got %u waits)", split ? 2u : 1u, split, K.waits);
      mmd_command_buffer_release(cb);
   }

   /* Twin B: middle pass (pass 1 of 3) leaves its fragment chain unwritten -> blames pass 1 of 3. */
   if (q && target) {
      K.nr_subs = K.waits = 0;
      K.leave_sub_lo = 2;
      K.leave_sub_hi = 3; /* sub 2 = pass 1's fragment submit (no vtc on a clear pass) */
      mm_set_log_hook(k_log);
      mm_hang_report_rearm();
      k_log_reset();
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor rp = {.width = 64, .height = 32};
      rp.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
      for (unsigned p = 0; p < 3; p++)
         CHECK(mmd_encoder_end(mmd_render_encoder_new(cb, &rp)), "fault pass %u", p);
      CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0, "faulted cb waited");
      char err[160] = "";
      mmd_command_buffer_error(cb, err, sizeof(err));
      CHECK(mmd_command_buffer_status(cb) == 5 && strstr(err, "pass 1 did not complete") &&
               strstr(L.text, "pass 1 of 3"),
            "chaining blames the middle pass that stalled: %s | %.120s", err, L.text);
      K.leave_sub_lo = K.leave_sub_hi = 0;
      mm_set_log_hook(NULL);
      mmd_command_buffer_release(cb);
   }

   mmd_buffer_release(b1);
   mmd_buffer_release(b0);
   mmd_texture_release(target);
   mmd_queue_release(q);
   mmd_device_release(dev);
   CHECK(k_live_bos() == 0, "chained drm closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* Item 2: import cache keyed by address+length with VM mapping check (no duplicate IMPORT_HOST for live imports);
 * twin A: owner unmap+remap at the exact same VA invalidates the cached association and triggers a fresh import;
 * twin B: tail unmap is refused before IMPORT_HOST; perf log reports exact per-frame kernel calls and sync bytes. */
static void
test_import_cache(void)
{
   k_reset();
   NmbDevice *dev = mmd_device_open("panfrost", NULL);
   struct mm_gpu *g = dev ? mm_objects_gpu(dev) : NULL;
   CHECK(dev && g, "import cache device: %s", mmd_last_error());
   if (!dev || !g)
      return;

   const size_t P = 16384;
   char pA[] = "/tmp/mm-impA-XXXXXX", pB[] = "/tmp/mm-impB-XXXXXX";
   const int fdA = mkstemp(pA), fdB = mkstemp(pB);
   CHECK(fdA >= 0 && fdB >= 0 && ftruncate(fdA, 4 * P) == 0 && ftruncate(fdB, 4 * P) == 0, "backing files");
   unlink(pA);
   unlink(pB);
   void *va = mmap(NULL, 4 * P, PROT_READ | PROT_WRITE, MAP_SHARED, fdA, 0);
   CHECK(va != MAP_FAILED, "mapped A");

   struct mm_drm_stats st0, st1;
   const unsigned base_bos = k_live_bos();
   mm_drm_gpu_stats(g, &st0);
   struct mm_bo b1 = {0}, b2 = {0}, b3 = {0};
   CHECK(g->ops->bo_import(g->impl, va, 3 * P, "a1", &b1) && g->ops->bo_import(g->impl, va, 3 * P, "a2", &b2),
         "two live imports of the same mapping");
   mm_drm_gpu_stats(g, &st1);
   CHECK(b1.gpu == b2.gpu && K.imports == 1 && st1.imports - st0.imports == 1 && st1.import_hits - st0.import_hits == 1 &&
            k_live_bos() == base_bos + 1,
         "cache hit: 1 IMPORT_HOST, 1 hit, same GPU VA (%u live BO)", k_live_bos());

   /* Dropping the first reference must keep the kernel BO alive while the second owner holds it. */
   g->ops->bo_free(g->impl, &b1);
   CHECK(k_live_bos() == base_bos + 1, "one reference dropped: BO stays live for second owner (%u live)", k_live_bos());

   /* Mutation twin A: remap fdB at the exact same VA and length -> different VM mapping tag must miss cache! */
   void *va2 = mmap(va, 3 * P, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fdB, 0);
   CHECK(va2 == va, "remapped B at exact same VA");
   mm_drm_gpu_stats(g, &st0);
   CHECK(g->ops->bo_import(g->impl, va, 3 * P, "b3", &b3), "re-import after remap: %s", mmd_last_error());
   mm_drm_gpu_stats(g, &st1);
   CHECK(K.imports == 2 && st1.imports - st0.imports == 1 && st1.import_hits == st0.import_hits && b3.gpu != b2.gpu,
         "remap twin: VA remap invalidated cached import (imports=%u, hits_delta=%llu)", K.imports,
         (unsigned long long)(st1.import_hits - st0.import_hits));

   /* Mutation twin B: unmap tail -> must refuse before calling IMPORT_HOST. */
   CHECK(munmap((char *)va + P, 2 * P) == 0, "unmap tail");
   struct mm_bo bad = {0};
   const unsigned imp_before = K.imports;
   CHECK(!g->ops->bo_import(g->impl, va, 3 * P, "unmapped", &bad) && K.imports == imp_before,
         "unmap twin: tail unmap refused before kernel (%s)", mm_last_error());

   g->ops->bo_free(g->impl, &b2);
   CHECK(k_live_bos() == base_bos + 1, "old mapping BO closed when its last owner freed it (%u live)", k_live_bos());
   /* N13: another mapping of the same object (its reference count up, as another process mapping an IOSurface makes
    * it) leaves the import a hit */
   {
      CHECK(mmap(va, P, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fdB, 0) == va, "head of B restored");
      struct mm_bo h1 = {0}, h2 = {0};
      CHECK(g->ops->bo_import(g->impl, va, P, "h1", &h1), "import of B's head");
      void *again = mmap(NULL, 4 * P, PROT_READ, MAP_SHARED, fdB, 0);
      mm_drm_gpu_stats(g, &st0);
      CHECK(again != MAP_FAILED && g->ops->bo_import(g->impl, va, P, "h2", &h2), "B mapped again elsewhere, re-import");
      mm_drm_gpu_stats(g, &st1);
      CHECK(st1.import_hits - st0.import_hits == 1 && st1.imports == st0.imports && h1.gpu == h2.gpu,
            "a second mapping of the object (more references) keeps the cached import a hit (hits +%llu)",
            (unsigned long long)(st1.import_hits - st0.import_hits));
      g->ops->bo_free(g->impl, &h1);
      g->ops->bo_free(g->impl, &h2);
      if (again != MAP_FAILED)
         munmap(again, 4 * P);
   }
   g->ops->bo_free(g->impl, &b3);
   CHECK(k_live_bos() == base_bos, "new mapping BO closed (%u live)", k_live_bos());

   /* 10 s perf summary line format check through mm_log hook. */
   NmbQueue *q = mmd_queue_new(dev);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor rp = {.width = 32, .height = 32};
   rp.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   CHECK(mmd_encoder_end(mmd_render_encoder_new(cb, &rp)) && mmd_command_buffer_commit(cb) &&
            mmd_command_buffer_wait(cb, 1000) == 0,
         "perf frame completed");
   mmd_command_buffer_release(cb);
   mm_set_log_hook(k_log);
   k_log_reset();
   mm_objects_perf_report(dev);
   mm_set_log_hook(NULL);
   CHECK(strstr(L.text, "mali-metal: perf (") && strstr(L.text, "frames): create ") && strstr(L.text, "import ") &&
            strstr(L.text, "sync "),
         "perf summary line emitted: %.160s", L.text);
   {
      const char *m = strstr(L.text, "mali-metal: memory: ");
      CHECK(m && strstr(m, "texture 1 (0.0 MiB)") && strstr(m, "state ") && strstr(m, "pass cache ") &&
               strstr(m, "owned twice 0, put twice 0") && strstr(m, "while queued 0"),
            "P3: the memory line names the live buffers by kind and the pass cache's refusals: %.400s", m ? m : L.text);
      const char *w = strstr(L.text, "mali-metal: sync why (KiB/f): before the submit: everything ");
      CHECK(w && strstr(w, "; after the wait: everything ") && strstr(w, "IOSurfaces' first writes ") &&
               strstr(w, "largest one buffer "),
            "P4: the sync-why line: %.400s", w ? w : L.text);
      /* its twin: a texture more is counted */
      NmbTexture *more = mmd_texture_new(dev, &td);
      NmbCommandBuffer *cb2 = mmd_command_buffer_new(q); /* a frame, for the line to be due */
      CHECK(mmd_encoder_end(mmd_render_encoder_new(cb2, &rp)) && mmd_command_buffer_commit(cb2) &&
               mmd_command_buffer_wait(cb2, 1000) == 0,
            "second perf frame completed");
      mmd_command_buffer_release(cb2);
      mm_set_log_hook(k_log);
      k_log_reset();
      mm_objects_perf_report(dev);
      mm_set_log_hook(NULL);
      m = strstr(L.text, "mali-metal: memory: ");
      CHECK(m && strstr(m, "texture 2 (0.0 MiB)"), "P3: a second texture is counted: %.400s", m ? m : L.text);
      mmd_texture_release(more);
   }

   mmd_texture_release(target);
   mmd_queue_release(q);
   mmd_device_release(dev);
   munmap(va, 4 * P);
   close(fdA);
   close(fdB);
   CHECK(k_live_bos() == 0 && K.bad == 0, "import cache test closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* Item 3: large (>= 1 MiB) IOSurface imports clean once on import/CPU write; N13: the first 4 command buffers that
 * write one invalidate it after the wait (another process may read it with its CPU: a screenshot, a snapshot), the
 * ones after (the swap chain's steady state) do not;
 * twin A: mmd_texture_replace marks the IOSurface dirty again -> 1 pre-submit clean and the invalidates again;
 * twin B: non-IOSurface CPU-exposed target cleans pre-submit and invalidates post-wait (2 syncs); getBytes invalidates IOSurface on demand. */
static void
test_sync_reduction(void)
{
   k_reset();
   NmbDevice *dev = mmd_device_open("panfrost", NULL);
   struct mm_gpu *g = dev ? mm_objects_gpu(dev) : NULL;
   NmbQueue *q = dev ? mmd_queue_new(dev) : NULL;
   CHECK(dev && g && q, "sync reduction setup: %s", mmd_last_error());
   if (!dev || !g || !q)
      return;
   g->sync_by_caller = true;

   const uint64_t W = 512, H = 512;
   const uint64_t row = mmd_device_linear_bytes_per_row(dev, 80, W);
   const size_t surf_sz = (size_t)((row * H + 16383) & ~16383ull); /* 1 MiB */
   void *mem_io = NULL, *mem_cpu = NULL;
   CHECK(posix_memalign(&mem_io, 16384, surf_sz) == 0 && posix_memalign(&mem_cpu, 16384, surf_sz) == 0, "aligned surfaces");
   NmbBuffer *b_io = mmd_buffer_new_no_copy(dev, mem_io, surf_sz, 0);
   NmbBuffer *b_cpu = mmd_buffer_new_no_copy(dev, mem_cpu, surf_sz, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = W, .height = H, .levels = 1, .samples = 1,
                                     .usage = 5};
   const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = row};
   NmbTexture *t_io = b_io ? mmd_texture_new_iosurface(b_io, &td, &sp) : NULL;
   NmbTexture *t_cpu = b_cpu ? mmd_texture_new_on_buffer(b_cpu, &td, 0, row, false) : NULL;
   CHECK(t_io && t_cpu, "sync reduction textures");

   struct mm_drm_stats st0, st1;
   uint64_t w0[MM_SYNC_WHYS], w1[MM_SYNC_WHYS];
#define WHY(k) (w1[k] - w0[k])
   for (unsigned fr = 0; fr < 6; fr++) {
      mm_objects_sync_why(dev, w0);
      mm_drm_gpu_stats(g, &st0);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor rp = {.width = W, .height = H};
      rp.colors[0] = (struct NmbPassAttachment){.texture = t_io, .load = 2, .store = 1};
      for (unsigned p = 0; p < 6; p++)
         CHECK(mmd_encoder_end(mmd_render_encoder_new(cb, &rp)), "iosurface pass %u", p);
      CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 && mmd_command_buffer_status(cb) == 4,
            "iosurface cb frame %u", fr);
      mmd_command_buffer_release(cb);
      mm_drm_gpu_stats(g, &st1);
      mm_objects_sync_why(dev, w1);
      {
         uint64_t sum = 0;
         for (unsigned k = 0; k < MM_SYNC_WHYS; k++)
            sum += WHY(k);
         CHECK(sum == st1.host_sync_bytes - st0.host_sync_bytes,
               "P4: frame %u: the reasons account for every synced byte (%llu of %llu)", fr, (unsigned long long)sum,
               (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));
         CHECK(WHY(MM_SYNC_BEFORE_DIRTY) == (fr == 0 ? surf_sz : 0) &&
                  WHY(MM_SYNC_AFTER_FIRST_WRITES) == (fr < 4 ? surf_sz : 0),
               "P4: frame %u: a new IOSurface's clean is put down to the CPU's writes (%llu), its first writes' "
               "invalidates to them (%llu)", fr, (unsigned long long)WHY(MM_SYNC_BEFORE_DIRTY),
               (unsigned long long)WHY(MM_SYNC_AFTER_FIRST_WRITES));
      }
      if (fr == 0)
         CHECK(st1.host_syncs - st0.host_syncs == 2 && st1.host_sync_bytes - st0.host_sync_bytes == 2 * surf_sz,
               "fresh >=1MiB IOSurface 6-pass cb cleans once pre-submit and invalidates once after (%llu syncs, %llu B)",
               (unsigned long long)(st1.host_syncs - st0.host_syncs),
               (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));
      else if (fr < 4)
         CHECK(st1.host_syncs - st0.host_syncs == 1 && st1.host_sync_bytes - st0.host_sync_bytes == surf_sz,
               "write %u of a >=1MiB IOSurface: no repeat clean, invalidated after for a CPU reader elsewhere (%llu "
               "syncs, %llu B)", fr + 1, (unsigned long long)(st1.host_syncs - st0.host_syncs),
               (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));
      else
         CHECK(st1.host_syncs - st0.host_syncs == 0 && st1.host_sync_bytes - st0.host_sync_bytes == 0,
               "steady (write %u) >=1MiB IOSurface skips repeat clean & post-wait invalidate (%llu syncs, %llu B)",
               fr + 1, (unsigned long long)(st1.host_syncs - st0.host_syncs),
               (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));
   }

   /* Twin A: texture_replace marks IOSurface CPU-dirty -> next submit cleans once, then 0 again. */
   static const uint8_t px[4] = {1, 2, 3, 4};
   const uint64_t reg[6] = {0, 0, 0, 1, 1, 1};
   CHECK(mmd_texture_replace(t_io, reg, 0, 0, px, 4, 4, 4), "replace marks dirty");
   mm_drm_gpu_stats(g, &st0);
   NmbCommandBuffer *cb_rep = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor rp_io = {.width = W, .height = H};
   rp_io.colors[0] = (struct NmbPassAttachment){.texture = t_io, .load = 1, .store = 1};
   CHECK(mmd_encoder_end(mmd_render_encoder_new(cb_rep, &rp_io)) &&
            mmd_command_buffer_commit(cb_rep) && mmd_command_buffer_wait(cb_rep, 1000) == 0,
         "replace cb");
   mmd_command_buffer_release(cb_rep);
   mm_drm_gpu_stats(g, &st1);
   CHECK(st1.host_syncs - st0.host_syncs == 2 && st1.host_sync_bytes - st0.host_sync_bytes == 2 * surf_sz,
         "twin A: texture_replace triggers 1 pre-submit clean and the post-wait invalidates again (%llu syncs, %llu B)",
         (unsigned long long)(st1.host_syncs - st0.host_syncs),
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));

   /* Twin B: non-IOSurface CPU-exposed target syncs pre-submit + post-wait (2 syncs); getBytes invalidates IOSurface. */
   mm_objects_sync_why(dev, w0);
   mm_drm_gpu_stats(g, &st0);
   NmbCommandBuffer *cb_cpu = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor rp_cpu = {.width = W, .height = H};
   rp_cpu.colors[0] = (struct NmbPassAttachment){.texture = t_cpu, .load = 2, .store = 1};
   CHECK(mmd_encoder_end(mmd_render_encoder_new(cb_cpu, &rp_cpu)) &&
            mmd_command_buffer_commit(cb_cpu) && mmd_command_buffer_wait(cb_cpu, 1000) == 0,
         "cpu-exposed cb");
   mmd_command_buffer_release(cb_cpu);
   mm_drm_gpu_stats(g, &st1);
   mm_objects_sync_why(dev, w1);
   CHECK(WHY(MM_SYNC_BEFORE_PLAIN) == surf_sz && WHY(MM_SYNC_AFTER_PLAIN) == surf_sz && WHY(MM_SYNC_BEFORE_ALL) == 0 &&
            WHY(MM_SYNC_AFTER_ALL) == 0,
         "P4: a plain buffer's clean and invalidate are put down to it being plain (%llu, %llu)",
         (unsigned long long)WHY(MM_SYNC_BEFORE_PLAIN), (unsigned long long)WHY(MM_SYNC_AFTER_PLAIN));
   /* its twin: with the attribution broken (mutation 8) the same frame reads as "everything" and the check above
    * would fail */
   {
      NmbCommandBuffer *cb_m = mmd_command_buffer_new(q);
      mm_cache_mutation |= 8;
      mm_objects_sync_why(dev, w0);
      CHECK(mmd_encoder_end(mmd_render_encoder_new(cb_m, &rp_cpu)) && mmd_command_buffer_commit(cb_m) &&
               mmd_command_buffer_wait(cb_m, 1000) == 0,
            "P4 twin cb");
      mmd_command_buffer_release(cb_m);
      mm_objects_sync_why(dev, w1);
      mm_cache_mutation &= ~8u;
      CHECK(WHY(MM_SYNC_BEFORE_PLAIN) == 0 && WHY(MM_SYNC_BEFORE_ALL) == surf_sz,
            "P4 twin: misattributed, the plain-buffer check sees 0 (%llu) and everything %llu",
            (unsigned long long)WHY(MM_SYNC_BEFORE_PLAIN), (unsigned long long)WHY(MM_SYNC_BEFORE_ALL));
   }
#undef WHY
   CHECK(st1.host_syncs - st0.host_syncs == 2 && st1.host_sync_bytes - st0.host_sync_bytes == 2 * surf_sz,
         "twin B: CPU-exposed buffer cleans pre-submit and invalidates post-wait (%llu syncs, %llu B)",
         (unsigned long long)(st1.host_syncs - st0.host_syncs),
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));

   uint8_t out_px[4] = {0};
   mm_drm_gpu_stats(g, &st0);
   CHECK(mmd_texture_get_bytes(t_io, out_px, 4, 4, 4, reg, 0, 0), "getBytes on IOSurface");
   mm_drm_gpu_stats(g, &st1);
   CHECK(st1.host_syncs - st0.host_syncs == 1 && st1.host_sync_bytes - st0.host_sync_bytes == surf_sz,
         "twin B: getBytes invalidates IOSurface on demand (%llu syncs, %llu B)",
         (unsigned long long)(st1.host_syncs - st0.host_syncs),
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));

   mmd_texture_release(t_io);
   mmd_texture_release(t_cpu);
   mmd_buffer_release(b_io);
   mmd_buffer_release(b_cpu);
   mmd_queue_release(q);
   mmd_device_release(dev);
   free(mem_io);
   free(mem_cpu);
   CHECK(k_live_bos() == 0 && K.bad == 0, "sync reduction closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* Item 5: size-class resource BO cache reuses per-frame intermediate buffers and textures with zero kernel creates,
 * zeroes reused buffers only when bytes == NULL (Metal semantics), and trims under cache limit pressure. */
static void
test_res_bo_cache(void)
{
   k_reset();
   NmbDevice *dev = mmd_device_open("panfrost", NULL);
   struct mm_gpu *g = dev ? mm_objects_gpu(dev) : NULL;
   CHECK(dev && g, "res cache setup: %s", mmd_last_error());
   if (!dev || !g)
      return;

   struct mm_drm_stats ds0, ds1;
   struct mm_bo_cache_stats rs0, rs1;
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 256, .height = 256, .levels = 1, .samples = 1,
                                     .usage = 5};

   /* Frame 0 creates the buffer and texture BOs; release returns them to size-class pools (0 closes). */
   NmbBuffer *b0 = mmd_buffer_new(dev, 48 * 1024, 0, NULL);
   NmbTexture *t0 = mmd_texture_new(dev, &td);
   CHECK(b0 && t0, "res cache frame 0 objects");
   memset(mmd_buffer_contents(b0), 0xa5, 48 * 1024);
   mmd_buffer_release(b0);
   mmd_texture_release(t0);

   mm_drm_gpu_stats(g, &ds0);
   mm_objects_res_cache_stats(dev, &rs0);

   /* Frame 1: same size class -> 0 kernel creates, 0 closes, 2 reuses; buffer with bytes==NULL must be zeroed! */
   NmbBuffer *b1 = mmd_buffer_new(dev, 44 * 1024, 0, NULL); /* fits same size class as 48K */
   NmbTexture *t1 = mmd_texture_new(dev, &td);
   CHECK(b1 && t1, "res cache frame 1 hit");
   const uint8_t *p = mmd_buffer_contents(b1);
   bool zero_ok = true;
   for (size_t i = 0; i < 44 * 1024 && zero_ok; i += 512)
      zero_ok &= (p[i] == 0);
   mm_drm_gpu_stats(g, &ds1);
   mm_objects_res_cache_stats(dev, &rs1);
   CHECK(ds1.creates == ds0.creates && ds1.closes == ds0.closes && rs1.reuses - rs0.reuses == 2 && zero_ok,
         "size-class cache hit: 0 kernel creates, 2 reuses, bytes==NULL zeroed (creates %llu->%llu, reuses +%llu)",
         (unsigned long long)ds0.creates, (unsigned long long)ds1.creates,
         (unsigned long long)(rs1.reuses - rs0.reuses));

   /* Mutation twin A: buffer initialized from `bytes != NULL` must preserve caller bytes without wiping! */
   static uint8_t pat[48 * 1024];
   memset(pat, 0x5a, sizeof(pat));
   mmd_buffer_release(b1);
   NmbBuffer *b2 = mmd_buffer_new(dev, sizeof(pat), 0, pat);
   CHECK(b2 && memcmp(mmd_buffer_contents(b2), pat, sizeof(pat)) == 0, "twin A: initialized buffer keeps bytes");
   mmd_buffer_release(b2);
   mmd_texture_release(t1);

   /* Mutation twin B: shrinking limit trims LRU entries back to kernel, and limit 0 drains completely. */
   mm_objects_res_cache_stats(dev, &rs0);
   mm_objects_bo_cache_limit(dev, 64 * 1024);
   mm_objects_res_cache_stats(dev, &rs1);
   CHECK(rs1.trims > rs0.trims && rs1.bytes <= 64 * 1024, "twin B: limit trimmed excess BOs (%llu trims, %llu B left)",
         (unsigned long long)(rs1.trims - rs0.trims), (unsigned long long)rs1.bytes);
   mm_objects_bo_cache_limit(dev, 0);
   mm_objects_res_cache_stats(dev, &rs1);
   CHECK(rs1.bytes == 0 && rs1.count == 0, "twin B: limit 0 drained resource cache (%llu B, %u count)",
         (unsigned long long)rs1.bytes, rs1.count);

   mmd_device_release(dev);
   CHECK(k_live_bos() == 0 && K.bad == 0, "res cache closed cleanly");
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

/* N13: the import cache's key over region records: a reference count or share mode that changes (another process maps
 * the surface) keeps the tag; a region split at the same object and offsets keeps it; another object, another offset
 * (a remap), another protection, a hole or an unreadable region changes it (0 for the last two). */
static void
test_mapping_tag_records(void)
{
   const uintptr_t base = 0x7f0000100000ull;
   const void *cpu = (const void *)(base + 0x4000);
   const uint64_t size = 0x18000;
   struct mm_map_rec one[1] = {{.lo = base, .hi = base + 0x40000, .object = 77, .offset = 0x8000, .prot = 3,
                                .refs = 1, .share = 2}};
   const uint64_t t0 = mm_mapping_tag_of(one, 1, cpu, size);
   struct mm_map_rec more = one[0];
   more.refs = 9;
   more.share = 3;
   const uint64_t t1 = mm_mapping_tag_of(&more, 1, cpu, size);
   CHECK(t0 && t0 == t1, "a changing reference count and share mode keep the tag (%llx %llx)", (unsigned long long)t0,
         (unsigned long long)t1);
   struct mm_map_rec split[2] = {one[0], one[0]};
   split[0].hi = base + 0x10000;
   split[1].lo = base + 0x10000;
   split[1].offset = 0x8000 + 0x10000;
   split[1].refs = 4;
   CHECK(mm_mapping_tag_of(split, 2, cpu, size) == t0, "a region split at the same object and offsets keeps the tag");
   struct mm_map_rec other = one[0];
   other.object = 78;
   CHECK(mm_mapping_tag_of(&other, 1, cpu, size) != t0, "twin: another object changes the tag");
   other = one[0];
   other.offset = 0xc000;
   CHECK(mm_mapping_tag_of(&other, 1, cpu, size) != t0, "twin: another offset into the object (a remap) changes it");
   other = one[0];
   other.prot = 1;
   CHECK(mm_mapping_tag_of(&other, 1, cpu, size) != t0, "twin: another protection changes it");
   struct mm_map_rec seam[2] = {split[0], split[1]};
   seam[1].offset += 0x4000;
   CHECK(mm_mapping_tag_of(seam, 2, cpu, size) != t0, "twin: a split whose second half maps other pages changes it");
   struct mm_map_rec hole[2] = {split[0], split[1]};
   hole[1].lo += 0x4000;
   CHECK(mm_mapping_tag_of(hole, 2, cpu, size) == 0, "a hole gives 0 (never a hit)");
   other = one[0];
   other.prot = 2;
   CHECK(mm_mapping_tag_of(&other, 1, cpu, size) == 0, "an unreadable region gives 0");
   CHECK(mm_mapping_tag_of(one, 1, (const void *)(base + 0x30000), 0x20000) == 0, "past the region's end gives 0");
}

struct close_probe {
   struct mm_gpu *gpu;
   int done;
};

static void *
close_probe_worker(void *arg)
{
   struct close_probe *p = arg;
   struct mm_drm_stats st;
   mm_drm_gpu_stats(p->gpu, &st);
   __atomic_store_n(&p->done, 1, __ATOMIC_RELEASE);
   return NULL;
}

static void
close_probe_hook(void *ctx)
{
   struct close_probe *p = ctx;
   pthread_t th;
   if (pthread_create(&th, NULL, close_probe_worker, p) != 0)
      return;
   struct timespec ts = {.tv_sec = 0, .tv_nsec = 1000000}; /* 1 ms */
   for (int i = 0; i < 200 && !__atomic_load_n(&p->done, __ATOMIC_ACQUIRE); i++)
      nanosleep(&ts, NULL);
   if (__atomic_load_n(&p->done, __ATOMIC_ACQUIRE))
      pthread_join(th, NULL);
   else
      pthread_detach(th);
}

static void
test_bo_free_unlocked(void)
{
   memset(&K, 0, sizeof(K));
   K.mem = mm_fake_gpu_new();
   struct mm_gpu *gpu = mm_drm_gpu_open();
   CHECK(gpu, "bo_free_unlocked: drm open");
   if (!gpu) {
      mm_fake_gpu_destroy(K.mem);
      K.mem = NULL;
      return;
   }
   struct mm_bo bo = {0};
   CHECK(gpu->ops->bo_new(gpu->impl, 4096, false, "close-lock-test", &bo), "bo_free_unlocked: bo_new");
   struct close_probe probe = {.gpu = gpu, .done = 0};
   K.on_close = close_probe_hook;
   K.on_close_ctx = &probe;
   gpu->ops->bo_free(gpu->impl, &bo);
   K.on_close = NULL;
   K.on_close_ctx = NULL;
   CHECK(__atomic_load_n(&probe.done, __ATOMIC_ACQUIRE) == 1,
         "bo_free releases g->lock before GEM_CLOSE so concurrent drm calls do not block");
   mm_drm_gpu_close(gpu);
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

static unsigned mr_clean_calls;
static void
mr_clean_hook(const void *cpu, uint64_t size)
{
   (void)cpu;
   (void)size;
   mr_clean_calls++;
}

static void
test_multi_range_sync(void)
{
   k_reset();
   struct mm_gpu *g = mm_drm_gpu_open();
   CHECK(g, "multi_range_sync: open");
   if (!g)
      return;
   const size_t P = 16384;
   char *raw = mmap(NULL, 6 * P, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
   CHECK(raw != MAP_FAILED, "multi_range_sync: mmap");
   if (raw == MAP_FAILED) {
      mm_drm_gpu_close(g);
      mm_fake_gpu_destroy(K.mem);
      K.mem = NULL;
      return;
   }
   char *buf = (char *)(((uintptr_t)raw + P - 1) & ~(uintptr_t)(P - 1));
   memset(buf, 0x33, 4 * P);
   struct mm_bo bo = {0};
   CHECK(g->ops->bo_import(g->impl, buf, 4 * P, "mr", &bo), "multi_range_sync: import");

   struct mm_range rs[16];
   for (unsigned i = 0; i < 16; i++)
      rs[i] = (struct mm_range){.gpu = bo.gpu + i * 256, .size = 128, .written = false};

   struct mm_drm_stats st0, st1;
   mm_drm_gpu_stats(g, &st0);
   mr_clean_calls = 0;
   mm_cache_clean_hook = mr_clean_hook;
   g->ops->sync(g->impl, rs, 16);
   mm_cache_clean_hook = NULL;
   mm_drm_gpu_stats(g, &st1);
   CHECK(mr_clean_calls == 16 && st1.host_sync_bytes - st0.host_sync_bytes == 16 * 128 &&
            st1.host_sync_unmapped == st0.host_sync_unmapped,
         "multi_range_sync: mapped BO cleaned %u calls / %llu bytes", mr_clean_calls,
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes));

   /* Owner unmaps tail: multi-range span falls back per-range and skips the unmapped portion cleanly. */
   CHECK(munmap(buf + P, 3 * P) == 0, "multi_range_sync: munmap tail");
   struct mm_range mix[2] = {
      {.gpu = bo.gpu, .size = 4096, .written = false},
      {.gpu = bo.gpu + P, .size = 4096, .written = false},
   };
   mm_drm_gpu_stats(g, &st0);
   mr_clean_calls = 0;
   mm_cache_clean_hook = mr_clean_hook;
   g->ops->sync(g->impl, mix, 2);
   mm_cache_clean_hook = NULL;
   mm_drm_gpu_stats(g, &st1);
   CHECK(mr_clean_calls == 1 && st1.host_sync_bytes - st0.host_sync_bytes == 4096 &&
            st1.host_sync_unmapped - st0.host_sync_unmapped == 4096,
         "multi_range_sync: partial unmap cleaned %llu skipped %llu",
         (unsigned long long)(st1.host_sync_bytes - st0.host_sync_bytes),
         (unsigned long long)(st1.host_sync_unmapped - st0.host_sync_unmapped));

   munmap(raw, 6 * P);
   g->ops->bo_free(g->impl, &bo);
   mm_drm_gpu_close(g);
   mm_fake_gpu_destroy(K.mem);
   K.mem = NULL;
}

void
mm_test_drm(void)
{
   test_mapping_tag_records();
   test_frame_on_drm();
   test_many_buffers();
   test_unmapped_import();
   test_multi_range_sync();
   test_failures();
   test_unfinished_jobs();
   test_hang_report();
   test_chained_passes();
   test_import_cache();
   test_sync_reduction();
   test_res_bo_cache();
   test_bo_free_unlocked();
   test_switches();
   test_log_copy();
}
