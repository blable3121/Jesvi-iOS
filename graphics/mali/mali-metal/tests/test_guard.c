/* SPDX-License-Identifier: MIT */
/*
 * A slow GPU with a watchman, over any backend's mm_gpu_ops (the host tests': the fake GPU's).
 *
 * N12.1 faulted on the phone on 10 December, 22 minutes into a native run: a pass's last 64 KiB descriptor buffer read
 * as invalid data when the GPU came to it (the vertex job of its last draw and its framebuffer descriptor; "data
 * invalid fault", js_status 0x58, no MMU fault), the earlier buffers of the same chain fine. The fake GPU runs a chain
 * at its submit, so nothing on the host could ever see memory change under a chain that is still queued. Here a chain
 * runs later, on a thread of its own, after a delay, in submission order; wait blocks until it has run. At the
 * submit the guard walks the chains -- each job header, the descriptors its words point at, and theirs (the draw's
 * descriptor, attributes, varyings, the framebuffer descriptor, the tiler context, render targets) -- and keeps each
 * such buffer and a hash of each descriptor's bytes. A buffer freed while a queued chain still names it is a
 * violation (and is poisoned, 0xdb, before it goes); a descriptor whose bytes changed by the time its chain runs (a
 * buffer recycled through a cache and zeroed, or written over) is one too.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <execinfo.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_guard.h"

#define G_MAX_BOS     8192
#define G_RING        512
#define G_MAX_RANGES  768
#define G_DESC        0x40 /* bytes of a descriptor hashed and scanned for pointers */
#define G_JOB         0x80 /* bytes of a job descriptor */
#define G_POISON      0xdb

struct g_bo {
   uint64_t gpu, size, gen;
   void *cpu;
   const char *name;
   bool live, imported, hashed; /* hashed: the driver's own descriptor memory (not a texture's or a buffer's bytes) */
};

struct g_range {
   uint64_t gpu, gen, hash;
   uint32_t size, bo;
   bool hashed, dead;
};

struct g_sub {
   uint64_t seqno;
   unsigned nr;
   struct g_range r[G_MAX_RANGES];
};

static struct {
   struct mm_gpu *gpu;
   const struct mm_gpu_ops *real;
   void *real_impl;
   pthread_mutex_t lock;
   pthread_cond_t cond;
   pthread_t thread;
   bool stop;
   struct g_bo bos[G_MAX_BOS];
   unsigned nr_bos;
   uint64_t next_gen;
   struct g_sub ring[G_RING];
   unsigned head, count;
   uint64_t completed, last_seqno;
   uint32_t rand;
   unsigned delay_min_us, delay_max_us;
   unsigned scribble_every; /* every n-th submission's first job index changed as it runs (P3's twin) */
   unsigned fail_every, fail_count; /* bo_new of a name with fail_prefix: every fail_every-th fails (0: none) */
   char fail_prefix[32];
   struct mm_guard_stats st;
} G;

static uint64_t
g_hash(const void *p, size_t n)
{
   const uint8_t *b = p;
   uint64_t h = 0xcbf29ce484222325ull;
   for (size_t i = 0; i < n; i++)
      h = (h ^ b[i]) * 0x100000001b3ull;
   return h;
}

/* the live buffer holding [va, va + size), or -1 */
static int
g_find(uint64_t va, uint64_t size)
{
   for (unsigned i = 0; i < G.nr_bos; i++) {
      const struct g_bo *b = &G.bos[i];
      if (b->live && va >= b->gpu && size <= b->size && va - b->gpu <= b->size - size)
         return (int)i;
   }
   return -1;
}

static void
g_track(const struct mm_bo *bo, bool imported, const char *name)
{
   unsigned slot = G.nr_bos;
   for (unsigned i = 0; i < G.nr_bos; i++) {
      if (!G.bos[i].live) {
         slot = i;
         break;
      }
   }
   if (slot == G_MAX_BOS)
      return;
   const bool data = imported || (name && (!strncmp(name, "mmd-texture", 11) || !strncmp(name, "mmd-buffer", 10) ||
                                           !strcmp(name, "mm-tiler-heap") || strstr(name, "shadow") || strstr(name, "xr")));
   G.bos[slot] = (struct g_bo){.gpu = bo->gpu, .size = bo->size, .gen = ++G.next_gen, .cpu = bo->cpu, .name = name, .live = true,
                               .imported = imported, .hashed = !data};
   if (slot == G.nr_bos)
      G.nr_bos++;
}

static void
g_note(const char *what, const struct g_range *r, uint64_t seqno)
{
   if (G.st.first[0])
      return;
   const struct g_bo *bo = &G.bos[r->bo];
   snprintf(G.st.first, sizeof(G.st.first), "%s: 0x%llx (+%u bytes) in %s 0x%llx (%llu bytes) of submission %llu, "
            "%llu submissions queued", what, (unsigned long long)r->gpu, r->size, bo->name ? bo->name : "?",
            (unsigned long long)bo->gpu, (unsigned long long)bo->size, (unsigned long long)seqno,
            (unsigned long long)G.count);
   if (getenv("MM_GUARD_TRACE")) {
      void *pcs[32];
      backtrace_symbols_fd(pcs, backtrace(pcs, 32), 2);
   }
}

/* With the lock: [va, va + size) into the submission's ranges, once */
static bool
g_add(struct g_sub *s, uint64_t va, uint32_t size)
{
   const int b = g_find(va, 1);
   if (b < 0)
      return false;
   const struct g_bo *bo = &G.bos[b];
   if (va - bo->gpu + size > bo->size)
      size = (uint32_t)(bo->size - (va - bo->gpu));
   for (unsigned i = 0; i < s->nr; i++)
      if (s->r[i].gpu == va && s->r[i].size >= size)
         return false;
   if (s->nr == G_MAX_RANGES) {
      G.st.ranges_dropped++;
      return false;
   }
   const void *cpu = (const char *)bo->cpu + (va - bo->gpu);
   s->r[s->nr++] = (struct g_range){.gpu = va, .gen = bo->gen, .size = size, .bo = (uint32_t)b, .hashed = bo->hashed,
                                    .hash = bo->hashed && cpu ? g_hash(cpu, size) : 0};
   return true;
}

/* With the lock: the CPU address of [va, va + size) in a live buffer of the driver's descriptors, or NULL */
static const void *
g_cpu(uint64_t va, uint64_t size)
{
   const int b = g_find(va, size);
   return b >= 0 && G.bos[b].cpu ? (const char *)G.bos[b].cpu + (va - G.bos[b].gpu) : NULL;
}

#if PAN_ARCH >= 9
/* A stage's environment (Valhall): its program, tables and what each holds, uniforms and thread storage */
static void
g_env(struct g_sub *s, const struct MALI_SHADER_ENVIRONMENT *e)
{
   if (!e->shader)
      return;
   g_add(s, e->shader, pan_size(SHADER_PROGRAM));
   if (e->thread_storage)
      g_add(s, e->thread_storage, pan_size(LOCAL_STORAGE));
   if (e->fau)
      g_add(s, e->fau, 8 * e->fau_count);
   const unsigned n = e->resources & 63;
   const uint64_t table = e->resources & ~63ull;
   const void *cpu = n ? g_cpu(table, n * pan_size(RESOURCE)) : NULL;
   if (!cpu)
      return;
   g_add(s, table, n * pan_size(RESOURCE));
   for (unsigned i = 0; i < n; i++) {
      pan_unpack((const struct mali_resource_packed *)cpu + i, RESOURCE, r);
      if (r.size)
         g_add(s, r.address, (uint32_t)r.size);
   }
}

static void
g_draw(struct g_sub *s, const void *packed)
{
   pan_unpack((const struct mali_draw_packed *)packed, DRAW, d);
   if (d.depth_stencil)
      g_add(s, d.depth_stencil, pan_size(DEPTH_STENCIL));
   if (d.blend)
      g_add(s, d.blend, d.blend_count * pan_size(BLEND));
   g_env(s, &d.shader);
}
#else
/* A draw descriptor's pointers (Bifrost v6, genxml): the renderer state, the attribute and varying records and their
 * buffers, the viewport, textures, samplers, uniforms, the thread storage, the position output */
static void
g_draw(struct g_sub *s, const void *packed)
{
   pan_unpack((const struct mali_draw_packed *)packed, DRAW, d);
   const uint64_t p[] = {d.state, d.attributes, d.attribute_buffers, d.varyings, d.varying_buffers, d.viewport,
                         d.textures, d.samplers, d.uniform_buffers, d.push_uniforms, d.thread_storage, d.position};
   const uint32_t n[] = {pan_size(RENDERER_STATE), G_DESC, G_DESC, G_DESC, G_DESC, pan_size(VIEWPORT),
                         G_DESC, G_DESC, G_DESC, G_DESC, pan_size(LOCAL_STORAGE), G_DESC};
   for (unsigned i = 0; i < ARRAY_SIZE(p); i++)
      if (p[i])
         g_add(s, p[i], n[i]);
}
#endif

/* A framebuffer descriptor (tagged pointer): its parameters, ZS/CRC extension, render targets, the tiler context
 * and the tiler heap descriptor it names */
static void
g_framebuffer(struct g_sub *s, uint64_t tagged)
{
   const uint64_t fb = tagged & ~63ull;
   const void *cpu = g_cpu(fb, pan_size(FRAMEBUFFER));
   if (!cpu) {
      G.st.missing++;
      return;
   }
   pan_section_unpack(cpu, FRAMEBUFFER, PARAMETERS, fp);
   const uint32_t bytes = pan_size(FRAMEBUFFER) + (fp.has_zs_crc_extension ? pan_size(ZS_CRC_EXTENSION) : 0) +
                          MAX2(fp.render_target_count, 1) * pan_size(RENDER_TARGET);
   g_add(s, fb, bytes);
   if (fp.sample_locations)
      g_add(s, fp.sample_locations, G_DESC);
   if (fp.frame_shader_dcds)
      g_add(s, fp.frame_shader_dcds, 3 * pan_size(DRAW));
   const void *tc = fp.tiler ? g_cpu(fp.tiler, pan_size(TILER_CONTEXT)) : NULL;
   if (tc) {
      g_add(s, fp.tiler, pan_size(TILER_CONTEXT));
      pan_unpack((const struct mali_tiler_context_packed *)tc, TILER_CONTEXT, t);
      if (t.heap)
         g_add(s, t.heap, pan_size(TILER_HEAP));
   }
}

/* With the lock: a chain's job descriptors and what they point at */
static void
g_walk(struct g_sub *s, uint64_t jc)
{
   for (unsigned n = 0; jc && n < 1024; n++) {
      const void *hdr = g_cpu(jc, pan_size(JOB_HEADER));
      if (!hdr) {
         G.st.missing++;
         return;
      }
      pan_unpack((const struct mali_job_header_packed *)hdr, JOB_HEADER, h);
      uint32_t len = pan_size(JOB_HEADER);
#if PAN_ARCH >= 9
      if (h.type == MALI_JOB_TYPE_COMPUTE)
         len = pan_size(COMPUTE_JOB);
      else if (h.type == MALI_JOB_TYPE_MALLOC_VERTEX)
         len = pan_size(MALLOC_VERTEX_JOB);
#else
      if (h.type == MALI_JOB_TYPE_VERTEX || h.type == MALI_JOB_TYPE_COMPUTE)
         len = pan_size(COMPUTE_JOB);
      else if (h.type == MALI_JOB_TYPE_TILER)
         len = pan_size(TILER_JOB);
#endif
      else if (h.type == MALI_JOB_TYPE_FRAGMENT)
         len = pan_size(FRAGMENT_JOB);
      /* the descriptor past its first 16 bytes (the GPU writes the status and the first incomplete task there) */
      g_add(s, jc + 16, len - 16);
      const void *job = g_cpu(jc, len);
#if PAN_ARCH >= 9
      if (job && h.type == MALI_JOB_TYPE_COMPUTE) {
         pan_section_unpack(job, COMPUTE_JOB, PAYLOAD, cp);
         g_env(s, &cp.compute);
      } else if (job && h.type == MALI_JOB_TYPE_MALLOC_VERTEX) {
         g_draw(s, pan_section_ptr(job, MALLOC_VERTEX_JOB, DRAW));
         pan_section_unpack(job, MALLOC_VERTEX_JOB, POSITION, pos);
         pan_section_unpack(job, MALLOC_VERTEX_JOB, VARYING, var);
         g_env(s, &pos);
         g_env(s, &var);
         pan_section_unpack(job, MALLOC_VERTEX_JOB, INDICES, in);
         if (in.address)
            g_add(s, in.address, 16);
         pan_section_unpack(job, MALLOC_VERTEX_JOB, TILER, tp);
#else
      if (job && (h.type == MALI_JOB_TYPE_VERTEX || h.type == MALI_JOB_TYPE_COMPUTE)) {
         g_draw(s, pan_section_ptr(job, COMPUTE_JOB, DRAW));
      } else if (job && h.type == MALI_JOB_TYPE_TILER) {
         g_draw(s, pan_section_ptr(job, TILER_JOB, DRAW));
         pan_section_unpack(job, TILER_JOB, PRIMITIVE, pr);
         if (pr.indices)
            g_add(s, pr.indices, 16);
         pan_section_unpack(job, TILER_JOB, TILER, tp);
#endif
         if (tp.address && g_cpu(tp.address, pan_size(TILER_CONTEXT)))
            g_add(s, tp.address, pan_size(TILER_CONTEXT));
      } else if (job && h.type == MALI_JOB_TYPE_FRAGMENT) {
         pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, fj);
         g_framebuffer(s, fj.framebuffer);
      }
      if (h.next == jc)
         break;
      jc = h.next;
   }
}

static uint64_t
g_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

/* The GPU: each queued submission in order, after its delay; its descriptors checked as it runs */
static void *
g_thread(void *arg)
{
   (void)arg;
   pthread_mutex_lock(&G.lock);
   for (;;) {
      while (!G.count && !G.stop)
         pthread_cond_wait(&G.cond, &G.lock);
      if (!G.count && G.stop)
         break;
      struct g_sub *s = &G.ring[G.head];
      G.rand = G.rand * 1103515245u + 12345u;
      const unsigned span = G.delay_max_us > G.delay_min_us ? G.delay_max_us - G.delay_min_us : 0;
      const uint64_t us = G.delay_min_us + (span ? (G.rand >> 8) % (span + 1) : 0);
      pthread_mutex_unlock(&G.lock);
      const uint64_t until = g_now_ns() + us * 1000ull;
      struct timespec req = {.tv_sec = 0, .tv_nsec = (long)(us * 1000ull)};
      while (us && g_now_ns() < until && nanosleep(&req, &req) != 0)
         ;
      pthread_mutex_lock(&G.lock);
      for (unsigned i = 0; i < s->nr; i++) {
         struct g_range *r = &s->r[i];
         if (r->dead)
            continue;
         const struct g_bo *bo = &G.bos[r->bo];
         if (!bo->live || bo->gen != r->gen) {
            G.st.freed_in_flight++;
            g_note("a buffer gone when its chain ran", r, s->seqno);
            continue;
         }
         if (r->hashed && bo->cpu && g_hash((const char *)bo->cpu + (r->gpu - bo->gpu), r->size) != r->hash) {
            G.st.rewritten_in_flight++;
            g_note("a descriptor rewritten while its chain was queued", r, s->seqno);
         }
      }
      if (G.scribble_every && s->nr && s->seqno % G.scribble_every == 0) {
         const struct g_range *r = &s->r[0]; /* the first job's header from byte 16: its index in bits 16..31 */
         const struct g_bo *bo = &G.bos[r->bo];
         if (!r->dead && bo->live && bo->cpu) {
            uint32_t *w = (uint32_t *)((char *)bo->cpu + (r->gpu - bo->gpu));
            *w ^= 1u << 20;
            G.st.scribbled++;
         }
      }
      G.st.ran++;
      G.completed = s->seqno;
      G.head = (G.head + 1) % G_RING;
      G.count--;
      pthread_cond_broadcast(&G.cond);
   }
   pthread_mutex_unlock(&G.lock);
   return NULL;
}

static bool
g_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   (void)impl;
   pthread_mutex_lock(&G.lock);
   const bool fail = G.fail_every && name && !strncmp(name, G.fail_prefix, strlen(G.fail_prefix)) &&
                     ++G.fail_count % G.fail_every == 0;
   if (fail)
      G.st.failed_creates++;
   pthread_mutex_unlock(&G.lock);
   if (fail) {
      mm_set_error("mali-metal: guard: CREATE_BO of %llu bytes (%s) refused, as a kernel out of memory would",
                   (unsigned long long)size, name);
      return false;
   }
   if (!G.real->bo_new(G.real_impl, size, exec, name, out))
      return false;
   pthread_mutex_lock(&G.lock);
   g_track(out, false, name);
   G.st.creates++;
   pthread_mutex_unlock(&G.lock);
   return true;
}

static bool
g_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   (void)impl;
   if (!G.real->bo_import || !G.real->bo_import(G.real_impl, cpu, size, name, out))
      return false;
   pthread_mutex_lock(&G.lock);
   g_track(out, true, name);
   pthread_mutex_unlock(&G.lock);
   return true;
}

static void
g_bo_free(void *impl, struct mm_bo *bo)
{
   (void)impl;
   pthread_mutex_lock(&G.lock);
   const int b = g_find(bo->gpu, 1);
   if (b >= 0 && G.bos[b].gpu == bo->gpu) {
      bool named = false;
      for (unsigned q = 0; q < G.count; q++) {
         struct g_sub *s = &G.ring[(G.head + q) % G_RING];
         for (unsigned i = 0; i < s->nr; i++) {
            struct g_range *r = &s->r[i];
            if (r->bo == (unsigned)b && r->gen == G.bos[b].gen && !r->dead) {
               r->dead = true;
               if (!named) {
                  named = true;
                  G.st.freed_in_flight++;
                  g_note("a buffer freed while a queued chain names it", r, s->seqno);
               }
            }
         }
      }
      if (named && G.bos[b].cpu && !G.bos[b].imported)
         memset(G.bos[b].cpu, G_POISON, G.bos[b].size);
      G.bos[b].live = false;
      G.st.frees++;
   }
   pthread_mutex_unlock(&G.lock);
   G.real->bo_free(G.real_impl, bo);
}

static bool
g_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   (void)impl;
   pthread_mutex_lock(&G.lock);
   while (G.count == G_RING)
      pthread_cond_wait(&G.cond, &G.lock);
   uint64_t n = 0;
   if (!G.real->submit(G.real_impl, vtc_jc, frag_jc, &n)) {
      pthread_mutex_unlock(&G.lock);
      return false;
   }
   struct g_sub *s = &G.ring[(G.head + G.count) % G_RING];
   s->seqno = ++G.last_seqno;
   s->nr = 0;
   g_walk(s, vtc_jc);
   g_walk(s, frag_jc);
   G.st.submits++;
   G.st.ranges += s->nr;
   G.count++;
   if (G.count > G.st.deepest)
      G.st.deepest = G.count;
   *seqno = s->seqno;
   pthread_cond_broadcast(&G.cond);
   pthread_mutex_unlock(&G.lock);
   return true;
}

static int
g_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   (void)impl;
   (void)timeout_ns;
   pthread_mutex_lock(&G.lock);
   if (seqno == 0 || seqno > G.last_seqno) {
      pthread_mutex_unlock(&G.lock);
      mm_set_error("guard: no submission %llu", (unsigned long long)seqno);
      return -1;
   }
   while (G.completed < seqno)
      pthread_cond_wait(&G.cond, &G.lock);
   G.st.waits++;
   pthread_mutex_unlock(&G.lock);
   return 0;
}

static void
g_sync(void *impl, const struct mm_range *ranges, unsigned n)
{
   (void)impl;
   if (G.real->sync)
      G.real->sync(G.real_impl, ranges, n);
}

static struct mm_gpu_ops g_ops = {
   .bo_new = g_bo_new,
   .bo_import = g_bo_import,
   .bo_free = g_bo_free,
   .submit = g_submit,
   .wait = g_wait,
};

void
mm_guard_install(struct mm_gpu *gpu, unsigned delay_min_us, unsigned delay_max_us)
{
   memset(&G, 0, sizeof(G));
   pthread_mutex_init(&G.lock, NULL);
   pthread_cond_init(&G.cond, NULL);
   G.gpu = gpu;
   G.real = gpu->ops;
   G.real_impl = gpu->impl;
   G.rand = 12345;
   G.delay_min_us = delay_min_us;
   G.delay_max_us = delay_max_us;
   g_ops.sync = G.real->sync ? g_sync : NULL;
   /* what is live already (the device's pools, the frame's textures): the fake GPU's list */
   struct mm_fake_gpu *f = gpu->impl;
   if (gpu->ops->bo_new && f && f->gpu.impl == f) {
      for (unsigned i = 0; i < f->nr_bos; i++)
         if (f->live[i])
            g_track(&f->bos[i], f->bos[i].imported, f->bos[i].name);
   }
   gpu->ops = &g_ops;
   pthread_create(&G.thread, NULL, g_thread, NULL);
}

void
mm_guard_scribble(unsigned every)
{
   pthread_mutex_lock(&G.lock);
   G.scribble_every = every;
   pthread_mutex_unlock(&G.lock);
}

void
mm_guard_fail_creates(unsigned every, const char *prefix)
{
   pthread_mutex_lock(&G.lock);
   G.fail_every = every;
   G.fail_count = 0;
   snprintf(G.fail_prefix, sizeof(G.fail_prefix), "%s", prefix ? prefix : "");
   pthread_mutex_unlock(&G.lock);
}

void
mm_guard_stats(struct mm_guard_stats *out)
{
   pthread_mutex_lock(&G.lock);
   *out = G.st;
   pthread_mutex_unlock(&G.lock);
}

void
mm_guard_remove(void)
{
   pthread_mutex_lock(&G.lock);
   while (G.count)
      pthread_cond_wait(&G.cond, &G.lock);
   G.stop = true;
   pthread_cond_broadcast(&G.cond);
   pthread_mutex_unlock(&G.lock);
   pthread_join(G.thread, NULL);
   G.gpu->ops = G.real;
   G.gpu->impl = G.real_impl;
   pthread_cond_destroy(&G.cond);
   pthread_mutex_destroy(&G.lock);
}
