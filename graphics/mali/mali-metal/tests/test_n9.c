/* SPDX-License-Identifier: MIT */
/*
 * N9: what a long session needs, found by replaying N7.1's journal with every colour format Core Animation prewarms
 * (mm-pipelines, 543 pipelines from the owner's library on the mini):
 *   - the device's pools had 64 buffers of 64 KB each: after about 180 pipelines every pipeline failed ("pool mm-code
 *     is out of buffers"), a failure Core Animation aborts on, not a refusal it falls back from. They grow now, as the
 *     buffer list of the phone's backend does (it stopped at 1024 live buffers: tests/test_drm.c);
 *   - every pipeline had its own copy of each function's code: a binary is kept once a device now (mm_code_upload),
 *     so the code grows with the distinct binaries, not the pipelines;
 *   - N7.1's journal has backboardd making pipelines on two threads at once (a 75 ms compile on one while the other
 *     made seven), and textures come from others: the device's pools and its tables of blend and colour-load shaders
 *     are under locks now (a bump allocator raced hands two callers the same bytes);
 *   - the colour-load shaders were 8 kinds a device, and a ninth kind of load refused;
 *   - a pass into a texture whose format v6 does not render (RGB9E5, RGBX8Snorm) wrote a target descriptor of that
 *     format: refused by name now.
 */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"
#include "mm_tri_air.h"

/* A pipeline of the vertex/fragment pair N8's tests use, its colour 0 `format` and a blend that differs by `i`. */
static NmbRenderPipeline *
n9_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs, uint64_t format, unsigned i)
{
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = format, .write_mask = 1 + i % 15, .blending = 1,
                                                 .source_rgb = 4, .destination_rgb = 5, .source_alpha = 1,
                                                 .destination_alpha = 5};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   free(rpd);
   return rp;
}

static void
test_pools_grow_and_code_is_shared(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbLibrary *vl = mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   NmbRenderPipeline *a = n9_pipeline(dev, vs, fs, 80, 0), *b = n9_pipeline(dev, vs, fs, 80, 1);
   CHECK(a && b, "two pipelines of one pair of functions: %s", mmd_last_error());
   if (!a || !b)
      goto out;
   const struct mm_pipeline *pa = mm_objects_pipeline(a), *pb = mm_objects_pipeline(b);
   struct mm_device *d = pa->dev;
   CHECK(pa->vs.code == pb->vs.code && pa->fs.code == pb->fs.code,
         "their functions' binaries are one copy (vs 0x%llx 0x%llx, fs 0x%llx 0x%llx)",
         (unsigned long long)pa->vs.code, (unsigned long long)pb->vs.code, (unsigned long long)pa->fs.code,
         (unsigned long long)pb->fs.code);
   CHECK(d->code_bytes_shared > 0, "shared code counted (%llu bytes)", (unsigned long long)d->code_bytes_shared);

   /* mm_code_upload: the same bytes, the same address; other bytes, another */
   static const uint8_t one[256] = {1, 2, 3}, two[256] = {1, 2, 4};
   const uint64_t c1 = mm_code_upload(d, one, sizeof(one)), c2 = mm_code_upload(d, one, sizeof(one));
   const uint64_t c3 = mm_code_upload(d, two, sizeof(two)), c4 = mm_code_upload(d, one, 128);
   CHECK(c1 && c1 == c2 && c3 && c3 != c1 && c4 && c4 != c1 && !(c1 & 127) && !(c3 & 127),
         "one copy a binary, 128-byte aligned (0x%llx 0x%llx 0x%llx 0x%llx)", (unsigned long long)c1,
         (unsigned long long)c2, (unsigned long long)c3, (unsigned long long)c4);

   /* Twin of the 64-buffer limit: 6 MB of 64 KB pieces from each of the device's pools (Core Animation's 180th pipeline
    * found the code pool full at 4 MB). */
   unsigned state = 0, code = 0;
   for (unsigned i = 0; i < 96; i++) {
      state += pan_pool_alloc_aligned(&d->state.base, 64 * 1024, 64).cpu != NULL;
      code += pan_pool_alloc_aligned(&d->code.base, 64 * 1024, 128).cpu != NULL;
   }
   CHECK(state == 96 && code == 96, "the device's pools grow past 64 buffers (%u, %u of 96: %s)", state, code,
         mmd_last_error());
   CHECK(d->state.nr_bos > 64 && d->code.nr_bos > 64, "%u and %u buffers", d->state.nr_bos, d->code.nr_bos);
   /* and pipelines are still made after that */
   NmbRenderPipeline *c = n9_pipeline(dev, vs, fs, 115, 2);
   CHECK(c, "a pipeline after the pools grew: %s", mmd_last_error());
   mmd_render_pipeline_release(c);
out:
   mmd_render_pipeline_release(a);
   mmd_render_pipeline_release(b);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* ---- the device's pools from several threads at once ---- */

#define N9_THREADS 4
#define N9_ALLOCS  4000

struct n9_thread {
   struct mm_device *d;
   unsigned id;
   uint64_t gpu[N9_ALLOCS];
   unsigned made, clobbered;
};

static void *
n9_alloc_thread(void *arg)
{
   struct n9_thread *t = arg;
   for (unsigned i = 0; i < N9_ALLOCS; i++) {
      struct pan_ptr p = pan_pool_alloc_aligned(&t->d->state.base, 32, 16);
      if (!p.cpu)
         break;
      t->gpu[t->made++] = p.gpu;
      uint32_t *w = p.cpu;
      for (unsigned k = 0; k < 8; k++)
         w[k] = t->id << 24 | i;
   }
   return NULL;
}

static int
n9_cmp(const void *a, const void *b)
{
   const uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
   return x < y ? -1 : x > y;
}

static void
test_pools_from_threads(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   NmbLibrary *vl = dev ? mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true) : NULL;
   NmbLibrary *fl = dev ? mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true) : NULL;
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   NmbRenderPipeline *rp = dev ? n9_pipeline(dev, vs, fs, 80, 0) : NULL;
   CHECK(rp, "a pipeline, for its device: %s", mmd_last_error());
   if (rp) {
      struct mm_device *d = mm_objects_pipeline(rp)->dev;
      struct n9_thread *t = calloc(N9_THREADS, sizeof(*t));
      pthread_t th[N9_THREADS];
      for (unsigned i = 0; i < N9_THREADS; i++) {
         t[i].d = d;
         t[i].id = i + 1;
         pthread_create(&th[i], NULL, n9_alloc_thread, &t[i]);
      }
      for (unsigned i = 0; i < N9_THREADS; i++)
         pthread_join(th[i], NULL);
      uint64_t *all = calloc(N9_THREADS * N9_ALLOCS, sizeof(*all));
      unsigned n = 0, made = 0, clobbered = 0;
      for (unsigned i = 0; i < N9_THREADS; i++) {
         made += t[i].made;
         for (unsigned k = 0; k < t[i].made; k++) {
            all[n++] = t[i].gpu[k];
            const uint32_t *w = mm_fake_gpu_cpu(mm_objects_fake_gpu(dev), t[i].gpu[k], 32);
            clobbered += !w || w[0] != (t[i].id << 24 | k) || w[7] != (t[i].id << 24 | k);
         }
      }
      qsort(all, n, sizeof(*all), n9_cmp);
      unsigned overlaps = 0;
      for (unsigned i = 1; i < n; i++)
         overlaps += all[i] < all[i - 1] + 32;
      CHECK(made == N9_THREADS * N9_ALLOCS && overlaps == 0 && clobbered == 0,
            "%u threads' allocations from one device's pool: %u of %u made, %u overlapping, %u clobbered", N9_THREADS,
            made, N9_THREADS * N9_ALLOCS, overlaps, clobbered);
      free(all);
      free(t);
   }
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_device_release(dev);
}

/* ---- many kinds of colour load; passes into formats v6 does not render ---- */

static void
test_loads_and_targets(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return;
   NmbQueue *q = mmd_queue_new(dev);
   /* A kind of load is which targets a pass loads and their register formats: three targets (float, unsigned, float),
    * every set of them loaded, and again with the middle one float -- eleven kinds (Core Animation's passes have one to
    * three targets, N7.1's journal). */
   static const uint16_t sets[2][3] = {{80, 73, 115}, {80, 70, 115}};
   unsigned loaded = 0, passes = 0;
   struct mm_device *d = NULL;
   NmbTexture *t[2][3] = {{NULL}};
   for (unsigned s = 0; s < 2; s++)
      for (unsigned k = 0; k < 3; k++) {
         struct NmbTextureDescriptor td = {.type = 2, .format = sets[s][k], .width = 32, .height = 32, .depth = 1,
                                           .levels = 1, .samples = 1, .usage = 5};
         t[s][k] = mmd_texture_new(dev, &td);
      }
   for (unsigned s = 0; s < 2; s++)
      for (unsigned mask = 1; mask < 8; mask++) {
         if (s == 1 && !(mask & 2))
            continue; /* the same kinds as the first set's */
         passes++;
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         struct NmbRenderPassDescriptor pass = {0};
         for (unsigned k = 0; k < 3; k++)
            pass.colors[k] = (struct NmbPassAttachment){.texture = t[s][k], .load = mask >> k & 1 ? 1 : 2, .store = 1};
         pass.width = pass.height = 32;
         NmbEncoder *e = cb && t[s][0] && t[s][1] && t[s][2] ? mmd_render_encoder_new(cb, &pass) : NULL;
         const bool ok =
            e && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0;
         CHECK(ok, "a pass loading targets 0x%x of set %u: %s", mask, s, mmd_last_error());
         loaded += ok;
         mmd_command_buffer_release(cb);
      }
   for (unsigned s = 0; s < 2; s++)
      for (unsigned k = 0; k < 3; k++)
         mmd_texture_release(t[s][k]);
   NmbLibrary *vl = mmd_library_new(dev, mm_vid_vs_bc, mm_vid_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_np_fs_bc, mm_np_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_vid_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_np_fs") : NULL;
   NmbRenderPipeline *rp = n9_pipeline(dev, vs, fs, 80, 0);
   if (rp)
      d = mm_objects_pipeline(rp)->dev;
   CHECK(loaded == passes && d && d->frame_shader_count == 11,
         "%u of %u load passes, %u kinds of colour load (it stopped at 8)", loaded, passes, d ? d->frame_shader_count : 0);

   /* twins: a pass into RGB9E5 or RGBX8Snorm (textures v6 samples, targets it has not) refused by name */
   static const uint16_t unrendered[] = {93, 302};
   for (unsigned i = PAN_ARCH >= 9 ? 1 : 0; i < 2; i++) { /* v9 renders RGB9E5 */
      struct NmbTextureDescriptor td = {.type = 2, .format = unrendered[i], .width = 32, .height = 32, .depth = 1,
                                        .levels = 1, .samples = 1, .usage = 5};
      NmbTexture *t = mmd_texture_new(dev, &td);
      CHECK(t, "a texture of format %u (sampled): %s", unrendered[i], mmd_last_error());
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor pass = {0};
      pass.colors[0] = (struct NmbPassAttachment){.texture = t, .load = 2, .store = 1};
      pass.width = pass.height = 32;
      NmbEncoder *e = t ? mmd_render_encoder_new(cb, &pass) : NULL;
      CHECK(t && !e && strstr(mmd_last_error(), "not supported: rendering into MTLPixelFormat"),
            "twin: a pass into format %u refused by name (%s)", unrendered[i], mmd_last_error());
      if (e)
         mmd_encoder_discard(e);
      mmd_command_buffer_release(cb);
      mmd_texture_release(t);
   }
   mmd_render_pipeline_release(rp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

void
mm_test_n9(void)
{
   test_pools_grow_and_code_is_shared();
   test_pools_from_threads();
   test_loads_and_targets();
}
