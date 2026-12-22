/* SPDX-License-Identifier: MIT */
/*
 * P5: what one of Core Animation's draws costs the CPU in bytes. N12.1's spindump (phone 1, 10 December) put 76 % of
 * the render thread's samples in one memmove called from mm_pass_draw: a constant buffer bound at an offset off 16
 * bytes (Core Animation's uniform blocks, ~48 bytes each deep in a megabyte ring) was copied into the pass whole, the
 * rest of the buffer up to 64 KiB, read out of the buffer's own mapping -- write-combined on the phone, so the copy
 * stalled on every load. The copy is now cut to what the function can read (air.buffer_size).
 *
 * The test draws a flick-like pass of Core Animation's shape (indexed quads from a shared index buffer, vertices in a
 * buffer ring, a vertex and a fragment uniform block each bound at an unaligned offset into a 1 MiB ring, a texture)
 * and measures, a draw at a time:
 *   - the bytes the driver copied out of buffers (mm_draw_stats.buffer_read_bytes) and wrote to pass memory;
 *   - with the pages of every buffer and of the pass's memory protected before each draw, which pages the draw READ
 *     and which it WROTE (a fault handler tells the two apart, opens the page and counts it): the pass's memory must
 *     never be read (it is write-combined on the phone), and a buffer only for the few bytes a function reads.
 * Its mutation twin (mm_ubo_mutation: every air.buffer_size forgotten) brings the old copy back and must fail the
 * ceilings. The pass decodes clean through pandecode in both.
 */
#if !defined(__APPLE__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__linux__) && defined(__aarch64__)
#include <asm/sigcontext.h>
#endif
#if defined(__APPLE__)
#include <sys/ucontext.h>
#elif defined(__linux__)
#include <ucontext.h>
#endif

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#if defined(__SANITIZE_THREAD__)
#define P5_TSAN 1
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
#define P5_TSAN 1
#endif
#endif
#ifndef P5_TSAN
#define P5_TSAN 0
#endif

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

enum { P5_DRAWS = 64, P5_MAX_REGIONS = 512 };

/* ---- the watch: every buffer the driver makes is page-aligned memory the test can protect ---------------------- */

struct p5_region {
   char *cpu;
   uint64_t size, gpu;
   bool pass; /* a pass's descriptor memory (mm-pass); else a Metal buffer (mmd-buffer) */
   bool live;
};

static struct {
   const struct mm_gpu_ops *real;
   void *real_impl;
   pthread_mutex_t lock;
   struct p5_region regions[P5_MAX_REGIONS];
   size_t page;
   volatile sig_atomic_t armed;
   pthread_t thread;
   /* a draw's faults on the encoding thread: pages first read / first written */
   volatile unsigned pass_reads, pass_writes, buffer_reads, buffer_writes, unknown;
   volatile uintptr_t first_pass_read;
   bool kinds_known; /* the platform says whether a fault was a read or a write */
} p5w = {.lock = PTHREAD_MUTEX_INITIALIZER};

static bool
p5_watched_name(const char *name, bool *pass)
{
   if (!name)
      return false;
   *pass = !strncmp(name, "mm-pass", 7);
   return *pass || !strncmp(name, "mmd-buffer", 10);
}

static bool
p5_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   (void)impl;
   bool pass = false;
   if (!p5_watched_name(name, &pass))
      return p5w.real->bo_new(p5w.real_impl, size, exec, name, out);
   const uint64_t len = (size + p5w.page - 1) & ~(uint64_t)(p5w.page - 1);
   void *cpu = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
   if (cpu == MAP_FAILED)
      return false;
   if (!p5w.real->bo_import(p5w.real_impl, cpu, len, name, out)) {
      munmap(cpu, len);
      return false;
   }
   out->imported = false; /* the driver's own buffer, as bo_new's; the fake keeps it as caller memory (not freed) */
   pthread_mutex_lock(&p5w.lock);
   for (unsigned i = 0; i < P5_MAX_REGIONS; i++) {
      if (!p5w.regions[i].live) {
         p5w.regions[i] = (struct p5_region){.cpu = cpu, .size = len, .gpu = out->gpu, .pass = pass, .live = true};
         break;
      }
   }
   pthread_mutex_unlock(&p5w.lock);
   return true;
}

static void
p5_bo_free(void *impl, struct mm_bo *bo)
{
   (void)impl;
   void *cpu = NULL;
   uint64_t len = 0;
   pthread_mutex_lock(&p5w.lock);
   for (unsigned i = 0; i < P5_MAX_REGIONS; i++) {
      if (p5w.regions[i].live && p5w.regions[i].gpu == bo->gpu) {
         cpu = p5w.regions[i].cpu;
         len = p5w.regions[i].size;
         p5w.regions[i].live = false;
         break;
      }
   }
   pthread_mutex_unlock(&p5w.lock);
   p5w.real->bo_free(p5w.real_impl, bo);
   if (cpu)
      munmap(cpu, len);
}

static bool
p5_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   (void)impl;
   return p5w.real->bo_import(p5w.real_impl, cpu, size, name, out);
}

static bool
p5_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   (void)impl;
   return p5w.real->submit(p5w.real_impl, vtc_jc, frag_jc, seqno);
}

static int
p5_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   (void)impl;
   return p5w.real->wait(p5w.real_impl, seqno, timeout_ns);
}

/* P6: what the driver asks to clean or invalidate, a frame's worth (ops->sync; NULL ranges: everything) */
enum { P6_MAX_RANGES = 4096 };
static struct {
   uint64_t bytes;
   unsigned calls, n;
   bool all, overflow;
   struct mm_range r[P6_MAX_RANGES];
} p6s;

static void
p5_sync(void *impl, const struct mm_range *ranges, unsigned n)
{
   (void)impl;
   p6s.calls++;
   if (!ranges)
      p6s.all = true;
   for (unsigned i = 0; ranges && i < n; i++) {
      p6s.bytes += ranges[i].size;
      if (p6s.n < P6_MAX_RANGES)
         p6s.r[p6s.n++] = ranges[i];
      else
         p6s.overflow = true;
   }
   if (p5w.real->sync)
      p5w.real->sync(p5w.real_impl, ranges, n);
}

static const struct mm_gpu_ops p5_ops = {
   .bo_new = p5_bo_new,
   .bo_import = p5_bo_import,
   .bo_free = p5_bo_free,
   .submit = p5_submit,
   .wait = p5_wait,
   .sync = p5_sync,
};

/* 1 a write, 0 a read, -1 the platform does not say */
static int
p5_fault_is_write(void *ucv)
{
#if defined(__APPLE__) && defined(__aarch64__)
   const ucontext_t *uc = ucv;
   return (uc->uc_mcontext->__es.__esr >> 6) & 1; /* ESR_ELx.WnR of the data abort */
#elif defined(__APPLE__) && defined(__x86_64__)
   const ucontext_t *uc = ucv;
   return (uc->uc_mcontext->__es.__err >> 1) & 1;
#elif defined(__linux__) && defined(__x86_64__)
   const ucontext_t *uc = ucv;
   return (uc->uc_mcontext.gregs[REG_ERR] >> 1) & 1;
#elif defined(__linux__) && defined(__aarch64__)
   const ucontext_t *uc = ucv;
   const struct _aarch64_ctx *h = (const struct _aarch64_ctx *)uc->uc_mcontext.__reserved;
   while (h->magic && (const char *)h < (const char *)uc->uc_mcontext.__reserved + sizeof(uc->uc_mcontext.__reserved)) {
      if (h->magic == ESR_MAGIC)
         return (((const struct esr_context *)h)->esr >> 6) & 1;
      h = (const struct _aarch64_ctx *)((const char *)h + h->size);
   }
   return -1;
#else
   (void)ucv;
   return -1;
#endif
}

static void
p5_fault(int sig, siginfo_t *si, void *ucv)
{
   const uintptr_t a = (uintptr_t)si->si_addr;
   const struct p5_region *r = NULL;
   for (unsigned i = 0; p5w.armed && i < P5_MAX_REGIONS && !r; i++)
      if (p5w.regions[i].live && a >= (uintptr_t)p5w.regions[i].cpu && a < (uintptr_t)p5w.regions[i].cpu + p5w.regions[i].size)
         r = &p5w.regions[i];
   if (!r) { /* not ours: the default action, on the instruction's retry */
      signal(sig, SIG_DFL);
      return;
   }
   if (pthread_equal(pthread_self(), p5w.thread)) {
      const int w = p5_fault_is_write(ucv);
      if (w < 0)
         p5w.unknown++;
      else if (r->pass && w)
         p5w.pass_writes++;
      else if (r->pass) {
         if (!p5w.first_pass_read)
            p5w.first_pass_read = a;
         p5w.pass_reads++;
      } else if (w)
         p5w.buffer_writes++;
      else
         p5w.buffer_reads++;
   }
   mprotect((void *)(a & ~(uintptr_t)(p5w.page - 1)), p5w.page, PROT_READ | PROT_WRITE);
}

static void
p5_protect_all(int prot)
{
   pthread_mutex_lock(&p5w.lock);
   for (unsigned i = 0; i < P5_MAX_REGIONS; i++)
      if (p5w.regions[i].live)
         mprotect(p5w.regions[i].cpu, p5w.regions[i].size, prot);
   pthread_mutex_unlock(&p5w.lock);
}

/* ---- the flick pass --------------------------------------------------------------------------------------------- */

struct p5_frame {
   double draw_us;            /* the draws' calls (state and draw), on this host */
   unsigned draws;            /* drawn */
   struct mm_draw_stats st;   /* the device's, for the pass */
   unsigned pass_reads, pass_writes, buffer_reads, buffer_writes, unknown; /* pages, every draw's */
   unsigned max_buffer_reads; /* the most buffer pages one draw read */
   uintptr_t first_pass_read;
   bool decoded;
};

static double
p5_now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

static unsigned p5_ndraws = P5_DRAWS; /* a flick pass's draws */

struct p5_ctx {
   NmbDevice *dev;
   NmbRenderPipeline *rp;
   NmbBuffer *index, *verts, *uniforms;
   NmbTexture *target, *tex;
   NmbSampler *sampler;
};

/* Core Animation's way, per draw: the pipeline, the vertex ring at the quad's slot, the uniform ring at the draw's
 * block (vertex block at an offset of 12 mod 16, fragment block 8 bytes on), the layer's texture, an indexed quad
 * from the shared index buffer. watch: protect buffer and pass memory around each draw. */
static void
p5_flick_pass(const struct p5_ctx *c, bool watch, struct p5_frame *out)
{
   memset(out, 0, sizeof(*out));
   NmbQueue *q = mmd_queue_new(c->dev);
   NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
   struct NmbRenderPassDescriptor rp = {.width = 256, .height = 256};
   rp.colors[0] = (struct NmbPassAttachment){.texture = c->target, .load = 2 /* clear */, .store = 1};
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, &rp) : NULL;
   struct mm_draw_stats s0, s1;
   mm_objects_draw_stats(c->dev, &s0);
   struct mm_fake_gpu *f = mm_objects_fake_gpu(c->dev);
   const unsigned subs = f ? f->nr_submits : 0;
   const double vp[6] = {0, 0, 256, 256, 0, 1};
   bool ok = e && mmd_render_set_viewport(e, vp);
   p5w.thread = pthread_self();
   for (unsigned i = 0; ok && i < p5_ndraws; i++) {
      /* 56-byte blocks from 1164: every vertex block at 12 or 4 mod 16 and every fragment block (+8) at 4 or 12, never on a
       * 16-byte boundary, as Core Animation's are not */
      const uint64_t block = 1164 + 56ull * i;
      if (watch) {
         p5w.pass_reads = p5w.pass_writes = p5w.buffer_reads = p5w.buffer_writes = p5w.unknown = 0;
         p5w.first_pass_read = 0;
         p5w.armed = 1;
         p5_protect_all(PROT_NONE);
      }
      const double t0 = p5_now_us();
      ok = mmd_render_set_pipeline(e, c->rp) && mmd_encoder_set_buffer(e, 1, c->verts, 64ull * i, 0) &&
           mmd_encoder_set_buffer(e, 1, c->uniforms, block, 1) &&
           mmd_encoder_set_buffer(e, 2, c->uniforms, block + 8, 0) && mmd_encoder_set_texture(e, 2, c->tex, 0) &&
           mmd_encoder_set_sampler(e, 2, c->sampler, 0) &&
           mmd_render_draw_indexed(e, 3 /* triangle */, 6, 0 /* uint16 */, c->index, 0, 1, 0, 0);
      out->draw_us += p5_now_us() - t0;
      if (watch) {
         p5_protect_all(PROT_READ | PROT_WRITE);
         p5w.armed = 0;
         out->pass_reads += p5w.pass_reads;
         out->pass_writes += p5w.pass_writes;
         out->buffer_reads += p5w.buffer_reads;
         out->buffer_writes += p5w.buffer_writes;
         out->unknown += p5w.unknown;
         if (p5w.buffer_reads > out->max_buffer_reads)
            out->max_buffer_reads = p5w.buffer_reads;
         if (!out->first_pass_read)
            out->first_pass_read = p5w.first_pass_read;
      }
      out->draws += ok;
   }
   CHECK(ok, "P5: the flick pass's draws: %s", mmd_last_error());
   ok = ok && mmd_encoder_end(e);
   e = NULL;
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
   CHECK(ok, "P5: the flick pass ran: %s", mmd_last_error());
   mm_objects_draw_stats(c->dev, &s1);
   const uint64_t *a = (const uint64_t *)&s0, *b = (const uint64_t *)&s1;
   uint64_t *d = (uint64_t *)&out->st;
   for (unsigned i = 0; i < sizeof(s0) / sizeof(uint64_t); i++)
      d[i] = b[i] - a[i];
   out->decoded = true;
   for (unsigned i = subs; ok && f && i < f->nr_submits; i++) {
      const struct mm_fake_submit *sub = &f->submits[i % MM_FAKE_MAX_SUBMITS];
      char *text = NULL;
      bool v = !sub->vtc_jc || mm_test_decode(f, sub->vtc_jc, &text);
      free(text);
      text = NULL;
      bool g = !sub->frag_jc || mm_test_decode(f, sub->frag_jc, &text);
      CHECK(v && g, "P5: the flick pass decodes clean:\n%s", text ? text : "");
      free(text);
      out->decoded = out->decoded && v && g;
   }
   if (e)
      mmd_encoder_discard(e);
   if (cb)
      mmd_command_buffer_release(cb);
   if (q)
      mmd_queue_release(q);
}

static NmbRenderPipeline *
p5_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs)
{
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   d->vertex = vs;
   d->fragment = fs;
   d->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf, .blending = 1, .source_rgb = 1,
                                              .destination_rgb = 5, .source_alpha = 1, .destination_alpha = 5};
   d->vertex_inputs = 1;
   d->attributes[0] = (struct NmbVertexAttribute){29 /* float2 */, 0, 0};
   d->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   d->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, d);
   free(d);
   return p;
}

static void
p5_report(const char *what, const struct p5_frame *fr, bool watched)
{
   const double n = fr->draws ? fr->draws : 1;
   printf("mali-metal: P5 flick pass (%s): %u draws, %.0f B/draw to pass memory (%.0f B/draw zeroed), constant copies "
          "%.1f/draw (%.0f B/draw, %.0f B/draw out of buffers, %llu unbounded), indices read %.0f B/draw; %.1f us/draw",
          what, fr->draws, fr->st.pass_bytes / n, fr->st.pass_zeroed / n, fr->st.ubo_copies / n, fr->st.ubo_copy_bytes / n,
          fr->st.buffer_read_bytes / n, (unsigned long long)fr->st.ubo_unbounded, fr->st.index_read_bytes / n,
          fr->draw_us / n);
   if (watched)
      printf("; pages a draw touched: pass memory read %.2f, written %.2f; buffers read %.2f (at most %u), written %.2f",
             fr->pass_reads / n, fr->pass_writes / n, fr->buffer_reads / n, fr->max_buffer_reads,
             fr->buffer_writes / n);
   printf("\n");
}


/* ---- P7: the phone's unbounded copies --------------------------------------------------------------------------- */

/* P5 on phone 1 (spindump, 10 Dec), the Home Screen idle: "constant copies 10.0 (576.00 KiB, 576.00 KiB out of
 * buffers, 9.0 unbounded)" a frame, 56 KiB of pass memory a draw, and the memcpy 82-94 % of the render thread. Core
 * Animation reaches its uniforms through pointers (`constant T *`), which have no air.buffer_size, so P5 copied the
 * rest of the buffer, 64 KiB, for each. That shape here: mm_ptint_vs and mm_ptint_fs, each reading one element of a
 * pointer argument (bytes 8-15 and 32-47), both blocks bound off 16 bytes in the megabyte ring. Every draw must copy
 * exactly what the two loads reach (16 + 48 bytes, from each binding's offset), nothing unbounded, and write at most
 * 2 KiB of pass memory; the twin (mm_ubo_mutation 2: the loads' extents not used) copies 64 KiB a binding again. */
static void
p7_pointer_uniforms(struct p5_ctx *c)
{
   NmbLibrary *vl = mmd_library_new(c->dev, mm_ptint_vs_bc, mm_ptint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(c->dev, mm_ptint_fs_bc, mm_ptint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_ptint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_ptint_fs") : NULL;
   CHECK(vs && fs, "P7: mm_ptint_vs and mm_ptint_fs: %s", mmd_last_error());
   NmbRenderPipeline *keep = c->rp;
   for (unsigned twin = 0; vs && fs && twin < 2; twin++) {
      mm_ubo_mutation = twin ? 2 : 0;
      c->rp = p5_pipeline(c->dev, vs, fs);
      CHECK(c->rp, "P7%s: the pipeline: %s", twin ? " twin" : "", mmd_last_error());
      if (!c->rp)
         continue;
      struct p5_frame fr;
      p5_flick_pass(c, false, &fr);
      p5_report(twin ? "P7 twin, uniforms through pointers, extents unused" : "P7, uniforms through pointers", &fr,
                false);
      const double n = fr.draws ? fr.draws : 1;
      if (!twin) {
         CHECK(fr.draws == P5_DRAWS && fr.decoded, "P7: %u of %u draws, decoded clean", fr.draws, P5_DRAWS);
         CHECK(fr.st.ubo_copies == 2ull * fr.draws && fr.st.buffer_read_bytes == (16ull + 48) * fr.draws &&
                  !fr.st.ubo_unbounded,
               "P7: each draw copies what its loads reach through the two pointers, 16 + 48 bytes (copies %llu, %llu "
               "bytes, %llu unbounded)", (unsigned long long)fr.st.ubo_copies,
               (unsigned long long)fr.st.buffer_read_bytes, (unsigned long long)fr.st.ubo_unbounded);
         CHECK(fr.st.pass_bytes / n <= 2048, "P7: a draw writes at most 2 KiB of pass memory (%.0f B)",
               fr.st.pass_bytes / n);
      } else {
         CHECK(fr.st.ubo_unbounded == 2ull * fr.draws && fr.st.buffer_read_bytes / n >= 2 * 64.0 * 1024 &&
                  fr.st.pass_bytes / n > 2048,
               "P7 twin: the pointers unbounded again, 64 KiB a binding (%llu unbounded, %.0f B/draw out of "
               "buffers, %.0f B/draw of pass memory)", (unsigned long long)fr.st.ubo_unbounded,
               fr.st.buffer_read_bytes / n, fr.st.pass_bytes / n);
      }
      mmd_render_pipeline_release(c->rp);
   }
   mm_ubo_mutation = 0;
   c->rp = keep;
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
}

struct p7_cached {
   bool ok;
   uint64_t hits, compiles, writes;
   uint32_t vs_read, fs_read; /* the vertex function's bound of buffer 1, the fragment function's of buffer 0 */
};

/* mm_ptint_vs and mm_ptint_fs as one pipeline on a device whose shader cache is DIR */
static struct p7_cached
p7_cache_pipeline(const char *dir)
{
   struct p7_cached r = {0};
   NmbDevice *dev = mmd_device_open("fake", dir);
   NmbLibrary *vl = dev ? mmd_library_new(dev, mm_ptint_vs_bc, mm_ptint_vs_bc_size, true) : NULL;
   NmbLibrary *fl = dev ? mmd_library_new(dev, mm_ptint_fs_bc, mm_ptint_fs_bc_size, true) : NULL;
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_ptint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_ptint_fs") : NULL;
   NmbRenderPipeline *rp = vs && fs ? p5_pipeline(dev, vs, fs) : NULL;
   struct NmbShaderCacheStats st = {0};
   const struct mm_pipeline *p = rp ? mm_objects_pipeline(rp) : NULL;
   if (p && mmd_device_shader_cache_stats(dev, &st)) {
      r.ok = true;
      r.hits = st.hits;
      r.compiles = st.misses;
      r.writes = st.writes;
      r.vs_read = p->vs.ubo_read[1];
      r.fs_read = p->fs.ubo_read[0];
   }
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
   return r;
}

static void
p7_rm(const char *dir)
{
   char sub[600], path[900];
   snprintf(sub, sizeof(sub), "%s/mali-metal", dir);
   DIR *d = opendir(sub);
   for (struct dirent *e; d && (e = readdir(d));) {
      if (e->d_name[0] == '.')
         continue;
      snprintf(path, sizeof(path), "%s/%s", sub, e->d_name);
      unlink(path);
   }
   if (d)
      closedir(d);
   rmdir(sub);
   rmdir(dir);
}

/* P7: the phones' caches hold every Core Animation pipeline already (P2-P6, MM_CACHE_VERSION 8, all found), made
 * before the extents. Such an entry, of a function reading through a pointer, is compiled once more and stored with
 * them; from then on it is found and bounded. Made here by the twin (mutation 2 stores no extents): the next device
 * compiles both functions again (nothing found) and bounds them, the one after finds both and bounds them. The
 * entries of functions whose constant buffers have their own sizes are left as they are (test_n5's golden entries,
 * made before P7, are still found as they are). */
static void
p7_cache(void)
{
   char dir[] = "/tmp/mm-p7-cache-XXXXXX";
   if (!mkdtemp(dir)) {
      CHECK(false, "P7: a cache directory");
      return;
   }
   mm_ubo_mutation = 2;
   const struct p7_cached old = p7_cache_pipeline(dir);
   mm_ubo_mutation = 0;
   const struct p7_cached up = p7_cache_pipeline(dir), again = p7_cache_pipeline(dir);
   printf("mali-metal: P7 cache: before the extents %llu compiled, bounds %u/%u; then %llu found, %llu compiled, "
          "bounds %u/%u; then %llu found, %llu compiled, bounds %u/%u\n",
          (unsigned long long)old.compiles, old.vs_read, old.fs_read, (unsigned long long)up.hits,
          (unsigned long long)up.compiles, up.vs_read, up.fs_read, (unsigned long long)again.hits,
          (unsigned long long)again.compiles, again.vs_read, again.fs_read);
   CHECK(old.ok && old.compiles == 2 && old.writes == 2 && !old.vs_read && !old.fs_read,
         "P7 twin: entries without the extents, the pointers unbounded (%llu compiled, bounds %u/%u)",
         (unsigned long long)old.compiles, old.vs_read, old.fs_read);
   CHECK(up.ok && up.hits == 0 && up.compiles == 2 && up.writes == 2 && up.vs_read == 16 && up.fs_read == 48,
         "P7: an entry without the extents compiled again, once, and stored with them (%llu found, %llu compiled, "
         "%llu written, bounds %u/%u)", (unsigned long long)up.hits, (unsigned long long)up.compiles,
         (unsigned long long)up.writes, up.vs_read, up.fs_read);
   CHECK(again.ok && again.hits == 2 && again.compiles == 0 && again.vs_read == 16 && again.fs_read == 48,
         "P7: then found, bounded from the cache (%llu found, %llu compiled, bounds %u/%u)",
         (unsigned long long)again.hits, (unsigned long long)again.compiles, again.vs_read, again.fs_read);
   p7_rm(dir);
}

/* ---- P6: what a frame syncs ------------------------------------------------------------------------------------ */

/* P4's "sync why" (phone 2, 10 Dec): the Home Screen's frames, idle or in a flick, clean 4.7-7.3 MiB of plain
 * buffers before every submit, all but a few KiB of it one 4379 KiB no-copy buffer -- Core Animation's shared
 * vertex, index and uniform memory -- because each draw named the rest of every binding (from its offset to the
 * buffer's end) and the ranges merged into the whole buffer. A frame of that shape here: one 4480 KiB no-copy
 * buffer holding the indices, a vertex ring and a uniform ring; 64 quads, each with its 64 bytes of vertices, a
 * vertex and a fragment uniform block -- half of them on 16 bytes (read in place by the GPU), half off (copied by
 * the CPU, not read by the GPU). The bytes handed to ops->sync must cover every byte the GPU reads (checked range by
 * range) and be few; the twin (mm_sync_mutation) syncs every binding's rest again and must break the ceiling. */
enum { P6_BUFFER = 4480 * 1024, P6_VERTS = 64 * 1024, P6_UNIFORMS = 1024 * 1024 };

struct p6_frame {
   uint64_t bytes;   /* handed to ops->sync */
   unsigned ranges, calls;
   bool all, covered;
   uint64_t missed;  /* the first GPU read not covered, buffer offset + 1 */
};

static bool
p6_covered(uint64_t lo, uint64_t hi)
{
   /* every byte of [lo, hi) in some range of the frame's (ranges may abut: walk forward) */
   uint64_t at = lo;
   bool moved = true;
   while (at < hi && moved) {
      moved = false;
      for (unsigned i = 0; i < p6s.n; i++) {
         if (p6s.r[i].gpu <= at && at < p6s.r[i].gpu + p6s.r[i].size) {
            at = p6s.r[i].gpu + p6s.r[i].size;
            moved = true;
         }
      }
   }
   return at >= hi;
}

static void
p6_sync_frame(const struct p5_ctx *c, NmbBuffer *shared, struct p6_frame *out)
{
   memset(out, 0, sizeof(*out));
   memset(&p6s, 0, sizeof(p6s));
   const uint64_t base = mmd_buffer_gpu_address(shared);
   NmbQueue *q = mmd_queue_new(c->dev);
   NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
   struct NmbRenderPassDescriptor rp = {.width = 256, .height = 256};
   rp.colors[0] = (struct NmbPassAttachment){.texture = c->target, .load = 2, .store = 1};
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, &rp) : NULL;
   const double vp[6] = {0, 0, 256, 256, 0, 1};
   bool ok = e && mmd_render_set_viewport(e, vp);
   for (unsigned i = 0; ok && i < P5_DRAWS; i++) {
      const uint64_t vo = P6_VERTS + 64ull * i;
      const uint64_t block = (i & 1) ? P6_UNIFORMS + 1164 + 56ull * i : P6_UNIFORMS + 8192 + 64ull * i;
      const uint64_t fblock = (i & 1) ? block + 8 : block + 16;
      ok = mmd_render_set_pipeline(e, c->rp) && mmd_encoder_set_buffer(e, 1, shared, vo, 0) &&
           mmd_encoder_set_buffer(e, 1, shared, block, 1) && mmd_encoder_set_buffer(e, 2, shared, fblock, 0) &&
           mmd_encoder_set_texture(e, 2, c->tex, 0) && mmd_encoder_set_sampler(e, 2, c->sampler, 0) &&
           mmd_render_draw_indexed(e, 3, 6, 0, shared, 0, 1, 0, 0);
   }
   CHECK(ok, "P6: the frame's draws: %s", mmd_last_error());
   ok = ok && mmd_encoder_end(e);
   e = NULL;
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
   CHECK(ok, "P6: the frame ran: %s", mmd_last_error());
   out->bytes = p6s.bytes;
   out->ranges = p6s.n;
   out->calls = p6s.calls;
   out->all = p6s.all || p6s.overflow;
   /* what the GPU reads of the shared buffer: the indices, each quad's vertices, the in-place uniform blocks */
   bool cov = p6_covered(base, base + 12);
   if (!cov)
      out->missed = 1;
   for (unsigned i = 0; i < P5_DRAWS; i++) {
      const uint64_t vo = P6_VERTS + 64ull * i;
      bool v = p6_covered(base + vo, base + vo + 64);
      bool u = true;
      if (!(i & 1)) {
         const uint64_t block = P6_UNIFORMS + 8192 + 64ull * i;
         u = p6_covered(base + block, base + block + 8) && p6_covered(base + block + 16, base + block + 32);
      }
      if ((!v || !u) && !out->missed)
         out->missed = (v ? P6_UNIFORMS + 8192 + 64ull * i : vo) + 1;
      cov = cov && v && u;
   }
   out->covered = p6s.all || cov;
   if (e)
      mmd_encoder_discard(e);
   if (cb)
      mmd_command_buffer_release(cb);
   if (q)
      mmd_queue_release(q);
}

static void
p6_report(const char *what, const struct p6_frame *fr)
{
   printf("mali-metal: P6 frame out of one %u KiB no-copy buffer (%s): %u draws, synced %.1f KiB (%.0f B/draw) in %u "
          "ranges, %u calls%s; every byte the GPU reads covered: %s\n", P6_BUFFER / 1024, what, P5_DRAWS,
          fr->bytes / 1024.0, (double)fr->bytes / P5_DRAWS, fr->ranges, fr->calls, fr->all ? ", EVERYTHING" : "",
          fr->covered ? "yes" : "NO");
}

static void
p6_test(struct p5_ctx *c, struct mm_gpu *gpu)
{
   void *mem = mmap(NULL, P6_BUFFER, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
   CHECK(mem != MAP_FAILED, "P6: the shared buffer's memory");
   if (mem == MAP_FAILED)
      return;
   const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
   memcpy(mem, quad, sizeof(quad));
   for (unsigned i = 0; i < P5_DRAWS; i++) {
      const float x = -1 + (i % 8) * 0.25f, y = -1 + (i / 8) * 0.25f;
      const float q[16] = {x, y, 0, 0, x + 0.25f, y, 1, 0, x, y + 0.25f, 0, 1, x + 0.25f, y + 0.25f, 1, 1};
      memcpy((char *)mem + P6_VERTS + 64 * i, q, sizeof(q));
   }
   for (unsigned i = 0; i < (P6_BUFFER - P6_UNIFORMS) / 4; i++)
      ((float *)((char *)mem + P6_UNIFORMS))[i] = 0.5f;
   NmbBuffer *shared = mmd_buffer_new_no_copy(c->dev, mem, P6_BUFFER, 0);
   CHECK(shared, "P6: the no-copy buffer: %s", mmd_last_error());
   const bool by_caller = gpu->sync_by_caller;
   gpu->sync_by_caller = true; /* the DRM backend's way: the caller names each submission's ranges */
   if (shared) {
      struct p6_frame warm, fixed, twin;
      p6_sync_frame(c, shared, &warm);
      p6_sync_frame(c, shared, &fixed);
      p6_report("fixed", &fixed);
      CHECK(!fixed.all && fixed.covered, "P6: the frame's ranges cover every byte the GPU reads (first missed: buffer "
            "offset %llu)", (unsigned long long)(fixed.missed ? fixed.missed - 1 : 0));
      /* the indices, 64 x 64 bytes of vertices, 32 x 24 bytes of uniforms in place: about 4.9 KiB */
      CHECK(fixed.bytes <= 8 * 1024, "P6: a frame syncs at most 8 KiB of the shared buffer (%llu bytes)",
            (unsigned long long)fixed.bytes);
      mm_sync_mutation = 1;
      p6_sync_frame(c, shared, &twin);
      mm_sync_mutation = 0;
      p6_report("twin: every binding's rest", &twin);
      CHECK(twin.bytes >= 4ull << 20, "P6 twin: the old ranges sync the shared buffer whole again (%.1f KiB)",
            twin.bytes / 1024.0);
      struct p6_frame under;
      mm_sync_mutation = 2;
      p6_sync_frame(c, shared, &under);
      mm_sync_mutation = 0;
      p6_report("twin: vertices not named", &under);
      CHECK(!under.covered, "P6 twin: the coverage check sees the vertices the GPU reads go unsynced");
      (void)warm;
      mmd_buffer_release(shared);
   }
   gpu->sync_by_caller = by_caller;
   munmap(mem, P6_BUFFER);
}

/* ---- P8: the Home Screen's shape: vertices read through a `device` buffer ------------------------------------- */

/* P7's "sync why" (phone 2, 10 Dec): the encode side fixed (constant copies 0.14 KiB a frame, none unbounded) but the
 * idle Home Screen still cleaned 4785 KiB of plain buffers before every submit, 4379 KiB of it one buffer: Core
 * Animation's no-copy memory, which its fixed_vert_lph_spc reads its vertices out of as a `device` buffer by
 * [[vertex_id]] -- a binding P6 kept whole (from its offset to the buffer's end). That frame here: one 4480 KiB no-copy
 * buffer holding the indices, the vertices (from 101 KiB, so a binding's rest is the phone's 4379 KiB) and the
 * uniforms; 11 indexed quads through mm_devbuf_vs (positions `device`, buffer 2; a 16-byte tint, buffer 1) and
 * mm_devbuf_unused_fs (a device buffer 0 bound and never read, as QuartzCore's fixed_frag_lph_cph); half the quads at a
 * base vertex, half moved by setVertexBufferOffset:, and the buffer also bound to a vertex slot no function reads.
 * The bytes handed to ops->sync must cover every byte the GPU reads and stay under 4 KiB; "sync why"'s attribution
 * must name the largest range's binding; the twin (mm_dev_mutation 1: device buffers whole again) syncs the rest of
 * the buffer and is named "vertex device buffer 2". */
enum { P8_BUFFER = 4480 * 1024, P8_POS = 101 * 1024, P8_UNI = 1024 * 1024, P8_QUADS = 11 };

struct p8_frame {
   struct p6_frame f;
   uint64_t largest;
   struct mm_range use;
};

static NmbRenderPipeline *
p8_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs)
{
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   d->vertex = vs;
   d->fragment = fs;
   d->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, d);
   free(d);
   return p;
}

static void
p8_frame(const struct p5_ctx *c, NmbRenderPipeline *rp, NmbBuffer *shared, struct p8_frame *out)
{
   memset(out, 0, sizeof(*out));
   memset(&p6s, 0, sizeof(p6s));
   uint64_t drop;
   struct mm_range dropu;
   mm_objects_sync_largest(c->dev, &drop, &dropu, true);
   const uint64_t base = mmd_buffer_gpu_address(shared);
   NmbQueue *q = mmd_queue_new(c->dev);
   NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
   struct NmbRenderPassDescriptor pd = {.width = 256, .height = 256};
   pd.colors[0] = (struct NmbPassAttachment){.texture = c->target, .load = 2, .store = 1};
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, &pd) : NULL;
   struct mm_fake_gpu *fg = mm_objects_fake_gpu(c->dev);
   const unsigned subs = fg ? fg->nr_submits : 0;
   const double vp[6] = {0, 0, 256, 256, 0, 1};
   bool ok = e && mmd_render_set_viewport(e, vp) && mmd_render_set_pipeline(e, rp) &&
             mmd_encoder_set_buffer(e, 1, shared, P8_POS, 2) && mmd_encoder_set_buffer(e, 1, shared, 0, 5) &&
             mmd_encoder_set_buffer(e, 2, shared, P8_UNI + 4096, 0);
   for (unsigned i = 0; ok && i < P8_QUADS; i++) {
      /* the tint: on 16 bytes (read in place) or off (copied) */
      const uint64_t tint = (i & 1) ? P8_UNI + 72ull * i + 8 : P8_UNI + 64ull * i;
      const bool by_offset = i & 1; /* setVertexBufferOffset: to this quad's vertices, base vertex 0 */
      ok = mmd_encoder_set_buffer(e, 1, shared, tint, 1) &&
           (!by_offset || mmd_encoder_set_buffer_offset(e, 1, P8_POS + 64ull * i, 2)) &&
           (by_offset || mmd_encoder_set_buffer_offset(e, 1, P8_POS, 2)) &&
           mmd_render_draw_indexed(e, 3, 6, 0, shared, 0, 1, by_offset ? 0 : 4 * (int32_t)i, 0);
   }
   CHECK(ok, "P8: the frame's draws: %s", mmd_last_error());
   ok = ok && mmd_encoder_end(e);
   e = NULL;
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
   CHECK(ok, "P8: the frame ran: %s", mmd_last_error());
   CHECK(fg && subs < fg->nr_submits, "P8: the frame submitted");
   for (unsigned i = subs; ok && fg && i < fg->nr_submits; i++) {
      const struct mm_fake_submit *sub = &fg->submits[i % MM_FAKE_MAX_SUBMITS];
      char *text = NULL;
      bool v = !sub->vtc_jc || mm_test_decode(fg, sub->vtc_jc, &text);
      free(text);
      text = NULL;
      bool g = !sub->frag_jc || mm_test_decode(fg, sub->frag_jc, &text);
      CHECK(v && g, "P8: the frame decodes clean:\n%s", text ? text : "");
      free(text);
   }
   out->f.bytes = p6s.bytes;
   out->f.ranges = p6s.n;
   out->f.calls = p6s.calls;
   out->f.all = p6s.all || p6s.overflow;
   bool cov = p6_covered(base, base + 12);
   if (!cov)
      out->f.missed = 1;
   for (unsigned i = 0; i < P8_QUADS; i++) {
      const uint64_t vo = P8_POS + 64ull * i;
      bool v = p6_covered(base + vo, base + vo + 64), u = true;
      if (!(i & 1))
         u = p6_covered(base + P8_UNI + 64ull * i, base + P8_UNI + 64ull * i + 16);
      if ((!v || !u) && !out->f.missed)
         out->f.missed = (v ? P8_UNI + 64ull * i : vo) + 1;
      cov = cov && v && u;
   }
   out->f.covered = p6s.all || cov;
   mm_objects_sync_largest(c->dev, &out->largest, &out->use, true);
   if (cb)
      mmd_command_buffer_release(cb);
   if (q)
      mmd_queue_release(q);
}

static void
p8_report(const char *what, const struct p8_frame *fr)
{
   printf("mali-metal: P8 Home Screen frame out of one %u KiB no-copy buffer (%s): %u indexed quads, synced %.1f KiB in "
          "%u ranges, %u calls%s; every byte the GPU reads covered: %s; largest one buffer %.1f KiB, most of it (%.1f "
          "KiB) in a range named for %s %u\n", P8_BUFFER / 1024, what, P8_QUADS, fr->f.bytes / 1024.0, fr->f.ranges,
          fr->f.calls, fr->f.all ? ", EVERYTHING" : "", fr->f.covered ? "yes" : "NO", fr->largest / 1024.0,
          fr->use.size / 1024.0, fr->use.kind < MM_USE_KINDS ? mm_use_kind_names[fr->use.kind] : "?", fr->use.slot);
}

static void
p8_test(struct p5_ctx *c, struct mm_gpu *gpu)
{
   NmbLibrary *vl = mmd_library_new(c->dev, mm_devbuf_vs_bc, mm_devbuf_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(c->dev, mm_devbuf_unused_fs_bc, mm_devbuf_unused_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_devbuf_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_devbuf_unused_fs") : NULL;
   NmbRenderPipeline *rp = vs && fs ? p8_pipeline(c->dev, vs, fs) : NULL;
   CHECK(rp, "P8: mm_devbuf_vs / mm_devbuf_unused_fs: %s", mmd_last_error());
   const struct mm_pipeline *p = rp ? mm_objects_pipeline(rp) : NULL;
   CHECK(p && (p->vs.dev_known >> 2 & 1) && p->vs.dev_kmin[2] == 16 && p->vs.dev_kmax[2] == 16 &&
            p->vs.dev_cmin[2] == 0 && p->vs.dev_end[2] == 16,
         "P8: mm_devbuf_vs reads device buffer 2 at 16 x vertex_id, 16 bytes (known %d, k %u-%u, c %u, end %u)",
         p ? (int)(p->vs.dev_known >> 2 & 1) : -1, p ? p->vs.dev_kmin[2] : 0, p ? p->vs.dev_kmax[2] : 0,
         p ? p->vs.dev_cmin[2] : 0, p ? p->vs.dev_end[2] : 0);
   void *mem = mmap(NULL, P8_BUFFER, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
   CHECK(mem != MAP_FAILED, "P8: the shared buffer's memory");
   if (mem == MAP_FAILED || !rp)
      goto out;
   const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
   memcpy(mem, quad, sizeof(quad));
   for (unsigned i = 0; i < P8_QUADS; i++) {
      const float x = -1 + (i % 4) * 0.5f, y = -1 + (i / 4) * 0.5f;
      const float v[16] = {x, y, 0, 1, x + 0.5f, y, 0, 1, x, y + 0.5f, 0, 1, x + 0.5f, y + 0.5f, 0, 1};
      memcpy((char *)mem + P8_POS + 64 * i, v, sizeof(v));
   }
   for (unsigned i = 0; i < (P8_BUFFER - P8_UNI) / 4; i++)
      ((float *)((char *)mem + P8_UNI))[i] = 0.5f;
   NmbBuffer *shared = mmd_buffer_new_no_copy(c->dev, mem, P8_BUFFER, 0);
   CHECK(shared, "P8: the no-copy buffer: %s", mmd_last_error());
   const bool by_caller = gpu->sync_by_caller;
   gpu->sync_by_caller = true;
   if (shared) {
      struct p8_frame warm, fixed, twin;
      p8_frame(c, rp, shared, &warm);
      p8_frame(c, rp, shared, &fixed);
      p8_report("fixed", &fixed);
      CHECK(!fixed.f.all && fixed.f.covered, "P8: the frame's ranges cover every byte the GPU reads (first missed: "
            "buffer offset %llu)", (unsigned long long)(fixed.f.missed ? fixed.f.missed - 1 : 0));
      /* the indices, 11 x 64 bytes of vertices, 6 tints in place: under 1 KiB */
      CHECK(fixed.f.bytes <= 4 * 1024, "P8: a Home Screen frame syncs at most 4 KiB of the shared buffer (%llu bytes)",
            (unsigned long long)fixed.f.bytes);
      CHECK(fixed.largest <= 4 * 1024 && fixed.use.big && fixed.use.kind < MM_USE_KINDS,
            "P8: sync why's largest one buffer is small and named (%llu bytes, kind %u)",
            (unsigned long long)fixed.largest, fixed.use.kind);
      mm_dev_mutation = 1;
      p8_frame(c, rp, shared, &twin);
      mm_dev_mutation = 0;
      p8_report("twin: device buffers whole", &twin);
      CHECK(twin.f.bytes >= 4300ull * 1024 && twin.largest >= 4300ull * 1024,
            "P8 twin: the device binding's rest synced again, the phone's 4379 KiB (%.1f KiB, largest %.1f KiB)",
            twin.f.bytes / 1024.0, twin.largest / 1024.0);
      CHECK(twin.use.kind == MM_USE_VS_DEVICE && twin.use.slot == 2 && twin.use.size >= 4300ull * 1024,
            "P8 twin: sync why names the vertex device buffer 2 for it (kind %u slot %u, %.1f KiB)", twin.use.kind,
            twin.use.slot, twin.use.size / 1024.0);
      (void)warm;
      mmd_buffer_release(shared);
   }
   gpu->sync_by_caller = by_caller;
   munmap(mem, P8_BUFFER);
out:
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
}

/* ---- P10b: frame timing ------------------------------------------------------------------------------------------ */

/* The frames are P10's shape (P10 itself was reverted: #570): a 1024 x 1094 BGRA8 linear texture from 101 KiB into a
 * 4480 KiB no-copy buffer, drawn by quads whose vertices and uniforms are in a second no-copy buffer (the P6 frame's). */
enum { P10_BUFFER = 4480 * 1024, P10_OFFSET = 101 * 1024, P10_W = 1024, P10_H = 1094, P10_QUADS = 11 };

/* P10b: one frame for the frame timing line: `encode_ms` between the command buffer's making and its commit, the fake
 * GPU held `hold_ms` past its submit (the completion's wait blocks on it), waitUntilScheduled called in between */
static void
p10b_sleep_ms(unsigned ms)
{
   struct timespec ts = {ms / 1000, (long)(ms % 1000) * 1000000L};
   while (nanosleep(&ts, &ts) != 0)
      ;
}

static bool
p10b_frame(const struct p5_ctx *c, NmbBuffer *shared, NmbTexture *tex, unsigned encode_ms, unsigned hold_ms)
{
   NmbQueue *q = mmd_queue_new(c->dev);
   NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
   struct NmbRenderPassDescriptor rp = {.width = 256, .height = 256};
   rp.colors[0] = (struct NmbPassAttachment){.texture = c->target, .load = 2, .store = 1};
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, &rp) : NULL;
   struct mm_fake_gpu *fg = mm_objects_fake_gpu(c->dev);
   const double vp[6] = {0, 0, 256, 256, 0, 1};
   bool ok = e && fg && mmd_render_set_viewport(e, vp) && mmd_render_set_pipeline(e, c->rp) &&
             mmd_encoder_set_buffer(e, 1, shared, P6_VERTS, 0) && mmd_encoder_set_buffer(e, 1, shared, P6_UNIFORMS + 8192, 1) &&
             mmd_encoder_set_buffer(e, 2, shared, P6_UNIFORMS + 8192 + 16, 0) && mmd_encoder_set_texture(e, 2, tex, 0) &&
             mmd_encoder_set_sampler(e, 2, c->sampler, 0) && mmd_render_draw_indexed(e, 3, 6, 0, shared, 0, 1, 0, 0) &&
             mmd_encoder_end(e);
   p10b_sleep_ms(encode_ms);
   if (ok)
      mm_fake_gpu_hold(fg, true);
   ok = ok && mmd_command_buffer_commit(cb);
   if (ok)
      mmd_command_buffer_wait_scheduled(cb);
   p10b_sleep_ms(hold_ms);
   if (fg)
      mm_fake_gpu_hold(fg, false);
   ok = ok && mmd_command_buffer_wait(cb, 5000) == 0;
   CHECK(ok, "P10b: the frame ran: %s", mmd_last_error());
   if (cb)
      mmd_command_buffer_release(cb);
   if (q)
      mmd_queue_release(q);
   return ok;
}

static void
p10b_test(const struct p5_ctx *c, NmbBuffer *shared, NmbTexture *tex)
{
   struct mm_frame_timing ft;
   p10b_sleep_ms(60); /* (the first gap counted from the frames above) */
   mm_objects_frame_timing(c->dev, &ft, true); /* a new interval */
   bool ok = true;
   for (unsigned i = 0; i < 6 && ok; i++) {
      ok = p10b_frame(c, shared, tex, 6, 30);
      p10b_sleep_ms(20); /* commits about 56 ms apart: three refreshes or more */
   }
   mm_objects_frame_timing(c->dev, &ft, true);
   printf("mali-metal: P10b frame timing, 6 frames (6 ms encoding, the GPU held 30 ms, 56 ms apart): n %u; new to "
          "commit p50 %.1f; submits p50 %.1f max %.1f; scheduled to done p50 %.1f; new to done p50 %.1f; since "
          "the last commit p50 %.1f; waitUntilScheduled max %.1f; gaps 0/1/2/3+ refreshes %u/%u/%u/%u; slowest %.1f, "
          "%.1f, %.1f\n", ft.n, ft.p50[MM_FT_ENCODE], ft.p50[MM_FT_SUBMIT], ft.max[MM_FT_SUBMIT], ft.p50[MM_FT_GPU],
          ft.p50[MM_FT_TOTAL], ft.p50[MM_FT_INTERVAL], ft.max[MM_FT_WAIT], ft.vsyncs[0], ft.vsyncs[1], ft.vsyncs[2],
          ft.vsyncs[3], ft.slow[0].ms[MM_FT_INTERVAL], ft.slow[1].ms[MM_FT_INTERVAL], ft.slow[2].ms[MM_FT_INTERVAL]);
   CHECK(ok && ft.n == 6, "P10b: 6 command buffers with passes recorded (%u)", ft.n);
   CHECK(ft.p50[MM_FT_ENCODE] >= 5.5f && ft.p50[MM_FT_ENCODE] < ft.p50[MM_FT_TOTAL],
         "P10b: new to commit holds the encoding time (p50 %.1f ms)", ft.p50[MM_FT_ENCODE]);
   CHECK(ft.p50[MM_FT_GPU] >= 25.0f && ft.p50[MM_FT_SUBMIT] < ft.p50[MM_FT_GPU] / 2,
         "P10b: the held GPU is in scheduled to done (p50 %.1f ms), not submits (p50 %.1f ms)",
         ft.p50[MM_FT_GPU], ft.p50[MM_FT_SUBMIT]);
   CHECK(ft.passes_p50 == 1 && ft.passes_max == 1 && ft.slow[0].passes == 1 && ft.max[MM_FT_SYNC] < ft.p50[MM_FT_GPU],
         "P10b: one pass each (p50 %u, max %u); the cache sync took %.1f ms at most", ft.passes_p50, ft.passes_max,
         ft.max[MM_FT_SYNC]);
   CHECK(ft.p50[MM_FT_TOTAL] >= ft.p50[MM_FT_GPU] + 5.0f, "P10b: new to done covers both (p50 %.1f ms)",
         ft.p50[MM_FT_TOTAL]);
   CHECK(ft.vsyncs[3] == 6 && ft.vsyncs[0] + ft.vsyncs[1] + ft.vsyncs[2] == 0 && ft.p50[MM_FT_INTERVAL] >= 50.0f,
         "P10b: commits about 56 ms apart count as 3+ refreshes (%u of 6; p50 %.1f ms)", ft.vsyncs[3],
         ft.p50[MM_FT_INTERVAL]);
   CHECK(ft.nslow == 3 && ft.slow[0].ms[MM_FT_INTERVAL] >= ft.slow[1].ms[MM_FT_INTERVAL] &&
             ft.slow[1].ms[MM_FT_INTERVAL] >= ft.slow[2].ms[MM_FT_INTERVAL] &&
             ft.slow[2].ms[MM_FT_INTERVAL] >= ft.p50[MM_FT_INTERVAL],
         "P10b: the three slowest gaps, longest first");
   CHECK(ft.max[MM_FT_WAIT] < ft.p50[MM_FT_GPU] && ft.max[MM_FT_COMPILE] == 0.0f,
         "P10b: waitUntilScheduled did not wait for the GPU (max %.1f ms) and nothing compiled (%.1f ms)", ft.max[MM_FT_WAIT],
         ft.max[MM_FT_COMPILE]);
   mm_objects_frame_timing(c->dev, &ft, true);
   CHECK(ft.n == 0, "P10b: a reset starts a new interval (%u)", ft.n);

   /* twin: the scheduled time not taken -- the held GPU lands in submits, which the check above catches */
   mm_timing_mutation = 1;
   for (unsigned i = 0; i < 3 && ok; i++)
      ok = p10b_frame(c, shared, tex, 0, 30);
   mm_timing_mutation = 0;
   mm_objects_frame_timing(c->dev, &ft, true);
   printf("mali-metal: P10b twin (scheduled time not taken): submits p50 %.1f, scheduled to done p50 %.1f\n",
          ft.p50[MM_FT_SUBMIT], ft.p50[MM_FT_GPU]);
   CHECK(ok && ft.n == 3 && ft.p50[MM_FT_SUBMIT] >= 25.0f && ft.p50[MM_FT_GPU] < 1.0f,
         "P10b twin: without the scheduled time the GPU's 30 ms read as submits (p50 %.1f)",
         ft.p50[MM_FT_SUBMIT]);
}

/* P10's misses (phone 2, 10 Dec: Settings icons blank, Spotlight suggestions stale): the CPU writes an image over a
 * no-copy buffer by paths Metal never reports. Each must be cleaned before the next frame that samples it. Paths: a
 * pointer from -[MTLBuffer contents] kept from before the first frame; the caller's own pointer (no contents call at
 * all); a write from another thread; replaceRegion. Twin: mm_tex_once_mutation 1 (P10's way) misses them. */
struct p11_write {
   uint8_t *p;
   size_t at;
};

static void *
p11_writer(void *arg)
{
   const struct p11_write *w = arg;
   memset(w->p + w->at, 0x37, 64);
   return NULL;
}

static unsigned
p11_paths(const struct p5_ctx *c, NmbBuffer *shared, NmbBuffer *img, NmbTexture *tex, uint8_t *imem, bool *caught)
{
   const uint64_t ib = mmd_buffer_gpu_address(img);
   uint8_t *kept = mmd_buffer_contents(img); /* (taken once, before the frames, as Core Animation's atlases do) */
   unsigned missed = 0;
   for (unsigned path = 0; path < 4; path++) {
      const size_t at = P10_OFFSET + 4096ull * (100 + 200 * path) + 128; /* a row of the image, a line of it */
      p10b_frame(c, shared, tex, 0, 0); /* clean as of now */
      bool ok = true;
      if (path == 0)
         memset(kept + at, 0x11, 64);
      else if (path == 1)
         memset(imem + at, 0x22, 64);
      else if (path == 2) {
         struct p11_write w = {kept, at};
         pthread_t t;
         ok = pthread_create(&t, NULL, p11_writer, &w) == 0 && pthread_join(t, NULL) == 0;
      } else {
         uint32_t px[16];
         memset(px, 0x44, sizeof(px));
         const uint64_t region[6] = {32, 100 + 200 * path, 0, 16, 1, 1};
         ok = mmd_texture_replace(tex, region, 0, 0, px, sizeof(px), 0, sizeof(px));
      }
      memset(&p6s, 0, sizeof(p6s));
      ok = ok && p10b_frame(c, shared, tex, 0, 0);
      caught[path] = ok && (p6s.all || p6_covered(ib + at, ib + at + 64));
      missed += !caught[path];
   }
   return missed;
}

static void
p11_test(const struct p5_ctx *c, NmbBuffer *shared, NmbBuffer *img, NmbTexture *tex, uint8_t *imem)
{
   static const char *const names[4] = {"a kept contents pointer", "the caller's own pointer", "another thread",
                                         "replaceRegion"};
   bool caught[4], twin[4];
   const unsigned missed = p11_paths(c, shared, img, tex, imem, caught);
   mm_tex_once_mutation = 1;
   const unsigned twin_missed = p11_paths(c, shared, img, tex, imem, twin);
   mm_tex_once_mutation = 0;
   printf("mali-metal: P11 CPU writes to an image over a no-copy buffer, cleaned before the next frame: %s %s, %s %s, "
          "%s %s, %s %s; twin (P10's way): %u of 4 missed\n", names[0], caught[0] ? "yes" : "NO", names[1],
          caught[1] ? "yes" : "NO", names[2], caught[2] ? "yes" : "NO", names[3], caught[3] ? "yes" : "NO", twin_missed);
   for (unsigned i = 0; i < 4; i++)
      CHECK(caught[i], "P11: a CPU write through %s is cleaned before the next frame samples it", names[i]);
   CHECK(missed == 0 && twin_missed >= 3 && !twin[0] && !twin[1] && !twin[2],
         "P11 twin: P10's way misses the kept pointer, the caller's pointer and the other thread (%u missed)",
         twin_missed);
}

static void
p10b_run(struct p5_ctx *c, struct mm_gpu *gpu)
{
   void *smem = mmap(NULL, P6_BUFFER, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
   void *imem = mmap(NULL, P10_BUFFER, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
   CHECK(smem != MAP_FAILED && imem != MAP_FAILED, "P10b: the buffers' memory");
   if (smem == MAP_FAILED || imem == MAP_FAILED)
      return;
   const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
   memcpy(smem, quad, sizeof(quad));
   for (unsigned i = 0; i < P10_QUADS; i++) {
      const float x = -1 + (i % 4) * 0.5f, y = -1 + (i / 4) * 0.5f;
      const float q[16] = {x, y, 0, 0, x + 0.5f, y, 1, 0, x, y + 0.5f, 0, 1, x + 0.5f, y + 0.5f, 1, 1};
      memcpy((char *)smem + P6_VERTS + 64 * i, q, sizeof(q));
   }
   for (unsigned i = 0; i < (P6_BUFFER - P6_UNIFORMS) / 4; i++)
      ((float *)((char *)smem + P6_UNIFORMS))[i] = 0.5f;
   memset(imem, 0x80, P10_BUFFER); /* the image, written once */
   NmbBuffer *shared = mmd_buffer_new_no_copy(c->dev, smem, P6_BUFFER, 0);
   NmbBuffer *img = mmd_buffer_new_no_copy(c->dev, imem, P10_BUFFER, 0);
   const struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = P10_W, .height = P10_H, .levels = 1,
                                           .samples = 1, .usage = 1};
   NmbTexture *tex = img ? mmd_texture_new_linear(img, &td, P10_OFFSET, 4096, 0) : NULL;
   CHECK(shared && img && tex, "P10b: the no-copy buffers and the image over one: %s", mmd_last_error());
   if (shared && img && tex) {
      p10b_test(c, shared, tex);
      /* the DRM backend's way, as P6 and P8: the caller names each submission's ranges (off, nothing is handed to
       * ops->sync and every path reads as missed) */
      const bool by_caller = gpu->sync_by_caller;
      gpu->sync_by_caller = true;
      p11_test(c, shared, img, tex, imem);
      gpu->sync_by_caller = by_caller;
   }
   if (tex)
      mmd_texture_release(tex);
   if (img)
      mmd_buffer_release(img);
   if (shared)
      mmd_buffer_release(shared);
   munmap(smem, P6_BUFFER);
   munmap(imem, P10_BUFFER);
}

/* P8: the phones' caches hold fixed_vert_lph_spc already, made before the device extents: such an entry (a vertex
 * function with device buffers) is compiled once more and stored with them, then found bounded. Made here by the twin
 * (mutation 2 stores none). */
static void
p8_cache_one(const char *dir, uint64_t *hits, uint64_t *compiles, bool *known)
{
   NmbDevice *dev = mmd_device_open("fake", dir);
   NmbLibrary *vl = dev ? mmd_library_new(dev, mm_devbuf_vs_bc, mm_devbuf_vs_bc_size, true) : NULL;
   NmbLibrary *fl = dev ? mmd_library_new(dev, mm_devbuf_unused_fs_bc, mm_devbuf_unused_fs_bc_size, true) : NULL;
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_devbuf_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_devbuf_unused_fs") : NULL;
   NmbRenderPipeline *rp = vs && fs ? p8_pipeline(dev, vs, fs) : NULL;
   struct NmbShaderCacheStats st = {0};
   const struct mm_pipeline *p = rp ? mm_objects_pipeline(rp) : NULL;
   *hits = *compiles = 0;
   *known = false;
   if (p && mmd_device_shader_cache_stats(dev, &st)) {
      *hits = st.hits;
      *compiles = st.misses;
      *known = (p->vs.dev_known >> 2) & 1;
   }
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

static void
p8_cache(void)
{
   char dir[] = "/tmp/mm-p8-cache-XXXXXX";
   if (!mkdtemp(dir)) {
      CHECK(false, "P8: a cache directory");
      return;
   }
   uint64_t h0, c0, h1, c1, h2, c2;
   bool k0, k1, k2;
   mm_dev_mutation = 2;
   p8_cache_one(dir, &h0, &c0, &k0);
   mm_dev_mutation = 0;
   p8_cache_one(dir, &h1, &c1, &k1);
   p8_cache_one(dir, &h2, &c2, &k2);
   printf("mali-metal: P8 cache: before the device extents %llu compiled, bounded %d; then %llu found, %llu compiled, "
          "bounded %d; then %llu found, %llu compiled, bounded %d\n", (unsigned long long)c0, k0,
          (unsigned long long)h1, (unsigned long long)c1, k1, (unsigned long long)h2, (unsigned long long)c2, k2);
   CHECK(c0 == 2 && !k0, "P8 twin: entries without the device extents, unbounded (%llu compiled)",
         (unsigned long long)c0);
   /* the vertex function compiled again (the fragment one, with no device buffer read, found as it is) */
   CHECK(h1 == 1 && c1 == 1 && k1, "P8: the vertex function's entry compiled again, once, with them (%llu found, %llu "
         "compiled)", (unsigned long long)h1, (unsigned long long)c1);
   CHECK(h2 == 2 && c2 == 0 && k2, "P8: then both found, bounded from the cache (%llu found, %llu compiled)",
         (unsigned long long)h2, (unsigned long long)c2);
   p7_rm(dir);
}

void
mm_test_p5(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "P5 device: %s", mmd_last_error());
   if (!dev)
      return;
   struct mm_gpu *gpu = mm_objects_gpu(dev);
   p5w.page = (size_t)sysconf(_SC_PAGESIZE);
   p5w.real = gpu->ops;
   p5w.real_impl = gpu->impl;
   gpu->ops = &p5_ops;

   struct p5_ctx c = {.dev = dev};
   NmbLibrary *vl = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tint_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tint_fs") : NULL;
   CHECK(vs && fs, "P5: mm_tint_vs and mm_tint_fs: %s", mmd_last_error());
   const uint16_t quad[6] = {0, 1, 2, 2, 1, 3};
   c.index = mmd_buffer_new(dev, sizeof(quad), 0, quad);
   c.verts = mmd_buffer_new(dev, 64 * 1024, 0, NULL);
   c.uniforms = mmd_buffer_new(dev, 1024 * 1024, 0, NULL); /* Core Animation's megabyte of uniforms */
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 256, .height = 256, .levels = 1, .samples = 1,
                                     .usage = 5};
   c.target = mmd_texture_new(dev, &td);
   td.usage = 1;
   td.width = td.height = 64;
   c.tex = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   c.sampler = mmd_sampler_new(dev, &sd);
   if (c.verts) { /* each quad its 64 bytes of (position, uv): a corner of the target */
      float *v = mmd_buffer_contents(c.verts);
      for (unsigned i = 0; i < P5_DRAWS; i++) {
         const float x = -1 + (i % 8) * 0.25f, y = -1 + (i / 8) * 0.25f;
         const float q[16] = {x, y, 0, 0, x + 0.25f, y, 1, 0, x, y + 0.25f, 0, 1, x + 0.25f, y + 0.25f, 1, 1};
         memcpy(v + 16 * i, q, sizeof(q));
      }
   }
   if (c.uniforms) {
      float *u = mmd_buffer_contents(c.uniforms);
      for (unsigned i = 0; i < 1024 * 1024 / 4; i++)
         u[i] = 0.5f;
   }
   c.rp = vs && fs ? p5_pipeline(dev, vs, fs) : NULL;
   CHECK(c.index && c.verts && c.uniforms && c.target && c.tex && c.sampler && c.rp, "P5: the frame's objects: %s",
         mmd_last_error());
   if (!(c.index && c.verts && c.uniforms && c.target && c.tex && c.sampler && c.rp))
      goto out;

   struct p5_frame warm, fixed, twin;
   p5_flick_pass(&c, false, &warm); /* the pass buffers made once */
   p5_flick_pass(&c, false, &fixed);
   p5_report("timed", &fixed, false);

   /* The ceilings, a draw: the two blocks the functions read (8 + 16 bytes) out of the uniform ring, nothing
    * unbounded; the pass memory a draw writes (jobs, records, varyings, two 16-byte constant copies). */
   const double n = fixed.draws ? fixed.draws : 1;
   CHECK(fixed.draws == P5_DRAWS && fixed.decoded, "P5: %u of %u draws, decoded clean", fixed.draws, P5_DRAWS);
   CHECK(fixed.st.ubo_copies == 2ull * fixed.draws && fixed.st.buffer_read_bytes == 24ull * fixed.draws &&
            !fixed.st.ubo_unbounded,
         "P5: each draw copies its two uniform blocks, 8 + 16 bytes, out of the ring (copies %llu, %llu bytes, %llu "
         "unbounded)", (unsigned long long)fixed.st.ubo_copies, (unsigned long long)fixed.st.buffer_read_bytes,
         (unsigned long long)fixed.st.ubo_unbounded);
   CHECK(fixed.st.pass_bytes / n <= 2048, "P5: a draw writes at most 2 KiB of pass memory (%.0f B)",
         fixed.st.pass_bytes / n);
   /* P6: the pass's buffer came from the cache (the warm pass's): zeroed as far as it was handed out, not whole */
   /* (handed out plus the records' alignment and 128 bytes a buffer: well under a whole 64 KiB buffer a pass) */
   CHECK(fixed.st.pass_zeroed <= fixed.st.pass_bytes * 5 / 4 + 4096, "P6: pass memory zeroed only as handed out (%llu bytes "
         "zeroed, %llu handed out)", (unsigned long long)fixed.st.pass_zeroed, (unsigned long long)fixed.st.pass_bytes);

   /* P6: a small pass (4 draws, as most of Core Animation's are) from a recycled 64 KiB buffer: zeroed as far as it
    * is handed out; its twin (mm_zero_mutation) zeroes the whole buffer, as before */
   {
      struct p5_frame small, small_twin;
      p5_ndraws = 4;
      p5_flick_pass(&c, false, &small);
      p5_report("small pass", &small, false);
      mm_zero_mutation = 1;
      p5_flick_pass(&c, false, &small_twin);
      mm_zero_mutation = 0;
      p5_report("small pass, twin: buffer zeroed whole", &small_twin, false);
      p5_ndraws = P5_DRAWS;
      CHECK(small.draws == 4 && small.st.pass_zeroed <= small.st.pass_bytes * 5 / 4 + 4096,
            "P6: a 4-draw pass zeroes what it uses (%llu bytes zeroed, %llu handed out)",
            (unsigned long long)small.st.pass_zeroed, (unsigned long long)small.st.pass_bytes);
      CHECK(small_twin.st.pass_zeroed >= 64 * 1024, "P6 twin: the whole buffer zeroed (%llu bytes)",
            (unsigned long long)small_twin.st.pass_zeroed);
   }

#if !P5_TSAN
   struct sigaction sa = {0}, old_segv, old_bus;
   sa.sa_sigaction = p5_fault;
   sa.sa_flags = SA_SIGINFO | SA_NODEFER;
   sigemptyset(&sa.sa_mask);
   sigaction(SIGSEGV, &sa, &old_segv);
   sigaction(SIGBUS, &sa, &old_bus);
   struct p5_frame watched;
   p5_flick_pass(&c, true, &watched);
   p5_report("watched", &watched, true);
   const double wn = watched.draws ? watched.draws : 1;
   p5w.kinds_known = watched.unknown == 0;
   if (p5w.kinds_known) {
      CHECK(watched.pass_reads == 0, "P5: no draw reads pass memory (%u pages read, the first at %p)",
            watched.pass_reads, (void *)watched.first_pass_read);
      CHECK(watched.pass_writes > 0, "P5: the watch sees the draws write pass memory (%u pages)", watched.pass_writes);
      /* a draw reads the page or two of the uniform ring its blocks are on and one of the index buffer, at most */
      CHECK(watched.max_buffer_reads <= 3, "P5: a draw reads at most 3 pages of buffer memory (the most: %u, %.2f a "
            "draw)", watched.max_buffer_reads, watched.buffer_reads / wn);
   } else {
      printf("mali-metal: P5: this platform's faults do not say read or write: pages counted, kinds not checked\n");
   }
#endif

   /* The twin: air.buffer_size forgotten, the old copy -- the rest of the ring, 64 KiB, a block -- comes back, and
    * every ceiling above is broken by it. */
   mm_ubo_mutation = 1;
   NmbRenderPipeline *keep = c.rp;
   c.rp = p5_pipeline(dev, vs, fs);
   CHECK(c.rp, "P5 twin: the pipeline: %s", mmd_last_error());
   if (c.rp) {
      p5_flick_pass(&c, false, &twin);
      p5_report("twin: no air.buffer_size", &twin, false);
      const double tn = twin.draws ? twin.draws : 1;
      CHECK(twin.st.buffer_read_bytes / tn >= 64.0 * 1024 && twin.st.ubo_unbounded == 2ull * twin.draws &&
               twin.st.pass_bytes / tn > 2048,
            "P5 twin: the old copy breaks the ceilings (%.0f B/draw out of buffers, %llu unbounded, %.0f B/draw of "
            "pass memory)", twin.st.buffer_read_bytes / tn, (unsigned long long)twin.st.ubo_unbounded,
            twin.st.pass_bytes / tn);
#if !P5_TSAN
      if (p5w.kinds_known) {
         struct p5_frame tw;
         p5_flick_pass(&c, true, &tw);
         CHECK(tw.max_buffer_reads > 3, "P5 twin: the watch sees a draw read %u pages of buffer memory",
               tw.max_buffer_reads);
      }
#endif
      mmd_render_pipeline_release(c.rp);
   }
   mm_ubo_mutation = 0;
   c.rp = keep;
   p7_pointer_uniforms(&c);
   p7_cache();
   p6_test(&c, gpu);
   p8_test(&c, gpu);
   p10b_run(&c, gpu);
   p8_cache();
#if !P5_TSAN
   sigaction(SIGSEGV, &old_segv, NULL);
   sigaction(SIGBUS, &old_bus, NULL);
#endif
   (void)warm;
out:
   mmd_render_pipeline_release(c.rp);
   mmd_sampler_release(c.sampler);
   mmd_texture_release(c.tex);
   mmd_texture_release(c.target);
   mmd_buffer_release(c.uniforms);
   mmd_buffer_release(c.verts);
   mmd_buffer_release(c.index);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
   gpu = NULL;
}
