/* SPDX-License-Identifier: MIT */
/*
 * backboardd's heavy frame replayed through the Metal ABI on the fake GPU: one command buffer of the 15 render encoders
 * docs/ios27/GPU-PASSES.md §1 read from the pass log on phone 2 (targets, sizes, formats, attachments, loads and
 * stores, draw counts, what each samples, blending), with our own AIR shaders standing in for CoreAnimation's (the
 * same interface shapes: a textured quad, a function writing colours 0 and 1 like the *S1* pipelines, one reading
 * [[color(1)]] like *_IsrcM1). Every encoder the driver takes is decoded by pandecode from the submission; one it
 * refuses must name the reason, and the set of refusals is the per-frame coverage NATIVE-METAL.md §8.2 states.
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mm_guard.h"
#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif
#ifndef MAX2
#define MAX2(a, b) ((a) > (b) ? (a) : (b))
#endif

enum { FMT_BGRA8 = 80, FMT_RGBA16F = 115, FMT_R32F = 55 };
enum { STAGE_VERTEX = 1, STAGE_FRAGMENT = 2 };
enum { LOAD_DONT_CARE = 0, LOAD_LOAD = 1, LOAD_CLEAR = 2, STORE_DONT_CARE = 0, STORE_STORE = 1 };
enum { PRIM_TRIANGLE_STRIP = 4 };

/* What a pass draws with: a textured quad blended or not, a quad writing colour 0 and colour 1, one reading colour 1. */
enum draw_kind { COPY, OVER, MRT, FETCH };

/* The sampled source of a pass: the drawable, the wallpaper, or the target of an earlier pass (by encoder number). */
enum { SRC_DRAWABLE = -1, SRC_WALLPAPER = -2, SRC_ICONS = -3 };

struct pass {
   const char *name;
   unsigned w, h, levels, level; /* a private target: its size, levels, the level drawn; 0x0: the drawable */
   int target_of;                 /* a later pass drawing into an earlier pass's target (e7-e11): its encoder, or -1 */
   unsigned draws;
   int src;
   enum draw_kind kinds[3]; /* cycled over the draws */
};

/* GPU-PASSES.md §1, a heavy frame: e0-e4 a small blurred element, e5 the wallpaper into the drawable, e6-e11 the
 * glass backdrop (a copy of the drawable, then a downsample into each level of a 5-level target), e12 the page,
 * e13 the dock's backdrop (a copy of the drawable), e14 the dock. e12 and e14 at their measured minimum draws. */
static const struct pass frame[15] = {
   {"e0", 168, 76, 1, 0, -1, 1, SRC_DRAWABLE, {COPY}},
   {"e1", 46, 22, 1, 0, -1, 1, 0, {COPY}},
   {"e2", 60, 36, 1, 0, -1, 2, 1, {COPY}},
   {"e3", 60, 36, 1, 0, -1, 2, 2, {COPY}},
   {"e4", 222, 130, 1, 0, -1, 1, 3, {COPY}},
   {"e5", 0, 0, 0, 0, -1, 3, SRC_WALLPAPER, {COPY, OVER, OVER}},
   {"e6", 414, 404, 1, 0, -1, 1, SRC_DRAWABLE, {COPY}},
   {"e7", 480, 464, 5, 0, -1, 1, 6, {COPY}},
   {"e8", 0, 0, 0, 1, 7, 1, 7, {COPY}},
   {"e9", 0, 0, 0, 2, 7, 1, 7, {COPY}},
   {"e10", 0, 0, 0, 3, 7, 1, 7, {COPY}},
   {"e11", 0, 0, 0, 4, 7, 1, 7, {COPY}},
   {"e12", 0, 0, 0, 0, -1, 51, SRC_ICONS, {OVER, MRT, FETCH}},
   {"e13", 174, 174, 1, 0, -1, 1, SRC_DRAWABLE, {COPY}},
   {"e14", 0, 0, 0, 0, -1, 35, 13, {OVER, MRT, FETCH}},
};

static double
replay_now_us(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1e6 + ts.tv_nsec * 1e-3;
}

static NmbRenderPipeline *
pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs, bool drawable, bool over)
{
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   d->vertex = vs;
   d->fragment = fs;
   d->colors[0] = (struct NmbColorAttachment){.format = FMT_BGRA8, .write_mask = 0xf};
   if (over) /* CoreAnimation's premultiplied over: one, one minus source alpha */
      d->colors[0] = (struct NmbColorAttachment){.format = FMT_BGRA8, .write_mask = 0xf, .blending = 1, .source_rgb = 1,
                                                 .destination_rgb = 5, .source_alpha = 1, .destination_alpha = 5};
   if (drawable) {
      d->colors[1] = (struct NmbColorAttachment){.format = FMT_RGBA16F, .write_mask = 0xf};
      d->colors[2] = (struct NmbColorAttachment){.format = FMT_R32F, .write_mask = 0xf};
   }
   d->vertex_inputs = 1;
   d->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   d->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   d->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, d);
   CHECK(p, "replay pipeline (%s, %s): %s", drawable ? "drawable" : "private", over ? "over" : "opaque", mmd_last_error());
   free(d);
   return p;
}

static void
replay_sleep_ns(uint64_t ns)
{
   if (!ns)
      return;
   struct timespec req = {.tv_sec = (time_t)(ns / 1000000000ull), .tv_nsec = (long)(ns % 1000000000ull)};
   while (nanosleep(&req, &req) != 0)
      ;
}

/* Models the phone's kernel + EL0 costs over fake_gpu's mm_gpu_ops so host replay measures Core Animation's render
 * thread (encode + commit + waitUntilScheduled) and queue worker overlap with real threads:
 *   STARLTE GPU CALLS (N10.2 flicks): create 366 us, close 65 us, submit 7 us/chain, import 1497 us,
 *   DC CIVAC ~10 GB/s + vm_region ~10 us/range, and Mali executes ~450 us/pass (6.75 ms/frame) + 100 us wait wake. */
static struct {
   const struct mm_gpu_ops *real;
   void *real_impl;
   pthread_mutex_t lock;
   uint64_t gpu_free_ns;
   uint64_t finish_ns[256];
   bool scheduled_seen;
   uint64_t submits, waits, creates, closes, imports, sync_calls, sync_bytes;
   uint64_t waits_before_sched;
   double submit_us, wait_us, create_us, sync_us;
} rt_model;

static uint64_t
replay_now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static bool
rt_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   (void)impl;
   pthread_mutex_lock(&rt_model.lock);
   rt_model.creates++;
   rt_model.create_us += 366.0;
   pthread_mutex_unlock(&rt_model.lock);
   return rt_model.real->bo_new(rt_model.real_impl, size, exec, name, out);
}

static bool
rt_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   (void)impl;
   pthread_mutex_lock(&rt_model.lock);
   rt_model.imports++;
   rt_model.create_us += 1497.0;
   pthread_mutex_unlock(&rt_model.lock);
   return rt_model.real->bo_import(rt_model.real_impl, cpu, size, name, out);
}

static void
rt_bo_free(void *impl, struct mm_bo *bo)
{
   (void)impl;
   pthread_mutex_lock(&rt_model.lock);
   rt_model.closes++;
   pthread_mutex_unlock(&rt_model.lock);
   rt_model.real->bo_free(rt_model.real_impl, bo);
}

static bool
rt_submit(void *impl, uint64_t vtc_jc, uint64_t frag_jc, uint64_t *seqno)
{
   (void)impl;
   const bool ok = rt_model.real->submit(rt_model.real_impl, vtc_jc, frag_jc, seqno);
   if (ok) {
      const uint64_t now = replay_now_ns();
      const uint64_t chains = (vtc_jc ? 1u : 0u) + (frag_jc ? 1u : 0u);
      pthread_mutex_lock(&rt_model.lock);
      rt_model.submits += chains;
      rt_model.submit_us += chains * 7.0;
      const uint64_t start = now > rt_model.gpu_free_ns ? now : rt_model.gpu_free_ns;
      rt_model.gpu_free_ns = start + 450000ull; /* ~450 us per pass -> ~6.75 ms heavy frame GPU time */
      rt_model.finish_ns[*seqno & 255u] = rt_model.gpu_free_ns;
      pthread_mutex_unlock(&rt_model.lock);
   }
   return ok;
}

static int
rt_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   (void)impl;
   pthread_mutex_lock(&rt_model.lock);
   const uint64_t done = rt_model.finish_ns[seqno & 255u];
   if (!rt_model.scheduled_seen)
      rt_model.waits_before_sched++;
   rt_model.waits++;
   rt_model.wait_us += 100.0; /* STARLTE GPU CALLS wait kernel overhead */
   pthread_mutex_unlock(&rt_model.lock);
   const uint64_t now = replay_now_ns();
   if (done > now)
      replay_sleep_ns(done - now);
   return rt_model.real->wait(rt_model.real_impl, seqno, timeout_ns);
}

static void
rt_sync(void *impl, const struct mm_range *ranges, unsigned n)
{
   (void)impl;
   uint64_t bytes = 0;
   for (unsigned i = 0; i < n; i++)
      bytes += ranges[i].size;
   pthread_mutex_lock(&rt_model.lock);
   rt_model.sync_calls++;
   rt_model.sync_bytes += bytes;
   rt_model.sync_us += (double)bytes / 10000.0 + (double)n * 10.0; /* DC CIVAC 10 GB/s + vm_region */
   pthread_mutex_unlock(&rt_model.lock);
   if (rt_model.real->sync)
      rt_model.real->sync(rt_model.real_impl, ranges, n);
}

static const struct mm_gpu_ops rt_ops = {
   .bo_new = rt_bo_new,
   .bo_import = rt_bo_import,
   .bo_free = rt_bo_free,
   .submit = rt_submit,
   .wait = rt_wait,
   .sync = rt_sync,
};

static void
rt_on_scheduled(void *ctx)
{
   (void)ctx;
   pthread_mutex_lock(&rt_model.lock);
   rt_model.scheduled_seen = true;
   pthread_mutex_unlock(&rt_model.lock);
}

/* Encodes all 15 passes (103 draws) of frame[0..14] into cb, returning owned private target textures in targets[0..14]. */
struct replay_frame_ctx {
   NmbDevice *dev;
   NmbTexture *drawable, *color1, *color2, *wallpaper, *icons;
   NmbSampler *linear;
   NmbRenderPipeline *pp[2][4];
};

static bool
replay_encode_heavy_frame(const struct replay_frame_ctx *ctx, NmbCommandBuffer *cb, NmbTexture *targets[15],
                          unsigned *encoded_out, unsigned *draws_out, double *draw_us_out, double *end_us_out,
                          char *refused, size_t refused_sz)
{
   const float quad[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   unsigned encoded = 0, draws = 0;
   double draw_us = 0, end_us = 0;
   for (unsigned e = 0; e < ARRAY_SIZE(frame); e++) {
      const struct pass *ps = &frame[e];
      const bool on_drawable = !ps->w && ps->target_of < 0;
      NmbTexture *target = on_drawable ? ctx->drawable : ps->target_of >= 0 ? targets[ps->target_of] : NULL;
      if (!on_drawable && ps->target_of < 0) {
         struct NmbTextureDescriptor pd = {.type = 2, .format = FMT_BGRA8, .width = ps->w, .height = ps->h,
                                           .levels = ps->levels, .samples = 1, .usage = 5, .options = 2 << 4};
         target = targets[e] = mmd_texture_new(ctx->dev, &pd);
         if (!target) {
            if (refused)
               snprintf(refused + strlen(refused), refused_sz - strlen(refused), "%s%s (%s)", *refused ? "; " : "",
                        ps->name, mmd_last_error());
            continue;
         }
      } else if (ps->target_of >= 0) {
         targets[e] = target;
      }
      if (!target) {
         if (refused)
            snprintf(refused + strlen(refused), refused_sz - strlen(refused), "%s%s (its target was refused)",
                     *refused ? "; " : "", ps->name);
         continue;
      }
      struct NmbTextureDescriptor tdesc;
      mmd_texture_describe(target, &tdesc);
      const unsigned w = (unsigned)MAX2(tdesc.width >> ps->level, 1), h = (unsigned)MAX2(tdesc.height >> ps->level, 1);
      struct NmbRenderPassDescriptor rp = {.width = w, .height = h};
      if (on_drawable) {
         rp.colors[0] = (struct NmbPassAttachment){.texture = ctx->drawable, .load = LOAD_LOAD, .store = STORE_STORE};
         rp.colors[1] = (struct NmbPassAttachment){.texture = ctx->color1, .load = LOAD_DONT_CARE, .store = STORE_DONT_CARE};
         rp.colors[2] = (struct NmbPassAttachment){.texture = ctx->color2, .load = LOAD_DONT_CARE, .store = STORE_DONT_CARE};
      } else {
         rp.colors[0] = (struct NmbPassAttachment){.texture = target, .level = ps->level, .load = LOAD_DONT_CARE,
                                                   .store = STORE_STORE};
      }
      NmbEncoder *enc = mmd_render_encoder_new(cb, &rp);
      if (!enc) {
         if (refused)
            snprintf(refused + strlen(refused), refused_sz - strlen(refused), "%s%s (%s)", *refused ? "; " : "",
                     ps->name, mmd_last_error());
         continue;
      }
      NmbTexture *src = ps->src == SRC_DRAWABLE ? ctx->drawable : ps->src == SRC_WALLPAPER ? ctx->wallpaper
                        : ps->src == SRC_ICONS ? ctx->icons : targets[ps->src];
      NmbTexture *level_src = NULL;
      if (ps->target_of >= 0 && src) {
         const uint64_t lv[2] = {ps->level - 1, 1}, sl[2] = {0, 1};
         src = level_src = mmd_texture_new_view(src, FMT_BGRA8, 2, lv, sl, false);
      }
      const double vp[6] = {0, 0, w, h, 0, 1};
      bool ok = src != NULL;
      const double d0 = replay_now_us();
      for (unsigned i = 0; ok && i < ps->draws; i++) {
         const enum draw_kind k = ps->kinds[i % 3] ? ps->kinds[i % 3] : ps->kinds[0];
         ok = mmd_render_set_pipeline(enc, ctx->pp[on_drawable][k]) && mmd_render_set_viewport(enc, vp) &&
              mmd_encoder_set_bytes(enc, STAGE_VERTEX, quad, sizeof(quad), 30);
         if (ok && k != MRT && k != FETCH)
            ok = mmd_encoder_set_texture(enc, STAGE_FRAGMENT, src, 0) &&
                 mmd_encoder_set_sampler(enc, STAGE_FRAGMENT, ctx->linear, 0);
         ok = ok && mmd_render_draw(enc, PRIM_TRIANGLE_STRIP, 0, 4, 1, 0);
         draws += ok;
      }
      draw_us += replay_now_us() - d0;
      mmd_texture_release(level_src);
      if (!ok) {
         if (refused)
            snprintf(refused + strlen(refused), refused_sz - strlen(refused), "%s%s draw (%s)", *refused ? "; " : "",
                     ps->name, mmd_last_error());
         mmd_encoder_discard(enc);
         continue;
      }
      const double e0 = replay_now_us();
      CHECK(mmd_encoder_end(enc), "%s end: %s", ps->name, mmd_last_error());
      end_us += replay_now_us() - e0;
      encoded++;
   }
   if (encoded_out)
      *encoded_out = encoded;
   if (draws_out)
      *draws_out = draws;
   if (draw_us_out)
      *draw_us_out = draw_us;
   if (end_us_out)
      *end_us_out = end_us;
   return encoded == ARRAY_SIZE(frame);
}

/* N12.1's fault (10 December): a stream of heavy frames, several command buffers in flight, under the guard's slow GPU
 * (tests/test_guard.c), the caches held small so that they trim all the time, textures of shifting sizes made and
 * released between frames, half the command buffers released from their completed handlers (Core Animation's way)
 * and half from this thread. No chain may see its memory change or go before it has run. */
struct inflight_frame {
   NmbCommandBuffer *cb;
   NmbTexture *targets[15];
   bool released_by_handler;
};

static unsigned inflight_outstanding, inflight_completed, inflight_errors, inflight_scribble;

static void
inflight_done(void *context)
{
   struct inflight_frame *f = context;
   for (unsigned e = 0; e < ARRAY_SIZE(frame); e++)
      if (f->targets[e] && frame[e].target_of < 0)
         mmd_texture_release(f->targets[e]);
   const int st = mmd_command_buffer_status(f->cb);
   __atomic_fetch_add(&inflight_completed, st == 4, __ATOMIC_SEQ_CST);
   __atomic_fetch_add(&inflight_errors, st == 5, __ATOMIC_SEQ_CST);
   if (f->released_by_handler) {
      mmd_command_buffer_release(f->cb);
      free(f);
   }
   __atomic_fetch_sub(&inflight_outstanding, 1, __ATOMIC_SEQ_CST);
}

static unsigned
inflight_frames(void)
{
   const char *e = getenv("MM_GUARD_FRAMES");
   const long n = e ? strtol(e, NULL, 10) : 0;
   return n > 0 ? (unsigned)n : 300;
}

static void
replay_frames_window(const struct replay_frame_ctx *ctx, uint64_t cache_limit, unsigned frames, unsigned fail_every,
                     unsigned window, const char *what, struct mm_guard_stats *out)
{
   struct mm_gpu *gpu = mm_objects_gpu(ctx->dev);
   mm_objects_bo_cache_limit(ctx->dev, cache_limit);
   mm_guard_install(gpu, 20, 300);
   mm_guard_fail_creates(fail_every, "mm-pass");
   mm_guard_scribble(inflight_scribble);
   NmbQueue *q = mmd_queue_new(ctx->dev);
   enum { MAX_WINDOW = 4 };
   struct inflight_frame *mine[MAX_WINDOW] = {0}; /* the ones this thread releases, by slot */
   const unsigned n = frames ? frames : inflight_frames();
   unsigned encoded_all = 0;
   uint32_t rnd = 777;
   inflight_outstanding = inflight_completed = inflight_errors = 0;
   for (unsigned i = 0; i < n + window; i++) {
      struct inflight_frame **slot = &mine[i % window];
      if (*slot) { /* the frame window before, released here once done */
         CHECK(mmd_command_buffer_wait((*slot)->cb, 20000) == 0, "in-flight frame wait");
         while (__atomic_load_n(&inflight_outstanding, __ATOMIC_SEQ_CST) >= window)
            replay_sleep_ns(50000);
         mmd_command_buffer_release((*slot)->cb);
         free(*slot);
         *slot = NULL;
      }
      if (i >= n)
         continue;
      while (__atomic_load_n(&inflight_outstanding, __ATOMIC_SEQ_CST) >= window)
         replay_sleep_ns(50000);
      /* churn: textures of shifting sizes made and dropped while frames are queued */
      NmbTexture *churn[3] = {0};
      for (unsigned c = 0; c < 3; c++) {
         rnd = rnd * 1103515245u + 12345u;
         struct NmbTextureDescriptor d = {.type = 2, .format = FMT_BGRA8, .width = 16 + (rnd >> 8) % 700,
                                          .height = 8 + (rnd >> 20) % 300, .levels = 1, .samples = 1, .usage = 5};
         churn[c] = mmd_texture_new(ctx->dev, &d);
      }
      struct inflight_frame *f = calloc(1, sizeof(*f));
      f->cb = mmd_command_buffer_new(q);
      f->released_by_handler = i & 1;
      encoded_all += replay_encode_heavy_frame(ctx, f->cb, f->targets, NULL, NULL, NULL, NULL, NULL, 0) || fail_every;
      CHECK(mmd_command_buffer_on_completed(f->cb, inflight_done, f), "on completed: %s", mmd_last_error());
      __atomic_fetch_add(&inflight_outstanding, 1, __ATOMIC_SEQ_CST);
      if (!f->released_by_handler)
         *slot = f;
      CHECK(mmd_command_buffer_commit(f->cb), "commit: %s", mmd_last_error());
      for (unsigned c = 0; c < 3; c++)
         mmd_texture_release(churn[c]);
      if (window == 1) {
         /* Wait past mo_finish_cb's mo_cb_destroy() on the completion thread so every pass buffer is back in the
          * cache before the next frame starts. */
         NmbCommandBuffer *step = mmd_command_buffer_new(q);
         if (!f->released_by_handler) {
            CHECK(mmd_command_buffer_wait(f->cb, 20000) == 0, "sync frame wait");
            mmd_command_buffer_release(f->cb);
            free(f);
            *slot = NULL;
         }
         CHECK(step && mmd_command_buffer_commit(step) && mmd_command_buffer_wait(step, 20000) == 0, "sync step");
         mmd_command_buffer_release(step);
      }
   }
   while (__atomic_load_n(&inflight_outstanding, __ATOMIC_SEQ_CST))
      replay_sleep_ns(50000);
   /* an empty command buffer after them: once it is done and released here, every earlier one is gone (the completion
    * thread ends them in order), so this thread's release is the queue's last and joins its threads before the guard
    * gives the ops back */
   NmbCommandBuffer *fence = mmd_command_buffer_new(q);
   CHECK(fence && mmd_command_buffer_commit(fence) && mmd_command_buffer_wait(fence, 20000) == 0, "in-flight fence");
   mmd_command_buffer_release(fence);
   mmd_queue_release(q);
   mm_guard_stats(out);
   mm_guard_remove();
   mm_objects_bo_cache_limit(ctx->dev, 32ull << 20);
   const unsigned ok = __atomic_load_n(&inflight_completed, __ATOMIC_SEQ_CST);
   const unsigned failed = __atomic_load_n(&inflight_errors, __ATOMIC_SEQ_CST);
   printf("mali-metal: in-flight guard (%s): %u frames (%u completed, %u failed whole), %llu creates refused, %llu submissions (queue up to %llu deep), %llu descriptor ranges "
          "watched, %llu buffers made and %llu freed; freed in flight %llu, rewritten in flight %llu%s%s\n",
          what, n, ok, failed, (unsigned long long)out->failed_creates, (unsigned long long)out->submits,
          (unsigned long long)out->deepest, (unsigned long long)out->ranges,
          (unsigned long long)out->creates, (unsigned long long)out->frees, (unsigned long long)out->freed_in_flight,
          (unsigned long long)out->rewritten_in_flight, out->first[0] ? ": first " : "", out->first);
   if (!fail_every)
      CHECK(ok == n && encoded_all == n, "in-flight frames completed (%u of %u, %u encoded whole)", ok, n, encoded_all);
   else
      CHECK(ok + failed == n, "with refused buffers every frame completes or fails whole (%u + %u of %u)", ok, failed, n);
}

static void
test_replay_inflight(const struct replay_frame_ctx *ctx, uint64_t cache_limit, unsigned frames, unsigned fail_every,
                     const char *what, struct mm_guard_stats *out)
{
   replay_frames_window(ctx, cache_limit, frames, fail_every, 4, what, out);
}


/* P3's leak test: buffers the fake GPU holds now, and their bytes */
static unsigned
replay_live_bos(NmbDevice *dev, uint64_t *bytes)
{
   struct mm_fake_gpu *f = mm_objects_gpu(dev)->impl;
   unsigned n = 0;
   uint64_t b = 0;
   for (unsigned i = 0; i < f->nr_bos; i++)
      if (f->live[i]) {
         n++;
         b += f->bos[i].size;
      }
   if (bytes)
      *bytes = b;
   return n;
}

/* Steady churn holds its memory flat: after a warm-up run the same run again leaves as many buffers, as many bytes, as
 * large a state pool. Twin (mm_cache_mutation 2: passes leak their buffers): the second run's growth is seen. */
static void
test_replay_leaks(const struct replay_frame_ctx *ctx)
{
   struct mm_guard_stats gs;
   struct mm_device *mdev = mm_objects_mm_device(ctx->dev);
   for (unsigned twin = 0; twin < 2; twin++) {
      test_replay_inflight(ctx, 1u << 20, 60, 0, twin ? "leak twin: warm-up" : "leaks: warm-up", &gs);
      uint64_t b0, sb0, sb1, b1;
      unsigned s0, s1;
      const unsigned n0 = replay_live_bos(ctx->dev, &b0);
      mm_device_pool_stats(mdev, &s0, &sb0, NULL, NULL);
      if (twin)
         mm_cache_mutation |= 2;
      test_replay_inflight(ctx, 1u << 20, 60, 0, twin ? "leak twin: again" : "leaks: again", &gs);
      mm_cache_mutation &= ~2u;
      const unsigned n1 = replay_live_bos(ctx->dev, &b1);
      mm_device_pool_stats(mdev, &s1, &sb1, NULL, NULL);
      printf("mali-metal: leaks%s: 60 more frames: buffers %u -> %u (%.1f -> %.1f MiB), state pool %u -> %u buffers\n",
             twin ? " (twin: passes leak)" : "", n0, n1, b0 / 1048576.0, b1 / 1048576.0, s0, s1);
      if (!twin)
         CHECK(n1 <= n0 + 2 && b1 <= b0 + (128u << 10) && s1 == s0,
               "P3: churn holds memory flat (buffers %u -> %u, %llu -> %llu bytes, state pool %u -> %u)", n0, n1,
               (unsigned long long)b0, (unsigned long long)b1, s0, s1);
      else
         CHECK(n1 > n0 + 50, "P3 leak twin: passes that leak are seen (buffers %u -> %u)", n0, n1);
   }
}


/* Wait until the trim thread finishes a trim (not a fixed 400 ms window that can miss under VPS load):
 * `deep` selects trims_deep instead of trims_idle; when `expect_bytes` is true, also waits until trimmed_bytes moves
 * past `bytes0` because mo_trim_thread bumps the counter just before mo_trim_keep updates trimmed_bytes. */
static void
replay_wait_trim(NmbDevice *dev, bool deep, uint64_t count0, uint64_t bytes0, bool expect_bytes)
{
   for (unsigned i = 0; i < 1000; i++) {
      uint64_t idle = 0, bytes = 0;
      mm_objects_trim_stats(dev, &idle, NULL, &bytes);
      const uint64_t count = deep ? mm_objects_trims_deep(dev) : idle;
      if (count > count0 && (!expect_bytes || bytes > bytes0)) {
         if (!expect_bytes)
            replay_sleep_ns(20ull * 1000000ull);
         return;
      }
      replay_sleep_ns(5ull * 1000000ull);
   }
}

/* P3: the caches go back to the kernel after a while without a commit; twin: with the trim off they stay */
static void
test_replay_idle_trim(const struct replay_frame_ctx *ctx)
{
   mm_objects_idle_keep(ctx->dev, 0, 0); /* P3's: all given back (P8's floor: test_replay_idle_keep) */
   for (unsigned twin = 0; twin < 2; twin++) {
      struct mm_guard_stats gs;
      test_replay_inflight(ctx, 4u << 20, 20, 0, twin ? "idle trim twin: frames" : "idle trim: frames", &gs);
      uint64_t idle0 = 0, idle1 = 0, bytes0 = 0, bytes1 = 0;
      mm_objects_trim_stats(ctx->dev, &idle0, NULL, &bytes0);
      struct mm_bo_cache_stats pc0, rc0, pc1, rc1;
      mm_objects_bo_cache_stats(ctx->dev, &pc0);
      mm_objects_res_cache_stats(ctx->dev, &rc0);
      mm_objects_idle_trim_ms(ctx->dev, twin ? 0 : 60);
      if (twin)
         replay_sleep_ns(200ull * 1000000ull);
      else
         replay_wait_trim(ctx->dev, false, idle0, bytes0, true);
      mm_objects_trim_stats(ctx->dev, &idle1, NULL, &bytes1);
      mm_objects_bo_cache_stats(ctx->dev, &pc1);
      mm_objects_res_cache_stats(ctx->dev, &rc1);
      mm_objects_idle_trim_ms(ctx->dev, 0);
      printf("mali-metal: idle trim%s: pass cache %u (%llu bytes) -> %u, resource cache %u (%llu bytes) -> %u, %llu "
             "trims, %llu bytes\n", twin ? " (twin: off)" : "", pc0.count, (unsigned long long)pc0.bytes, pc1.count,
             rc0.count, (unsigned long long)rc0.bytes, rc1.count, (unsigned long long)(idle1 - idle0),
             (unsigned long long)(bytes1 - bytes0));
      if (!twin)
         CHECK(pc0.count > 0 && pc1.count == 0 && rc1.count == 0 && idle1 == idle0 + 1 &&
                  bytes1 - bytes0 == pc0.bytes + rc0.bytes,
               "P3: idle 60 ms: both caches given back once (pass %u -> %u, resource %u -> %u, %llu trims)", pc0.count,
               pc1.count, rc0.count, rc1.count, (unsigned long long)(idle1 - idle0));
      else
         CHECK(pc1.count == pc0.count && idle1 == idle0, "P3 twin: with the trim off the caches stay (%u -> %u)",
               pc0.count, pc1.count);
   }
}

/* P8: memory the GPU reads, written off the encoding thread, ends with a barrier there (P6's fault on phone 2: a job
 * header the GPU read as zeros): a texture's descriptors, an upload into it, a buffer made with bytes, shader code.
 * Twin (mm_write_barrier_mutation 1): none. */
static void
test_replay_write_barriers(const struct replay_frame_ctx *ctx)
{
   for (unsigned twin = 0; twin < 2; twin++) {
      mm_write_barrier_mutation = twin;
      const struct NmbTextureDescriptor td = {.type = 2, .format = FMT_BGRA8, .width = 8, .height = 8, .levels = 1,
                                              .samples = 1, .usage = 5};
      uint32_t px[64] = {0};
      const uint64_t region[6] = {0, 0, 0, 8, 8, 1};
      uint8_t code[64];
      for (unsigned i = 0; i < sizeof(code); i++)
         code[i] = (uint8_t)(i * 7 + twin * 13 + 1);
      const uint64_t n0 = mm_write_barriers;
      NmbTexture *t = mmd_texture_new(ctx->dev, &td);
      const uint64_t n1 = mm_write_barriers;
      const bool replaced = t && mmd_texture_replace(t, region, 0, 0, px, 32, 0, sizeof(px));
      const uint64_t n2 = mm_write_barriers;
      NmbBuffer *b = mmd_buffer_new(ctx->dev, sizeof(px), 0, px);
      const uint64_t n3 = mm_write_barriers;
      const uint64_t gpu = mm_code_upload(mm_objects_mm_device(ctx->dev), code, sizeof(code));
      const uint64_t n4 = mm_write_barriers;
      mm_write_barrier_mutation = 0;
      printf("mali-metal: write barriers%s: texture %llu, upload %llu, buffer with bytes %llu, code %llu\n",
             twin ? " (twin: none)" : "", (unsigned long long)(n1 - n0), (unsigned long long)(n2 - n1),
             (unsigned long long)(n3 - n2), (unsigned long long)(n4 - n3));
      CHECK(t && replaced && b && gpu, "write barriers: the objects (%s)", mmd_last_error());
      if (!twin)
         CHECK(n1 > n0 && n2 > n1 && n3 > n2 && n4 > n3,
               "P8: each writer of GPU-read memory off the encoding thread ends with a barrier (%llu %llu %llu %llu)",
               (unsigned long long)(n1 - n0), (unsigned long long)(n2 - n1), (unsigned long long)(n3 - n2),
               (unsigned long long)(n4 - n3));
      else
         CHECK(n4 == n0, "P8 twin: no barrier is seen (%llu)", (unsigned long long)(n4 - n0));
      if (b)
         mmd_buffer_release(b);
      if (t)
         mmd_texture_release(t);
   }
}

static void
replay_cache_stats(NmbDevice *dev, struct mm_bo_cache_stats *pc, struct mm_bo_cache_stats *rc, uint64_t *idle)
{
   mm_objects_bo_cache_stats(dev, pc);
   mm_objects_res_cache_stats(dev, rc);
   mm_objects_trim_stats(dev, idle, NULL, NULL);
}

/* P8: an idle trim keeps the next wake's working set (a close after an app sat still for 3 s made its 100 to 300 pass
 * and texture buffers again): the same frames after it make no kernel buffer. Twin (mm_idle_keep_mutation 1: P3's
 * trim, all given back): they make them again. Then a floor smaller than the cache: what stays is within it. */
static void
test_replay_idle_keep(const struct replay_frame_ctx *ctx)
{
   for (unsigned twin = 0; twin < 2; twin++) {
      struct mm_guard_stats gs;
      struct mm_bo_cache_stats pb, rb, pc0, rc0, pc1, rc1, pc2, rc2, pc3, rc3;
      uint64_t idle0 = 0, idle1 = 0, idle2 = 0, bytes0 = 0;
      mm_objects_trim(ctx->dev, "before idle keep");
      mm_objects_idle_keep(ctx->dev, 64ull << 20, 64ull << 20);
      /* One frame at a time (window = 1): each frame releases all pass buffers before the next begins, so the
       * working-set size does not depend on completion-thread scheduling against an async window. */
      replay_frames_window(ctx, 4u << 20, 20, 0, 1, twin ? "idle keep twin: warm-up" : "idle keep: warm-up", &gs);
      /* the same frames again with no trim: what they make warm (the churn's random texture sizes miss the
       * resource cache by design) */
      replay_cache_stats(ctx->dev, &pb, &rb, &idle0);
      replay_frames_window(ctx, 4u << 20, 20, 0, 1, twin ? "idle keep twin: warm" : "idle keep: warm", &gs);
      replay_cache_stats(ctx->dev, &pc0, &rc0, &idle0);
      const uint64_t base_p = pc0.creates - pb.creates, base_r = rc0.creates - rb.creates;
      /* and 8 textures of one size, made together and dropped: the resource cache's newest (they move what the
       * churn finds by up to 8) */
      NmbTexture *t8[8];
      const struct NmbTextureDescriptor td = {.type = 2, .format = FMT_BGRA8, .width = 256, .height = 256, .levels = 1,
                                              .samples = 1, .usage = 5};
      for (unsigned i = 0; i < 8; i++)
         t8[i] = mmd_texture_new(ctx->dev, &td);
      for (unsigned i = 0; i < 8; i++)
         mmd_texture_release(t8[i]);
      replay_cache_stats(ctx->dev, &pc0, &rc0, &idle0);
      mm_objects_trim_stats(ctx->dev, NULL, NULL, &bytes0);
      if (twin)
         mm_idle_keep_mutation = 1;
      mm_objects_idle_trim_ms(ctx->dev, 60);
      replay_wait_trim(ctx->dev, false, idle0, bytes0, twin != 0);
      mm_objects_idle_trim_ms(ctx->dev, 0);
      mm_idle_keep_mutation = 0;
      replay_cache_stats(ctx->dev, &pc1, &rc1, &idle1);
      for (unsigned i = 0; i < 8; i++)
         t8[i] = mmd_texture_new(ctx->dev, &td);
      for (unsigned i = 0; i < 8; i++)
         mmd_texture_release(t8[i]);
      replay_cache_stats(ctx->dev, &pc2, &rc2, &idle2);
      const uint64_t tex_made = rc2.creates - rc1.creates;
      replay_frames_window(ctx, 4u << 20, 20, 0, 1, twin ? "idle keep twin: the wake" : "idle keep: the wake", &gs);
      replay_cache_stats(ctx->dev, &pc3, &rc3, &idle2);
      const uint64_t wake_p = pc3.creates - pc2.creates, wake_r = rc3.creates - rc2.creates;
      printf("mali-metal: idle keep%s: pass cache %u (%.1f MiB) -> %u after the trim, resource cache %u (%.1f MiB) -> %u; "
             "8 textures again made %llu; the wake's 20 frames made pass %llu, resource %llu (warm with no trim: %llu, "
             "%llu)\n",
             twin ? " (twin: all given back)" : "", pc0.count, (double)pc0.bytes / 1048576.0, pc1.count, rc0.count,
             (double)rc0.bytes / 1048576.0, rc1.count, (unsigned long long)tex_made, (unsigned long long)wake_p,
             (unsigned long long)wake_r, (unsigned long long)base_p, (unsigned long long)base_r);
      if (!twin)
         CHECK(idle1 == idle0 + 1 && pc0.count > 0 && pc1.count == pc0.count && rc1.count == rc0.count &&
                  tex_made == 0 && base_p == 0 && wake_p == 0,
               "P8: an idle trim keeps the working set: idle %llu -> %llu, pass %u -> %u, res %u -> %u, textures %llu, "
               "base_pass %llu, wake_pass %llu, resource %llu of %llu",
               (unsigned long long)idle0, (unsigned long long)idle1, pc0.count, pc1.count, rc0.count, rc1.count,
               (unsigned long long)tex_made, (unsigned long long)base_p, (unsigned long long)wake_p,
               (unsigned long long)wake_r, (unsigned long long)base_r);
      else
         CHECK(idle1 == idle0 + 1 && pc1.count == 0 && rc1.count == 0 && tex_made == 8 && wake_p >= pc0.count / 2 &&
                  wake_p > base_p,
               "P8 twin: all given back: idle %llu -> %llu, pass %u -> %u, res %u -> %u, textures %llu, base_pass %llu, "
               "wake_pass %llu",
               (unsigned long long)idle0, (unsigned long long)idle1, pc0.count, pc1.count, rc0.count, rc1.count,
               (unsigned long long)tex_made, (unsigned long long)base_p, (unsigned long long)wake_p);
   }
   /* a floor smaller than the cache: the oldest go, what stays is within the floor and not nothing */
   {
      struct mm_guard_stats gs;
      struct mm_bo_cache_stats pc0, rc0, pc1, rc1;
      uint64_t idle0 = 0, idle1 = 0, bytes0 = 0;
      replay_frames_window(ctx, 4u << 20, 20, 0, 1, "idle keep floor: frames", &gs);
      replay_cache_stats(ctx->dev, &pc0, &rc0, &idle0);
      mm_objects_trim_stats(ctx->dev, NULL, NULL, &bytes0);
      const uint64_t floor = pc0.bytes / 2;
      mm_objects_idle_keep(ctx->dev, floor, 0);
      mm_objects_idle_trim_ms(ctx->dev, 60);
      replay_wait_trim(ctx->dev, false, idle0, bytes0, true);
      mm_objects_idle_trim_ms(ctx->dev, 0);
      replay_cache_stats(ctx->dev, &pc1, &rc1, &idle1);
      printf("mali-metal: idle keep floor %.2f MiB: pass cache %.2f -> %.2f MiB (%u -> %u), resource cache %u -> %u\n",
             (double)floor / 1048576.0, (double)pc0.bytes / 1048576.0, (double)pc1.bytes / 1048576.0, pc0.count,
             pc1.count, rc0.count, rc1.count);
      CHECK(idle1 == idle0 + 1 && pc1.bytes <= floor && pc1.count > 0 && pc1.count < pc0.count && rc1.count == 0,
            "P8: a floor keeps the newest within it (%llu of %llu bytes, floor %llu)", (unsigned long long)pc1.bytes,
            (unsigned long long)pc0.bytes, (unsigned long long)floor);
   }
   mm_objects_idle_keep(ctx->dev, MM_IDLE_KEEP_PASS_DEFAULT, MM_IDLE_KEEP_RES_DEFAULT);
}

/* P9: a close after a few seconds' sit made 50 to 80 textures again (P8's idle trim kept 8 MiB of a 31 MiB resource
 * cache). With the default floors, 24 MiB of textures of one size, made and dropped, are all found again after the
 * idle trim; the deep trim, later, takes the cache down to its floor. Twin (mm_idle_keep_mutation 2: the idle trim
 * keeps the deep floors, P8's): most are made again. */
static void
replay_textures_24(const struct replay_frame_ctx *ctx)
{
   NmbTexture *t[24];
   const struct NmbTextureDescriptor td = {.type = 2, .format = FMT_BGRA8, .width = 512, .height = 512, .levels = 1,
                                           .samples = 1, .usage = 5};
   for (unsigned i = 0; i < 24; i++)
      t[i] = mmd_texture_new(ctx->dev, &td);
   for (unsigned i = 0; i < 24; i++)
      mmd_texture_release(t[i]);
}

static void
test_replay_idle_deep(const struct replay_frame_ctx *ctx)
{
   for (unsigned twin = 0; twin < 2; twin++) {
      struct mm_bo_cache_stats pc0, rc0, pc1, rc1, pc2, rc2, pc3, rc3, pc4, rc4;
      uint64_t idle0 = 0, idle1 = 0, idle2 = 0, bytes0 = 0, bytes1 = 0;
      mm_objects_idle_keep(ctx->dev, MM_IDLE_KEEP_PASS_DEFAULT, MM_IDLE_KEEP_RES_DEFAULT);
      mm_objects_idle_deep(ctx->dev, 0, MM_IDLE_DEEP_KEEP_PASS_DEFAULT, MM_IDLE_DEEP_KEEP_RES_DEFAULT);
      /* a commit: the trims since the last one are done, the next counts from here */
      struct mm_guard_stats gs;
      test_replay_inflight(ctx, 4u << 20, 2, 0, twin ? "idle deep twin: frames" : "idle deep: frames", &gs);
      replay_textures_24(ctx);
      replay_textures_24(ctx); /* the second finds the first's */
      replay_cache_stats(ctx->dev, &pc0, &rc0, &idle0);
      mm_objects_trim_stats(ctx->dev, NULL, NULL, &bytes0);
      if (twin)
         mm_idle_keep_mutation = 2;
      mm_objects_idle_trim_ms(ctx->dev, 60);
      replay_wait_trim(ctx->dev, false, idle0, bytes0, twin != 0);
      mm_objects_idle_trim_ms(ctx->dev, 0);
      mm_idle_keep_mutation = 0;
      replay_cache_stats(ctx->dev, &pc1, &rc1, &idle1);
      replay_textures_24(ctx);
      replay_cache_stats(ctx->dev, &pc2, &rc2, &idle1);
      const uint64_t made = rc2.creates - rc1.creates;
      printf("mali-metal: idle deep%s: resource cache %u (%.1f MiB) -> %u (%.1f MiB) after the idle trim; 24 textures "
             "of 1 MiB again made %llu\n",
             twin ? " (twin: P8's floor at the idle trim)" : "", rc0.count, (double)rc0.bytes / 1048576.0, rc1.count,
             (double)rc1.bytes / 1048576.0, (unsigned long long)made);
      if (twin) {
         CHECK(idle1 == idle0 + 1 && rc1.bytes <= MM_IDLE_DEEP_KEEP_RES_DEFAULT && made >= 16,
               "P9 twin: an 8 MiB floor at the idle trim, the textures made again (%llu of 24)",
               (unsigned long long)made);
         continue;
      }
      CHECK(idle1 == idle0 + 1 && rc0.bytes >= (24ull << 20) && rc1.bytes == rc0.bytes && made == 0,
            "P9: the idle trim keeps a close's worth of textures (%.1f of %.1f MiB kept, %llu of 24 made again)",
            (double)rc1.bytes / 1048576.0, (double)rc0.bytes / 1048576.0, (unsigned long long)made);
      /* the deep trim, after the longer sit: down to its floor, newest first */
      const uint64_t deep0 = mm_objects_trims_deep(ctx->dev);
      mm_objects_trim_stats(ctx->dev, NULL, NULL, &bytes1);
      mm_objects_idle_deep(ctx->dev, 200, MM_IDLE_DEEP_KEEP_PASS_DEFAULT, MM_IDLE_DEEP_KEEP_RES_DEFAULT);
      mm_objects_idle_trim_ms(ctx->dev, 60);
      replay_wait_trim(ctx->dev, true, deep0, bytes1, true);
      mm_objects_idle_trim_ms(ctx->dev, 0);
      const uint64_t deep1 = mm_objects_trims_deep(ctx->dev);
      replay_cache_stats(ctx->dev, &pc3, &rc3, &idle2);
      replay_textures_24(ctx);
      replay_cache_stats(ctx->dev, &pc4, &rc4, &idle2);
      const uint64_t made_deep = rc4.creates - rc3.creates;
      printf("mali-metal: idle deep: after the deep trim resource cache %u (%.1f MiB), pass cache %.1f MiB; 24 textures "
             "again made %llu\n",
             rc3.count, (double)rc3.bytes / 1048576.0, (double)pc3.bytes / 1048576.0, (unsigned long long)made_deep);
      CHECK(deep1 == deep0 + 1 && rc3.bytes <= MM_IDLE_DEEP_KEEP_RES_DEFAULT && rc3.count > 0 &&
               pc3.bytes <= MM_IDLE_DEEP_KEEP_PASS_DEFAULT && made_deep >= 16,
            "P9: the deep trim takes the resource cache to its floor (%.1f MiB, %llu of 24 made again)",
            (double)rc3.bytes / 1048576.0, (unsigned long long)made_deep);
   }
   mm_objects_idle_deep(ctx->dev, MM_IDLE_DEEP_MS_DEFAULT, MM_IDLE_DEEP_KEEP_PASS_DEFAULT, MM_IDLE_DEEP_KEEP_RES_DEFAULT);
}


/* P3: a texture's descriptors (its payload, in the device's state pool) go back with it: 4000 textures made and
 * dropped grow the state pool by nothing. Twin (mm_cache_mutation 4: payloads not reused): it grows. */
static void
test_replay_payloads(const struct replay_frame_ctx *ctx)
{
   struct mm_device *mdev = mm_objects_mm_device(ctx->dev);
   for (unsigned twin = 0; twin < 2; twin++) {
      if (twin)
         mm_cache_mutation |= 4;
      uint64_t b0, b1, r0, r1;
      unsigned s0, s1;
      mm_device_pool_stats(mdev, &s0, &b0, NULL, NULL);
      mm_device_payload_stats(mdev, NULL, &r0);
      uint32_t rnd = 99;
      for (unsigned i = 0; i < 4000; i++) {
         rnd = rnd * 1103515245u + 12345u;
         struct NmbTextureDescriptor d = {.type = 2, .format = FMT_BGRA8, .width = 16 + (rnd >> 8) % 64,
                                          .height = 8 + (rnd >> 20) % 64, .levels = 1 + (rnd >> 28) % 3, .samples = 1,
                                          .usage = 5};
         NmbTexture *t = mmd_texture_new(ctx->dev, &d);
         mmd_texture_release(t);
      }
      mm_cache_mutation &= ~4u;
      mm_device_pool_stats(mdev, &s1, &b1, NULL, NULL);
      mm_device_payload_stats(mdev, NULL, &r1);
      printf("mali-metal: texture payloads%s: 4000 textures: state pool %u -> %u buffers, %llu reused\n",
             twin ? " (twin: not reused)" : "", s0, s1, (unsigned long long)(r1 - r0));
      if (!twin)
         CHECK(s1 == s0 && r1 - r0 >= 3990, "P3: textures made and dropped leave the state pool as it was (%u -> %u, "
               "%llu reused)", s0, s1, (unsigned long long)(r1 - r0));
      else
         CHECK(s1 > s0, "P3 twin: payloads not reused grow the state pool (%u -> %u)", s0, s1);
   }
}

/* Renders one heavy frame (`frame[0..14]`) through the Metal ABI and measures encode, scheduled, and complete times. */
static void
test_replay_pacing(const struct replay_frame_ctx *ctx)
{
   struct mm_gpu *gpu = mm_objects_gpu(ctx->dev);
   memset(&rt_model, 0, sizeof(rt_model));
   pthread_mutex_init(&rt_model.lock, NULL);
   rt_model.real = gpu->ops;
   rt_model.real_impl = gpu->impl;
   gpu->ops = &rt_ops;
   gpu->sync_by_caller = true;

   NmbQueue *q = mmd_queue_new(ctx->dev);
   double sched_wall_ms = 0, render_wall_ms = 0, phone_render_ms = 0;
   uint64_t frame_submits = 0, frame_waits = 0, frame_waits_sched = 0, frame_creates = 0;
   uint64_t frame_syncs = 0, frame_syncs_total = 0, frame_sync_bytes = 0;
   uint64_t z0[3] = {0}, z1[3] = {0}, frame_zeroed = 0, frame_zero_bytes = 0, frame_overwritten = 0;
   struct mm_bo_cache_stats rc0 = {0}, rc1 = {0};
   /* Frame 0 warms pass descriptor caches; N13: the drawable (an IOSurface) is invalidated after the first 4 frames
    * that write it (a CPU reader elsewhere), so frame 4 measures the steady state; frame 1 says what an early one pays */
   uint64_t early_syncs_total = 0;
   for (unsigned fr = 0; fr < 5; fr++) {
      pthread_mutex_lock(&rt_model.lock);
      rt_model.submits = rt_model.waits = rt_model.waits_before_sched = 0;
      rt_model.creates = rt_model.closes = rt_model.imports = 0;
      rt_model.sync_calls = rt_model.sync_bytes = 0;
      rt_model.submit_us = rt_model.wait_us = rt_model.create_us = rt_model.sync_us = 0;
      rt_model.scheduled_seen = false;
      pthread_mutex_unlock(&rt_model.lock);

      mm_objects_texture_zero_stats(ctx->dev, &z0[0], &z0[1], &z0[2]);
      mm_objects_res_cache_stats(ctx->dev, &rc0);
      const double t_frame0 = replay_now_us();
      NmbTexture *targets[15] = {0};
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      replay_encode_heavy_frame(ctx, cb, targets, NULL, NULL, NULL, NULL, NULL, 0);
      const double t_commit0 = replay_now_us();
      CHECK(mmd_command_buffer_on_scheduled(cb, rt_on_scheduled, NULL), "scheduled hook");
      CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait_scheduled(cb), "commitAndWaitUntilSubmitted");
      const double t_sched = replay_now_us();
      pthread_mutex_lock(&rt_model.lock);
      const uint64_t waits_pre = rt_model.waits_before_sched;
      const uint64_t submits_pre = rt_model.submits;
      const uint64_t syncs_pre = rt_model.sync_calls;
      const uint64_t sync_bytes_pre = rt_model.sync_bytes;
      const double submit_us_pre = rt_model.submit_us;
      const double create_us_pre = rt_model.create_us;
      const double sync_us_pre = rt_model.sync_us;
      pthread_mutex_unlock(&rt_model.lock);
      CHECK(mmd_command_buffer_wait(cb, 5000) == 0 && mmd_command_buffer_status(cb) == 4, "pacing wait");
      if (fr == 1)
         early_syncs_total = rt_model.sync_calls;
      if (fr == 4) {
         sched_wall_ms = (t_sched - t_commit0) / 1000.0;
         render_wall_ms = (t_sched - t_frame0) / 1000.0;
         const double encode_ms = (t_commit0 - t_frame0) / 1000.0;
         const double wait_gpu_pre_ms = waits_pre ? (double)waits_pre * 0.55 : 0.0; /* 450 us GPU + 100 us wait */
         phone_render_ms = encode_ms + (create_us_pre + submit_us_pre + sync_us_pre) / 1000.0 + wait_gpu_pre_ms;
         frame_submits = submits_pre;
         frame_waits = rt_model.waits;
         frame_waits_sched = waits_pre;
         frame_creates = rt_model.creates;
         frame_syncs = syncs_pre;
         frame_syncs_total = rt_model.sync_calls;
         frame_sync_bytes = sync_bytes_pre;
      }
      mmd_command_buffer_release(cb);
      for (unsigned e = 0; e < ARRAY_SIZE(frame); e++) {
         if (targets[e] && frame[e].target_of < 0)
            mmd_texture_release(targets[e]);
      }
      if (fr == 4) {
         mm_objects_texture_zero_stats(ctx->dev, &z1[0], &z1[1], &z1[2]);
         mm_objects_res_cache_stats(ctx->dev, &rc1);
         frame_zeroed = z1[0] - z0[0];
         frame_zero_bytes = z1[1] - z0[1];
         frame_overwritten = z1[2] - z0[2];
      }
   }
   printf("mali-metal: replay drawable invalidate after the wait: frame 1 %llu sync calls, frame 4 %llu\n",
          (unsigned long long)early_syncs_total, (unsigned long long)frame_syncs_total);
   CHECK(early_syncs_total == 1, "an early frame invalidates the drawable it wrote once (%llu)",
         (unsigned long long)early_syncs_total);
   /* N13: frame 4's private targets are frame 3's recycled memory; every level is stored whole before it is sampled,
    * so none of it is zeroed */
   printf("mali-metal: replay recycled targets (frame 4): %llu reused, %llu levels overwritten, %llu zeroed (%llu KiB)\n",
          (unsigned long long)(rc1.reuses - rc0.reuses), (unsigned long long)frame_overwritten,
          (unsigned long long)frame_zeroed, (unsigned long long)(frame_zero_bytes / 1024));
   CHECK(rc1.reuses > rc0.reuses && frame_overwritten > 0 && frame_zeroed == 0 && frame_zero_bytes == 0,
         "steady state: recycled targets reused (%llu) and overwritten (%llu levels), nothing zeroed (%llu, %llu B)",
         (unsigned long long)(rc1.reuses - rc0.reuses), (unsigned long long)frame_overwritten,
         (unsigned long long)frame_zeroed, (unsigned long long)frame_zero_bytes);
   printf("mali-metal: replay pacing (frame 4, warm cache): render=%.2f ms (commit+waitScheduled=%.2f ms, phone-modeled=%.2f ms), "
          "submits=%llu waits=%llu (before sched=%llu) creates=%llu syncs=%llu (%llu KiB pre-sched, %llu total)\n",
          render_wall_ms, sched_wall_ms, phone_render_ms,
          (unsigned long long)frame_submits, (unsigned long long)frame_waits,
          (unsigned long long)frame_waits_sched, (unsigned long long)frame_creates,
          (unsigned long long)frame_syncs, (unsigned long long)(frame_sync_bytes / 1024),
          (unsigned long long)frame_syncs_total);
   CHECK(frame_waits_sched == 0 && frame_waits == 1 && frame_submits == 30 &&
            frame_creates == 0 && frame_syncs == 0 && frame_syncs_total == 0 && frame_sync_bytes == 0,
         "heavy frame chains 15 passes (30 submits, 1 wait off sched, 0 warm creates, 0 warm syncs): %llu submits, %llu waits (%llu sched), %llu creates, %llu/%llu syncs",
         (unsigned long long)frame_submits, (unsigned long long)frame_waits, (unsigned long long)frame_waits_sched,
         (unsigned long long)frame_creates, (unsigned long long)frame_syncs, (unsigned long long)frame_syncs_total);

   mmd_queue_release(q);
   gpu->ops = rt_model.real;
   gpu->impl = rt_model.real_impl;
   pthread_mutex_destroy(&rt_model.lock);
}

/* Models phone-realistic churn that test_replay_pacing misses:
 *   1. Two pipelined frames in flight (frame N+1 encodes before frame N completes/releases pass & target BOs).
 *   2. Per-frame IOSurface import/release (swapchain drawable + 3 app-layer IOSurfaces imported via no-copy and
 *      released on completion, matching NativeBridgeMetalFrontend's strongToWeak gSurfaceImports + drm_bo_free).
 *   3. Per-frame transient staging/uniform buffers (mmd_buffer_new + release, hitting res_cache in steady state). */
static void
test_replay_phone_churn(const struct replay_frame_ctx *base_ctx)
{
   struct mm_gpu *gpu = mm_objects_gpu(base_ctx->dev);
   memset(&rt_model, 0, sizeof(rt_model));
   pthread_mutex_init(&rt_model.lock, NULL);
   rt_model.real = gpu->ops;
   rt_model.real_impl = gpu->impl;
   gpu->ops = &rt_ops;
   gpu->sync_by_caller = true;

   const unsigned DW = 828, DH = 1702;
   const uint64_t row = mmd_device_linear_bytes_per_row(base_ctx->dev, FMT_BGRA8, DW);
   const size_t surf_sz = (size_t)((row * DH + 16383) & ~16383ull);
   const uint64_t lrow = mmd_device_linear_bytes_per_row(base_ctx->dev, FMT_BGRA8, 512);
   const size_t layer_sz = (size_t)((lrow * 512 + 16383) & ~16383ull);
   void *swap_mem[3] = {0}, *layer_mem[3] = {0};
   for (unsigned i = 0; i < 3; i++) {
      CHECK(posix_memalign(&swap_mem[i], 16384, surf_sz) == 0, "churn swap %u", i);
      CHECK(posix_memalign(&layer_mem[i], 16384, layer_sz) == 0, "churn layer %u", i);
   }

   NmbQueue *q = mmd_queue_new(base_ctx->dev);
   struct inflight {
      NmbCommandBuffer *cb;
      NmbTexture *targets[15];
      NmbBuffer *sbuf, *lbuf[3], *ubuf;
      NmbTexture *drawable, *ltex[3];
   } slot[2] = {{0}};

   uint64_t steady_creates = 0, steady_closes = 0, steady_imports = 0;
   double steady_create_ms = 0;
   /* 4 frames: frames 0-1 warm the 2-deep pipeline caches; frame 3 measures steady-state pipelined churn. */
   for (unsigned fr = 0; fr < 4; fr++) {
      struct inflight *cur = &slot[fr & 1];
      if (fr == 3) {
         pthread_mutex_lock(&rt_model.lock);
         rt_model.creates = rt_model.closes = rt_model.imports = 0;
         rt_model.create_us = 0;
         pthread_mutex_unlock(&rt_model.lock);
      }
      if (cur->cb) {
         CHECK(mmd_command_buffer_wait(cur->cb, 5000) == 0 && mmd_command_buffer_status(cur->cb) == 4,
               "churn frame %u wait", fr - 2);
         mmd_command_buffer_release(cur->cb);
         for (unsigned e = 0; e < ARRAY_SIZE(frame); e++)
            if (cur->targets[e] && frame[e].target_of < 0)
               mmd_texture_release(cur->targets[e]);
         for (unsigned l = 0; l < 3; l++) {
            mmd_texture_release(cur->ltex[l]);
            mmd_buffer_release(cur->lbuf[l]);
         }
         mmd_texture_release(cur->drawable);
         mmd_buffer_release(cur->sbuf);
         mmd_buffer_release(cur->ubuf);
         memset(cur, 0, sizeof(*cur));
      }
      struct NmbTextureDescriptor td = {.type = 2, .format = FMT_BGRA8, .width = DW, .height = DH, .levels = 1,
                                        .samples = 1, .usage = 5};
      const struct NmbSurfacePlane plane = {.offset = 0, .bytes_per_row = row};
      cur->sbuf = mmd_buffer_new_no_copy(base_ctx->dev, swap_mem[fr % 3], surf_sz, 0);
      cur->drawable = cur->sbuf ? mmd_texture_new_iosurface(cur->sbuf, &td, &plane) : NULL;
      struct NmbTextureDescriptor ld = {.type = 2, .format = FMT_BGRA8, .width = 512, .height = 512, .levels = 1,
                                        .samples = 1, .usage = 1};
      const struct NmbSurfacePlane lplane = {.offset = 0, .bytes_per_row = lrow};
      for (unsigned l = 0; l < 3; l++) {
         cur->lbuf[l] = mmd_buffer_new_no_copy(base_ctx->dev, layer_mem[l], layer_sz, 0);
         cur->ltex[l] = cur->lbuf[l] ? mmd_texture_new_iosurface(cur->lbuf[l], &ld, &lplane) : NULL;
      }
      cur->ubuf = mmd_buffer_new(base_ctx->dev, 16384, 0, NULL);
      CHECK(cur->drawable && cur->ltex[0] && cur->ltex[1] && cur->ltex[2] && cur->ubuf, "churn frame %u allocs", fr);

      struct replay_frame_ctx ctx = *base_ctx;
      ctx.drawable = cur->drawable;
      ctx.icons = cur->ltex[0];
      cur->cb = mmd_command_buffer_new(q);
      replay_encode_heavy_frame(&ctx, cur->cb, cur->targets, NULL, NULL, NULL, NULL, NULL, 0);
      CHECK(mmd_command_buffer_commit(cur->cb) && mmd_command_buffer_wait_scheduled(cur->cb), "churn frame %u commit", fr);
      if (fr == 3) {
         pthread_mutex_lock(&rt_model.lock);
         steady_creates = rt_model.creates;
         steady_closes = rt_model.closes;
         steady_imports = rt_model.imports;
         steady_create_ms = rt_model.create_us / 1000.0;
         pthread_mutex_unlock(&rt_model.lock);
      }
   }
   for (unsigned s = 0; s < 2; s++) {
      struct inflight *cur = &slot[s];
      if (!cur->cb)
         continue;
      CHECK(mmd_command_buffer_wait(cur->cb, 5000) == 0 && mmd_command_buffer_status(cur->cb) == 4, "churn drain %u", s);
      mmd_command_buffer_release(cur->cb);
      for (unsigned e = 0; e < ARRAY_SIZE(frame); e++)
         if (cur->targets[e] && frame[e].target_of < 0)
            mmd_texture_release(cur->targets[e]);
      for (unsigned l = 0; l < 3; l++) {
         mmd_texture_release(cur->ltex[l]);
         mmd_buffer_release(cur->lbuf[l]);
      }
      mmd_texture_release(cur->drawable);
      mmd_buffer_release(cur->sbuf);
      mmd_buffer_release(cur->ubuf);
   }
   printf("mali-metal: replay phone churn (2-deep pipelined, steady frame): creates=%llu closes=%llu imports=%llu "
          "(modeled create+import=%.2f ms/frame)\n",
          (unsigned long long)steady_creates, (unsigned long long)steady_closes, (unsigned long long)steady_imports,
          steady_create_ms);
   CHECK(steady_creates == 0, "pipelined steady frame reuses cached pass+target+staging BOs (creates=%llu)",
         (unsigned long long)steady_creates);

   mmd_queue_release(q);
   for (unsigned i = 0; i < 3; i++) {
      free(swap_mem[i]);
      free(layer_mem[i]);
   }
   gpu->ops = rt_model.real;
   gpu->impl = rt_model.real_impl;
   pthread_mutex_destroy(&rt_model.lock);
}

void
mm_test_replay(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;

   /* The drawable: 828x1702 BGRA8 over an IOSurface (the frontend's import), colours 1 and 2 memoryless. */
   const unsigned DW = 828, DH = 1702;
   const uint64_t row = mmd_device_linear_bytes_per_row(dev, FMT_BGRA8, DW);
   const size_t surface_size = (size_t)((row * DH + 16383) & ~16383ull);
   void *surface = NULL;
   CHECK(posix_memalign(&surface, 16384, surface_size) == 0, "drawable memory");
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(dev, surface, surface_size, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = FMT_BGRA8, .width = DW, .height = DH, .levels = 1, .samples = 1,
                                     .usage = 5};
   const struct NmbSurfacePlane plane = {.offset = 0, .bytes_per_row = row};
   NmbTexture *drawable = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &plane) : NULL;
   struct NmbTextureDescriptor md = td;
   md.format = FMT_RGBA16F;
   md.options = 3 << 4; /* MTLStorageModeMemoryless */
   md.usage = 4;
   NmbTexture *color1 = mmd_texture_new(dev, &md);
   md.format = FMT_R32F;
   NmbTexture *color2 = mmd_texture_new(dev, &md);
   /* the wallpaper: 920x1208 BGRA8 over a buffer, one level; an icon atlas */
   const uint64_t wrow = mmd_device_linear_bytes_per_row(dev, FMT_BGRA8, 920);
   NmbBuffer *wbuf = mmd_buffer_new(dev, wrow * 1208, 0, NULL);
   struct NmbTextureDescriptor wd = {.type = 2, .format = FMT_BGRA8, .width = 920, .height = 1208, .levels = 1, .samples = 1};
   NmbTexture *wallpaper = wbuf ? mmd_texture_new_on_buffer(wbuf, &wd, 0, wrow, false) : NULL;
   struct NmbTextureDescriptor id = {.type = 2, .format = FMT_BGRA8, .width = 512, .height = 512, .levels = 1, .samples = 1};
   NmbTexture *icons = mmd_texture_new(dev, &id);
   CHECK(drawable && color1 && color2 && wallpaper && icons, "the frame's textures: %s", mmd_last_error());

   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *linear = mmd_sampler_new(dev, &sd);

   NmbLibrary *vl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *tl = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   NmbLibrary *ml = mmd_library_new(dev, mm_mrt_fs_bc, mm_mrt_fs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_fetch_fs_bc, mm_fetch_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tri_vs") : NULL;
   NmbFunction *tfs = tl ? mmd_function_new(tl, "mm_tri_fs") : NULL;
   NmbFunction *mfs = ml ? mmd_function_new(ml, "mm_mrt_fs") : NULL;
   NmbFunction *ffs = fl ? mmd_function_new(fl, "mm_fetch_fs") : NULL;
   struct replay_frame_ctx ctx = {
      .dev = dev, .drawable = drawable, .color1 = color1, .color2 = color2, .wallpaper = wallpaper,
      .icons = icons, .linear = linear,
   };
   CHECK(vs && tfs && mfs && ffs, "the stand-in functions: %s", mmd_last_error());
   if (!drawable || !color1 || !color2 || !wallpaper || !icons || !linear || !vs || !tfs || !mfs || !ffs)
      goto out;

   ctx.pp[0][COPY] = pipeline(dev, vs, tfs, false, false);
   ctx.pp[0][OVER] = pipeline(dev, vs, tfs, false, true);
   ctx.pp[1][COPY] = pipeline(dev, vs, tfs, true, false);
   ctx.pp[1][OVER] = pipeline(dev, vs, tfs, true, true);
   ctx.pp[1][MRT] = pipeline(dev, vs, mfs, true, false);
   ctx.pp[1][FETCH] = pipeline(dev, vs, ffs, true, false);

   /* N11: the frame four times, as a steady stream of frames: after the first (warm-up), its passes make no kernel
    * buffer (N10.2 on the phone: 1807 creates of 366 us per 10 s, each pass creating and closing its descriptor
    * buffers); they take the buffers of the frame before, which its command buffer gave back on completion. */
   struct mm_bo_cache_stats bc[5] = {{0}};
   mm_objects_bo_cache_stats(dev, &bc[0]);
   for (unsigned fr = 0; fr < 4; fr++) {
      NmbTexture *targets[15] = {0};
      NmbQueue *q = mmd_queue_new(dev);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      const unsigned subs0 = mm_objects_fake_gpu(dev) ? mm_objects_fake_gpu(dev)->nr_submits : 0;
      unsigned encoded = 0, draws = 0;
      double draw_us = 0, end_us = 0;
      char refused[512] = "";
      struct mm_draw_stats ds0, ds1;
      mm_objects_draw_stats(dev, &ds0);
      replay_encode_heavy_frame(&ctx, cb, targets, &encoded, &draws, &draw_us, &end_us, refused, sizeof(refused));
      CHECK(mmd_command_buffer_commit(cb), "commit: %s", mmd_last_error());
      CHECK(mmd_command_buffer_wait(cb, 5000) == 0 && mmd_command_buffer_status(cb) == 4, "the frame completed (status %llu)",
            (unsigned long long)mmd_command_buffer_status(cb));
      mm_objects_draw_stats(dev, &ds1);
      if (fr == 3) { /* P5: what the warm frame's encoding wrote to pass memory and read out of buffers */
         const double nd = ds1.draws > ds0.draws ? (double)(ds1.draws - ds0.draws) : 1;
         printf("mali-metal: replay encode bytes (warm frame): %llu passes, %llu draws; pass memory %.1f KiB (%.0f B/draw); "
                "constant copies %llu (%llu B, %llu B out of buffers, %llu unbounded); indices read %llu B\n",
                (unsigned long long)(ds1.passes - ds0.passes), (unsigned long long)(ds1.draws - ds0.draws),
                (ds1.pass_bytes - ds0.pass_bytes) / 1024.0, (ds1.pass_bytes - ds0.pass_bytes) / nd,
                (unsigned long long)(ds1.ubo_copies - ds0.ubo_copies),
                (unsigned long long)(ds1.ubo_copy_bytes - ds0.ubo_copy_bytes),
                (unsigned long long)(ds1.buffer_read_bytes - ds0.buffer_read_bytes),
                (unsigned long long)(ds1.ubo_unbounded - ds0.ubo_unbounded),
                (unsigned long long)(ds1.index_read_bytes - ds0.index_read_bytes));
         CHECK(ds1.draws - ds0.draws == draws && !(ds1.ubo_unbounded - ds0.ubo_unbounded),
               "P5: the replay's draws counted (%llu of %u), no constant copy unbounded",
               (unsigned long long)(ds1.draws - ds0.draws), draws);
      }
      struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
      unsigned clean = 0;
      for (unsigned i = subs0; f && i < f->nr_submits; i++) { /* this frame's (the log keeps the last 64) */
         const struct mm_fake_submit *sub = &f->submits[i % MM_FAKE_MAX_SUBMITS];
         char *text = NULL;
         bool a = !sub->vtc_jc || mm_test_decode(f, sub->vtc_jc, &text);
         free(text);
         text = NULL;
         bool b = mm_test_decode(f, sub->frag_jc, &text);
         CHECK(a && b, "replay submission %u decodes clean:\n%s", i, text ? text : "");
         free(text);
         clean += a && b;
      }
      if (fr == 0)
         printf("mali-metal: replay of backboardd's heavy frame: %u of 15 encoders encoded (%u draws), %u submissions decoded "
             "clean%s%s\n", encoded, draws, clean, *refused ? "; refused: " : "", refused);
      /* The CPU cost of encoding on this host and build (the sanitizers' build is several times an -O2 one): each draw's
       * calls (pipeline, viewport, vertex bytes, texture, sampler, draw) and each pass's end (its job chains). */
      if (draws && encoded && fr == 3) /* the last frame's: the warm one */
         printf("mali-metal: replay encode cost: %.1f us a draw (its state and the draw), %.1f us a pass end; %.2f ms the "
                "frame's draws and ends\n", draw_us / draws, end_us / encoded, (draw_us + end_us) / 1000);
      /* The coverage today (NATIVE-METAL.md §8.2): every pass of the frame, e8-e11 rendering into a level of e7's target
       * and sampling a view of the level before. */
      CHECK(encoded == 15 && draws == 103 && clean == encoded && !*refused, "replay coverage: %u encoders, %u draws",
            encoded, draws);
      mmd_command_buffer_release(cb);
      mmd_queue_release(q);
      for (unsigned e = 0; e < ARRAY_SIZE(frame); e++) {
         if (targets[e] && frame[e].target_of < 0)
            mmd_texture_release(targets[e]);
      }
      mm_objects_bo_cache_stats(dev, &bc[fr + 1]);
   }
   printf("mali-metal: replay, pass buffers created by frame: %llu %llu %llu %llu (taken from the cache: %llu %llu %llu "
          "%llu; %llu bytes kept)\n",
          (unsigned long long)(bc[1].creates - bc[0].creates), (unsigned long long)(bc[2].creates - bc[1].creates),
          (unsigned long long)(bc[3].creates - bc[2].creates), (unsigned long long)(bc[4].creates - bc[3].creates),
          (unsigned long long)(bc[1].reuses - bc[0].reuses), (unsigned long long)(bc[2].reuses - bc[1].reuses),
          (unsigned long long)(bc[3].reuses - bc[2].reuses), (unsigned long long)(bc[4].reuses - bc[3].reuses),
          (unsigned long long)bc[4].bytes);
   CHECK(bc[1].creates > bc[0].creates && bc[4].creates == bc[2].creates && bc[4].reuses > bc[2].reuses,
         "steady state: frame 1 makes its pass buffers (%llu), frames 3 and 4 make none (%llu) and reuse (%llu)",
         (unsigned long long)(bc[1].creates - bc[0].creates), (unsigned long long)(bc[4].creates - bc[2].creates),
         (unsigned long long)(bc[4].reuses - bc[2].reuses));
   struct mm_guard_stats gs;
   uint64_t ch_before0, ch_queued0, ch_before1, ch_queued1;
   const int saved_pass_checks = mm_pass_checks;
   mm_pass_checks = 1;
   mm_objects_pass_changes(&ch_before0, &ch_queued0);
   test_replay_inflight(&ctx, 256u << 10, 0, 0, "caches 256 KiB", &gs);
   mm_objects_pass_changes(&ch_before1, &ch_queued1);
   CHECK(ch_before1 == ch_before0 && ch_queued1 == ch_queued0,
         "P3: every pass's job headers read after the wait as the encoder wrote them (%llu before the submit, %llu "
         "after the wait differ)", (unsigned long long)(ch_before1 - ch_before0),
         (unsigned long long)(ch_queued1 - ch_queued0));
   /* P3's twin: a job header changed while its chain is queued is seen after the wait */
   inflight_scribble = 7;
   test_replay_inflight(&ctx, 256u << 10, 30, 0, "twin: a job header changed while queued", &gs);
   inflight_scribble = 0;
   mm_objects_pass_changes(&ch_before0, &ch_queued0);
   CHECK(gs.scribbled > 0 && ch_queued0 - ch_queued1 == gs.scribbled && ch_before0 == ch_before1,
         "P3 twin: the %llu headers changed while queued are the %llu passes seen changed after the wait",
         (unsigned long long)gs.scribbled, (unsigned long long)(ch_queued0 - ch_queued1));
   /* Default production mode (mm_pass_checks = 0): no pass-header snapshot allocation or walk on scribble */
   mm_pass_checks = 0;
   inflight_scribble = 7;
   test_replay_inflight(&ctx, 256u << 10, 10, 0, "checks off: no per-pass snapshot overhead", &gs);
   inflight_scribble = 0;
   mm_objects_pass_changes(&ch_before1, &ch_queued1);
   CHECK(ch_queued1 == ch_queued0 && ch_before1 == ch_before0,
         "mm_pass_checks=0 skips P3 header walk (%llu/%llu)", (unsigned long long)(ch_before1 - ch_before0),
         (unsigned long long)(ch_queued1 - ch_queued0));
   mm_pass_checks = saved_pass_checks;
   CHECK(gs.submits > 0 && gs.ranges > gs.submits && !gs.missing,
         "the guard walked every chain (%llu submissions, %llu ranges, %llu not found)", (unsigned long long)gs.submits,
         (unsigned long long)gs.ranges, (unsigned long long)gs.missing);
   CHECK(!gs.freed_in_flight && !gs.rewritten_in_flight, "no queued chain's memory freed (%llu) or rewritten (%llu): %s",
         (unsigned long long)gs.freed_in_flight, (unsigned long long)gs.rewritten_in_flight, gs.first);
   /* out of memory: every 3rd pass buffer refused; a pass is then submitted whole or not at all, so no chain names
    * memory that is not there (missing) and nothing queued is freed or rewritten */
   test_replay_inflight(&ctx, 256u << 10, 120, 3, "every 3rd pass buffer refused", &gs);
   CHECK(gs.failed_creates > 0 && !gs.missing && !gs.freed_in_flight && !gs.rewritten_in_flight,
         "refused buffers: %llu refused, %llu ranges not found, freed %llu, rewritten %llu: %s",
         (unsigned long long)gs.failed_creates, (unsigned long long)gs.missing, (unsigned long long)gs.freed_in_flight,
         (unsigned long long)gs.rewritten_in_flight, gs.first);
   /* the twin: retirement that does not wait for the GPU recycles a queued chain's pass memory, and the guard says so */
#if !defined(__SANITIZE_THREAD__) /* the twin races by design (memory reused under a queued chain): not under TSan */
   const unsigned saved_qm = mm_queue_mutation;
   mm_queue_mutation |= MM_QM_SKIP_GPU_WAIT;
   test_replay_inflight(&ctx, 256u << 10, 40, 0, "twin: no GPU wait", &gs);
   mm_queue_mutation = saved_qm;
   CHECK(gs.freed_in_flight + gs.rewritten_in_flight > 0,
         "twin: the guard catches memory recycled under a queued chain (freed %llu, rewritten %llu)",
         (unsigned long long)gs.freed_in_flight, (unsigned long long)gs.rewritten_in_flight);
#endif
   test_replay_payloads(&ctx);
   test_replay_leaks(&ctx);
   test_replay_idle_trim(&ctx);
   test_replay_idle_keep(&ctx);
   test_replay_idle_deep(&ctx);
   test_replay_write_barriers(&ctx);
   test_replay_pacing(&ctx);
   test_replay_phone_churn(&ctx);
   /* Render-pass load/store hygiene + mutation twin:
    * 1) Pass with opaque draw + MTLLoadActionLoad + MTLStoreActionDontCare elides redundant pre-frame load;
    *    MM_NO_LOAD_HYGIENE=1 emits it (mutation twin).
    * 2) MTLLoadActionClear with 0 draws is never elided. */
   {
      NmbQueue *q = mmd_queue_new(dev);
      struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
      const float quad[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
      const double vp[6] = {0, 0, 64, 64, 0, 1};
      for (int twin = 0; twin < 2; twin++) {
         if (twin)
            setenv("MM_NO_LOAD_HYGIENE", "1", 1);
         else
            unsetenv("MM_NO_LOAD_HYGIENE");
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         const unsigned s0 = f->nr_submits;
         struct NmbRenderPassDescriptor rp = {.width = 64, .height = 64};
         rp.colors[0] = (struct NmbPassAttachment){.texture = ctx.drawable, .load = LOAD_LOAD, .store = STORE_DONT_CARE};
         NmbEncoder *enc = mmd_render_encoder_new(cb, &rp);
         CHECK(enc != NULL, "hygiene load+dontcare encoder");
         CHECK(mmd_render_set_pipeline(enc, ctx.pp[0][COPY]) && mmd_render_set_viewport(enc, vp) &&
               mmd_encoder_set_bytes(enc, STAGE_VERTEX, quad, sizeof(quad), 30) &&
               mmd_encoder_set_texture(enc, STAGE_FRAGMENT, ctx.wallpaper, 0) &&
               mmd_encoder_set_sampler(enc, STAGE_FRAGMENT, ctx.linear, 0) &&
               mmd_render_draw(enc, PRIM_TRIANGLE_STRIP, 0, 4, 1, 0), "hygiene opaque draw");
         mmd_encoder_end(enc);
         CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0, "hygiene load+dontcare commit");
         char *text = NULL;
         CHECK(mm_test_decode(f, f->submits[s0 % MM_FAKE_MAX_SUBMITS].frag_jc, &text), "hygiene decode");
         const bool has_preframe = text && strstr(text, "Pre Frame 0: Intersect") != NULL;
         if (!twin)
            CHECK(!has_preframe, "load/store hygiene elides pre-frame load on unread dont-care store");
         else
            CHECK(has_preframe, "mutation twin: MM_NO_LOAD_HYGIENE=1 emits pre-frame load");
         free(text);
         mmd_command_buffer_release(cb);
      }
      unsetenv("MM_NO_LOAD_HYGIENE");
      /* What must never be elided: a pre-frame load whose target a draw blends with (it reads the destination), and one
       * whose target is stored after a draw that may cover only part of a tile (the rest is the loaded contents). */
      for (int k = 0; k < 2; k++) {
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         const unsigned s0 = f->nr_submits;
         struct NmbRenderPassDescriptor rp = {.width = 64, .height = 64};
         rp.colors[0] = (struct NmbPassAttachment){.texture = ctx.drawable, .load = LOAD_LOAD,
                                                   .store = k == 0 ? STORE_DONT_CARE : STORE_STORE};
         NmbEncoder *enc = mmd_render_encoder_new(cb, &rp);
         CHECK(enc != NULL, "hygiene keep encoder %d", k);
         CHECK(mmd_render_set_pipeline(enc, ctx.pp[0][k == 0 ? OVER : COPY]) && mmd_render_set_viewport(enc, vp) &&
               mmd_encoder_set_bytes(enc, STAGE_VERTEX, quad, sizeof(quad), 30) &&
               mmd_encoder_set_texture(enc, STAGE_FRAGMENT, ctx.wallpaper, 0) &&
               mmd_encoder_set_sampler(enc, STAGE_FRAGMENT, ctx.linear, 0) &&
               mmd_render_draw(enc, PRIM_TRIANGLE_STRIP, 0, 4, 1, 0), "hygiene keep draw %d", k);
         mmd_encoder_end(enc);
         CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0, "hygiene keep commit %d", k);
         char *text = NULL;
         CHECK(mm_test_decode(f, f->submits[s0 % MM_FAKE_MAX_SUBMITS].frag_jc, &text), "hygiene keep decode %d", k);
         CHECK(text && strstr(text, "Pre Frame 0: Intersect") != NULL,
               k == 0 ? "a blended draw keeps the pre-frame load (load, don't-care store)"
                      : "a stored target keeps the pre-frame load after an opaque draw (load, store)");
         free(text);
         mmd_command_buffer_release(cb);
      }
      /* Clear with 0 draws must still preserve clean tile write */
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      const unsigned s0 = f->nr_submits;
      struct NmbRenderPassDescriptor rp = {.width = 64, .height = 64};
      rp.colors[0] = (struct NmbPassAttachment){.texture = ctx.drawable, .load = LOAD_CLEAR, .store = STORE_STORE};
      NmbEncoder *enc = mmd_render_encoder_new(cb, &rp);
      CHECK(enc != NULL, "hygiene clear encoder");
      mmd_encoder_end(enc);
      CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0, "hygiene clear commit");
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[s0 % MM_FAKE_MAX_SUBMITS].frag_jc, &text), "hygiene clear decode");
      CHECK(text && strstr(text, "Clean Tile Write Enable: true") != NULL, "clear with 0 draws keeps clean tile write");
      free(text);
      mmd_command_buffer_release(cb);
      mmd_queue_release(q);
   }
   for (unsigned a = 0; a < 2; a++)
      for (unsigned k = 0; k < 4; k++)
         if (ctx.pp[a][k])
            mmd_render_pipeline_release(ctx.pp[a][k]);
out:
   mmd_function_release(vs);
   mmd_function_release(tfs);
   mmd_function_release(mfs);
   mmd_function_release(ffs);
   mmd_library_release(vl);
   mmd_library_release(tl);
   mmd_library_release(ml);
   mmd_library_release(fl);
   mmd_sampler_release(linear);
   mmd_texture_release(icons);
   mmd_texture_release(wallpaper);
   mmd_texture_release(color1);
   mmd_texture_release(color2);
   mmd_texture_release(drawable);
   mmd_buffer_release(wbuf);
   mmd_buffer_release(sbuf);
   mmd_device_release(dev);
   free(surface);
}
