/* SPDX-License-Identifier: MIT */
/*
 * MM_LAZY_HEAP=1 (docs/ios27/METAL-MEMORY.md): what a Metal device costs a process that never draws.
 *
 * Every buffer the phone's kernel makes for a client is wired kernel memory, and until this switch a mali-metal device
 * made its 16 MiB tiler heap (and the sample positions) when it opened. Most processes that ask Metal for a device
 * never begin a render pass: a framework asks, makes a queue, perhaps a library and a texture, and leaves it there.
 * With the switch the pair is made by the device's first render pass, once, on whichever thread begins it.
 *
 * Held here, on the fake GPU (its count of live bytes is every byte the device has asked the GPU for):
 *   - the default is unchanged: the heap at device open;
 *   - with the switch, a device, a queue, libraries, functions, a compute pipeline, a compute pass run to completion
 *     and an empty command buffer hold no heap and no sample positions, and the open itself holds no GPU byte at all;
 *   - the first render pass makes exactly one heap of the size asked and one buffer of sample positions; later passes
 *     and passes begun on four threads at once make no other; its job chains decode clean;
 *   - a device closed without a pass, and one closed after, leave nothing live;
 *   - twins: the heap made at the open after all (mutation 1), and one made at every pass (mutation 2), both fail.
 * MM_IDLE_HEAP=1 (off by default): the heap given back and made again.
 *   - without it a full trim and "entered the background" leave the heap, as before;
 *   - with it: memory pressure, the deep idle trim (not the first idle trim) and the background give the heap back,
 *     the sample positions stay, the next render pass makes a heap again and completes;
 *   - a give-back asked for under a live render pass waits for that pass's end, and is called off by a pass that
 *     begins meanwhile;
 *   - twins: the heap freed under a live pass (mm_idle_heap_mutation 1), the waiting give-back forgotten (2).
 */
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#if PAN_ARCH >= 9 /* MM_TILER_HEAP_BYTES */
#define HEAP_MIB "64"
#else
#define HEAP_MIB "16"
#endif

struct mm_fake_gpu *mm_objects_fake_gpu(struct NmbDevice *d);
struct mm_device *mm_objects_mm_device(NmbDevice *d);

#if PAN_ARCH >= 9
#define HEAP_BYTES (64ull << 20)
#else
#define HEAP_BYTES (16ull << 20)
#endif

/* The live buffers of that name, and their bytes */
static unsigned
live_named(struct mm_fake_gpu *f, const char *name, uint64_t *bytes)
{
   unsigned n = 0;
   uint64_t b = 0;
   pthread_mutex_lock(&f->lock);
   for (unsigned i = 0; i < f->nr_bos; i++) {
      if (f->live[i] && f->bos[i].name && !strcmp(f->bos[i].name, name)) {
         n++;
         b += f->bos[i].size;
      }
   }
   pthread_mutex_unlock(&f->lock);
   if (bytes)
      *bytes = b;
   return n;
}

static uint64_t
live_bytes(struct mm_fake_gpu *f)
{
   pthread_mutex_lock(&f->lock);
   const uint64_t b = f->bytes_live;
   pthread_mutex_unlock(&f->lock);
   return b;
}

static void
lazy_switch(bool on)
{
   if (on)
      setenv("MM_LAZY_HEAP", "1", 1);
   else
      unsetenv("MM_LAZY_HEAP");
   mm_switches_reread();
}

static char lazy_line[256];

static void
lazy_log(const char *line)
{
   if (strstr(line, "tiler heap:"))
      snprintf(lazy_line, sizeof(lazy_line), "%s", line);
}

/* A device just opened holds nothing of the GPU's (the property the twin of mutation 1 breaks) */
static bool
open_is_empty(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return false;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   struct mm_heap_stats hs;
   mm_device_heap_stats(mm_objects_mm_device(dev), &hs);
   const bool empty = live_bytes(f) == 0 && !live_named(f, "mm-tiler-heap", NULL) &&
                      !live_named(f, "mm-sample-positions", NULL) && hs.bytes == 0 && hs.makes == 0;
   mmd_device_release(dev);
   return empty;
}

struct lazy_frame {
   NmbDevice *dev;
   NmbQueue *q;
   NmbRenderPipeline *rp;
   NmbBuffer *vbo;
   NmbTexture *target, *tex;
   NmbSampler *smp;
   bool draw, ok;
};

/* One render pass into f->target (a clear, and a draw when asked), committed and waited for */
static void *
lazy_pass(void *arg)
{
   struct lazy_frame *f = arg;
   NmbCommandBuffer *cb = mmd_command_buffer_new(f->q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = f->target, .load = 2, .store = 1, .clear = {0, 0, 0, 1}};
   pass->width = 64;
   pass->height = 32;
   NmbEncoder *enc = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   bool ok = enc != NULL;
   if (enc && f->draw) {
      const double vp[6] = {0, 0, 64, 32, 0, 1};
      ok = mmd_render_set_pipeline(enc, f->rp) && mmd_encoder_set_buffer(enc, 1, f->vbo, 0, 30) &&
           mmd_encoder_set_texture(enc, 2, f->tex, 0) && mmd_encoder_set_sampler(enc, 2, f->smp, 0) &&
           mmd_render_set_viewport(enc, vp) && mmd_render_draw(enc, 4, 0, 4, 1, 0);
   }
   ok = enc && mmd_encoder_end(enc) && ok;
   ok = cb && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0 &&
        mmd_command_buffer_status(cb) == 4 && ok;
   mmd_command_buffer_release(cb);
   free(pass);
   f->ok = ok;
   return NULL;
}

/* After `passes` render passes one after another on a lazy device: exactly one heap and one buffer of sample positions
 * (the property the twin of mutation 2 breaks) */
static bool
one_heap_after(unsigned passes)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   if (!dev)
      return false;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
   struct lazy_frame fr = {.dev = dev, .q = mmd_queue_new(dev), .target = mmd_texture_new(dev, &td)};
   bool ok = fr.q && fr.target;
   for (unsigned i = 0; ok && i < passes; i++) {
      lazy_pass(&fr);
      ok = fr.ok;
   }
   uint64_t hb = 0;
   struct mm_heap_stats hs;
   mm_device_heap_stats(mm_objects_mm_device(dev), &hs);
   ok = ok && live_named(f, "mm-tiler-heap", &hb) == 1 && hb == HEAP_BYTES &&
        live_named(f, "mm-sample-positions", NULL) == 1 && hs.makes == 1 && hs.bytes == HEAP_BYTES;
   mmd_texture_release(fr.target);
   mmd_queue_release(fr.q);
   mmd_device_release(dev);
   return ok;
}

static void
test_default_is_eager(void)
{
   lazy_switch(false);
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   uint64_t hb = 0, pb = 0;
   struct mm_heap_stats hs;
   mm_device_heap_stats(mm_objects_mm_device(dev), &hs);
   CHECK(live_named(f, "mm-tiler-heap", &hb) == 1 && hb == HEAP_BYTES && live_named(f, "mm-sample-positions", &pb) == 1 &&
            live_bytes(f) == hb + pb,
         "without the switch the device opens with its heap, as before (%llu bytes live)",
         (unsigned long long)live_bytes(f));
   CHECK(!hs.lazy && hs.makes == 1 && hs.bytes == HEAP_BYTES && hs.positions_bytes == pb, "its statistics say so");
   mmd_device_release(dev);
}

static void
test_lazy_device(void)
{
   lazy_switch(true);
   CHECK(open_is_empty(), "MM_LAZY_HEAP=1: a device just opened holds no GPU memory");

   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "device: %s", mmd_last_error());
   if (!dev)
      return;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   struct mm_device *md = mm_objects_mm_device(dev);
   struct mm_heap_stats hs;

   /* what a framework that only asks does: a queue, libraries, functions, an empty command buffer */
   NmbQueue *q = mmd_queue_new(dev);
   NmbLibrary *vl = mmd_library_new(dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   NmbLibrary *fl = mmd_library_new(dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   NmbFunction *vs = vl ? mmd_function_new(vl, "mm_tri_vs") : NULL;
   NmbFunction *fs = fl ? mmd_function_new(fl, "mm_tri_fs") : NULL;
   CHECK(q && vs && fs, "queue, libraries, functions: %s", mmd_last_error());
   NmbCommandBuffer *empty = q ? mmd_command_buffer_new(q) : NULL;
   CHECK(empty && mmd_command_buffer_commit(empty) && mmd_command_buffer_wait(empty, 5000) == 0,
         "an empty command buffer completes: %s", mmd_last_error());
   mmd_command_buffer_release(empty);
   CHECK(live_bytes(f) == 0, "a queue, two libraries, their functions and an empty command buffer: still no GPU memory "
         "(%llu bytes)", (unsigned long long)live_bytes(f));

   /* objects that do take memory take their own, never the heap: a pipeline, a texture, a buffer, a compute pass */
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = vs && fs ? mmd_render_pipeline_new(dev, rpd) : NULL;
   free(rpd);
   CHECK(rp, "pipeline: %s", mmd_last_error());
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(dev, &td);
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(v), 0, v);
   struct NmbTextureDescriptor tt = {.type = 2, .format = 70, .width = 8, .height = 8, .levels = 1, .samples = 1};
   NmbTexture *tex = mmd_texture_new(dev, &tt);
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   NmbLibrary *cl = mmd_library_new(dev, mm_tg_cs_bc, mm_tg_cs_bc_size, true);
   NmbFunction *cf = cl ? mmd_function_new(cl, "mm_tg_cs") : NULL;
   NmbComputePipeline *cp = cf ? mmd_compute_pipeline_new(dev, cf) : NULL;
   NmbBuffer *out = mmd_buffer_new(dev, 4096, 0, NULL), *info = mmd_buffer_new(dev, 64, 0, NULL);
   NmbCommandBuffer *ccb = q ? mmd_command_buffer_new(q) : NULL;
   NmbEncoder *ce = ccb ? mmd_compute_encoder_new(ccb) : NULL;
   const uint32_t c = 7;
   const uint64_t g4[3] = {4, 1, 1}, l16[3] = {16, 1, 1};
   CHECK(cp && ce && mmd_compute_set_pipeline(ce, cp) && mmd_encoder_set_buffer(ce, 0, out, 0, 0) &&
            mmd_encoder_set_bytes(ce, 0, &c, 4, 1) && mmd_encoder_set_buffer(ce, 0, info, 0, 2) &&
            mmd_compute_set_threadgroup_memory(ce, 2048, 0) && mmd_compute_dispatch(ce, g4, l16, false) &&
            mmd_encoder_end(ce) && mmd_command_buffer_commit(ccb) && mmd_command_buffer_wait(ccb, 5000) == 0 &&
            mmd_command_buffer_status(ccb) == 4,
         "a compute pass, completed: %s", mmd_last_error());
   mmd_command_buffer_release(ccb);
   mm_device_heap_stats(md, &hs);
   CHECK(target && vbo && tex && smp && live_bytes(f) > 0 && !live_named(f, "mm-tiler-heap", NULL) &&
            !live_named(f, "mm-sample-positions", NULL) && hs.lazy && hs.makes == 0 && hs.bytes == 0,
         "a pipeline, textures, a sampler, buffers and a completed compute pass: no tiler heap, no sample positions (%llu bytes "
         "live, %u heaps made)", (unsigned long long)live_bytes(f), hs.makes);
   CHECK(live_bytes(f) < (1u << 20), "all of it under 1 MiB (%llu bytes)", (unsigned long long)live_bytes(f));

   /* the first render pass makes the pair, once, and says so; its chains decode */
   const uint64_t before = live_bytes(f);
   lazy_line[0] = 0;
   mm_set_log_hook(lazy_log);
   struct lazy_frame fr = {.dev = dev, .q = q, .rp = rp, .vbo = vbo, .target = target, .tex = tex, .smp = smp,
                           .draw = true};
   const unsigned submits0 = f->nr_submits;
   lazy_pass(&fr);
   mm_set_log_hook(NULL);
   uint64_t hb = 0, pb = 0;
   mm_device_heap_stats(md, &hs);
   CHECK(fr.ok, "the first render pass, a draw, completed: %s", mmd_last_error());
   CHECK(live_named(f, "mm-tiler-heap", &hb) == 1 && hb == HEAP_BYTES && live_named(f, "mm-sample-positions", &pb) == 1 &&
            hs.makes == 1 && hs.bytes == HEAP_BYTES && hs.positions_bytes == pb && live_bytes(f) >= before + hb + pb,
         "it made one heap of " HEAP_MIB " MiB and the sample positions (%u heaps, %llu bytes)", hs.makes, (unsigned long long)hb);
   CHECK(strstr(lazy_line, HEAP_MIB " MiB made at the first render pass (MM_LAZY_HEAP=1)"), "and said so: %s", lazy_line);
   CHECK(f->nr_submits == submits0 + 1, "one submission");
   if (f->nr_submits == submits0 + 1) {
      const struct mm_fake_submit s = f->submits[(f->nr_submits - 1) % MM_FAKE_MAX_SUBMITS];
      char *text = NULL;
      CHECK(s.vtc_jc && mm_test_decode(f, s.vtc_jc, &text), "pandecode of its vertex/tiler chain:\n%s", text);
      free(text);
      text = NULL;
      CHECK(s.frag_jc && mm_test_decode(f, s.frag_jc, &text), "pandecode of its fragment chain:\n%s", text);
      free(text);
   }

   /* later passes, one after another and four threads at once, make no other */
   lazy_line[0] = 0;
   mm_set_log_hook(lazy_log);
   for (unsigned i = 0; i < 3; i++) {
      fr.draw = i & 1;
      lazy_pass(&fr);
      CHECK(fr.ok, "pass %u after the first: %s", i, mmd_last_error());
   }
   mm_set_log_hook(NULL);
   mm_device_heap_stats(md, &hs);
   CHECK(live_named(f, "mm-tiler-heap", NULL) == 1 && live_named(f, "mm-sample-positions", NULL) == 1 && hs.makes == 1 &&
            !lazy_line[0],
         "three more passes: the same heap, no second line (%u made; %s)", hs.makes, lazy_line);

   mmd_render_pipeline_release(rp);
   mmd_compute_pipeline_release(cp);
   mmd_function_release(cf);
   mmd_library_release(cl);
   mmd_buffer_release(out);
   mmd_buffer_release(info);
   mmd_buffer_release(vbo);
   mmd_texture_release(target);
   mmd_texture_release(tex);
   mmd_sampler_release(smp);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(vl);
   mmd_library_release(fl);
   mmd_queue_release(q);
   mmd_device_release(dev);
}

#define LAZY_THREADS 4

/* Four threads begin their device's first render passes at once: one heap */
static void
test_lazy_threads(void)
{
   lazy_switch(true);
   for (unsigned round = 0; round < 8; round++) {
      NmbDevice *dev = mmd_device_open("fake", NULL);
      if (!dev)
         return;
      struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
      NmbQueue *q = mmd_queue_new(dev);
      struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
      struct lazy_frame fr[LAZY_THREADS];
      pthread_t th[LAZY_THREADS];
      for (unsigned i = 0; i < LAZY_THREADS; i++)
         fr[i] = (struct lazy_frame){.dev = dev, .q = q, .target = mmd_texture_new(dev, &td)};
      CHECK(!live_named(f, "mm-tiler-heap", NULL), "no heap before the threads start");
      unsigned started = 0;
      for (unsigned i = 0; i < LAZY_THREADS; i++)
         started += pthread_create(&th[i], NULL, lazy_pass, &fr[i]) == 0;
      unsigned ok = 0;
      for (unsigned i = 0; i < started; i++) {
         pthread_join(th[i], NULL);
         ok += fr[i].ok;
      }
      struct mm_heap_stats hs;
      uint64_t hb = 0;
      mm_device_heap_stats(mm_objects_mm_device(dev), &hs);
      CHECK(started == LAZY_THREADS && ok == LAZY_THREADS && live_named(f, "mm-tiler-heap", &hb) == 1 && hb == HEAP_BYTES &&
               live_named(f, "mm-sample-positions", NULL) == 1 && hs.makes == 1,
            "round %u: %u of %u passes begun at once completed over one heap (%u made, %llu bytes)", round, ok,
            LAZY_THREADS, hs.makes, (unsigned long long)hb);
      for (unsigned i = 0; i < LAZY_THREADS; i++)
         mmd_texture_release(fr[i].target);
      mmd_queue_release(q);
      mmd_device_release(dev);
   }
}

/* The device below the ABI: closed without a pass, and closed after its heap was made, nothing stays live */
static void
test_lazy_close(void)
{
   lazy_switch(true);
   struct mm_fake_gpu *f = mm_fake_gpu_new();
   struct mm_device *dev = f ? mm_device_new(&f->gpu) : NULL;
   CHECK(dev && live_bytes(f) == 0, "a lazy device below the ABI holds nothing");
   mm_device_destroy(dev);
   CHECK(f && live_bytes(f) == 0, "closed without a pass: nothing live");
   dev = f ? mm_device_new(&f->gpu) : NULL;
   CHECK(dev && mm_device_heap_ensure(dev) && mm_device_heap_ensure(dev) && live_named(f, "mm-tiler-heap", NULL) == 1 &&
            live_bytes(f) > HEAP_BYTES,
         "the heap asked for twice is made once (%llu bytes)", f ? (unsigned long long)live_bytes(f) : 0);
   mm_device_destroy(dev);
   CHECK(f && live_bytes(f) == 0, "closed after: the heap and the sample positions went with it (%llu bytes live)",
         f ? (unsigned long long)live_bytes(f) : 0);
   mm_fake_gpu_destroy(f);
}

static void
test_lazy_twins(void)
{
   lazy_switch(true);
   CHECK(one_heap_after(3), "three passes on a lazy device: one heap");
   mm_lazy_heap_mutation = 1; /* the heap at the open after all */
   CHECK(!open_is_empty(), "twin: with the heap made at the open, a device just opened is not empty");
   mm_lazy_heap_mutation = 2; /* a heap at every pass */
   CHECK(!one_heap_after(3), "twin: with a heap made at every pass, three passes do not leave one");
   mm_lazy_heap_mutation = 0;
   CHECK(open_is_empty() && one_heap_after(3), "and without the twins both hold again");
}

/* ---- MM_IDLE_HEAP=1: the heap given back at deep idle, memory pressure and the background, and made again ---- */

struct idle_dev {
   NmbDevice *dev;
   struct mm_fake_gpu *f;
   struct mm_device *md;
   struct lazy_frame fr;
};

static bool
idle_open(struct idle_dev *x, bool idle_heap)
{
   memset(x, 0, sizeof(*x));
   x->dev = mmd_device_open("fake", NULL);
   if (!x->dev)
      return false;
   x->f = mm_objects_fake_gpu(x->dev);
   x->md = mm_objects_mm_device(x->dev);
   mm_objects_idle_heap(x->dev, idle_heap);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 32, .levels = 1, .samples = 1};
   x->fr = (struct lazy_frame){.dev = x->dev, .q = mmd_queue_new(x->dev), .target = mmd_texture_new(x->dev, &td)};
   return x->fr.q && x->fr.target;
}

static void
idle_close(struct idle_dev *x)
{
   if (!x->dev)
      return;
   mmd_texture_release(x->fr.target);
   mmd_queue_release(x->fr.q);
   mmd_device_release(x->dev);
   x->dev = NULL;
}

static unsigned
idle_heaps(struct idle_dev *x)
{
   return live_named(x->f, "mm-tiler-heap", NULL);
}

/* A render pass begun and left open: the command buffer and the encoder */
static NmbEncoder *
idle_begin(struct idle_dev *x, NmbCommandBuffer **cb)
{
   *cb = mmd_command_buffer_new(x->fr.q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = x->fr.target, .load = 2, .store = 1, .clear = {0, 0, 0, 1}};
   pass->width = 64;
   pass->height = 32;
   NmbEncoder *enc = *cb ? mmd_render_encoder_new(*cb, pass) : NULL;
   free(pass);
   return enc;
}

static bool
idle_finish(NmbEncoder *enc, NmbCommandBuffer *cb)
{
   const bool ok = enc && mmd_encoder_end(enc) && mmd_command_buffer_commit(cb) &&
                   mmd_command_buffer_wait(cb, 5000) == 0 && mmd_command_buffer_status(cb) == 4;
   mmd_command_buffer_release(cb);
   return ok;
}

/* The property of twin 1: a give-back asked for while a render pass is alive leaves the heap the pass names */
static bool
heap_stays_under_pass(void)
{
   struct idle_dev x;
   if (!idle_open(&x, true)) {
      idle_close(&x);
      return false;
   }
   NmbCommandBuffer *cb = NULL;
   NmbEncoder *enc = idle_begin(&x, &cb);
   mm_objects_trim(x.dev, "test: pressure under a pass");
   const bool stays = enc && idle_heaps(&x) == 1;
   idle_finish(enc, cb);
   idle_close(&x);
   return stays;
}

/* The property of twin 2: that give-back is done when the pass has ended */
static bool
heap_goes_after_pass(void)
{
   struct idle_dev x;
   if (!idle_open(&x, true)) {
      idle_close(&x);
      return false;
   }
   NmbCommandBuffer *cb = NULL;
   NmbEncoder *enc = idle_begin(&x, &cb);
   mm_objects_trim(x.dev, "test: pressure under a pass");
   const bool ok = idle_finish(enc, cb);
   struct mm_heap_stats hs;
   mm_device_heap_stats(x.md, &hs);
   const bool gone = ok && idle_heaps(&x) == 0 && hs.users == 0 && hs.releases == 1 && !hs.release_wanted;
   idle_close(&x);
   return gone;
}

static void
test_idle_heap_off(void)
{
   struct idle_dev x;
   CHECK(idle_open(&x, false), "device: %s", mmd_last_error());
   lazy_pass(&x.fr);
   CHECK(x.fr.ok && idle_heaps(&x) == 1, "a pass, one heap");
   mm_objects_trim(x.dev, "test: pressure");
   struct mm_heap_stats hs;
   mm_device_heap_stats(x.md, &hs);
   CHECK(idle_heaps(&x) == 1 && hs.releases == 0 && hs.bytes == HEAP_BYTES,
         "without MM_IDLE_HEAP a full trim (memory pressure) leaves the heap, as before");
   CHECK(mm_objects_background(x.dev) == 0 && mm_objects_backgrounds(x.dev) == 0 && idle_heaps(&x) == 1,
         "without MM_IDLE_HEAP entering the background does nothing");
   idle_close(&x);
}

static void
test_idle_heap_release(void)
{
   struct idle_dev x;
   CHECK(idle_open(&x, true), "device: %s", mmd_last_error());
   struct mm_heap_stats hs;
   lazy_pass(&x.fr);
   mm_device_heap_stats(x.md, &hs);
   CHECK(x.fr.ok && idle_heaps(&x) == 1 && hs.users == 0, "a completed pass: one heap, held by no pass (%u)", hs.users);

   /* memory pressure: the heap goes, the sample positions stay */
   lazy_line[0] = 0;
   mm_set_log_hook(lazy_log);
   const uint64_t freed = mm_objects_trim(x.dev, "test: pressure");
   mm_set_log_hook(NULL);
   mm_device_heap_stats(x.md, &hs);
   CHECK(freed >= HEAP_BYTES && idle_heaps(&x) == 0 && hs.bytes == 0 && hs.releases == 1,
         "MM_IDLE_HEAP=1: memory pressure gives the heap back (%llu bytes freed, %u heaps live, %u releases)",
         (unsigned long long)freed, idle_heaps(&x), hs.releases);
   CHECK(live_named(x.f, "mm-sample-positions", NULL) == 1, "the sample positions stay");
   CHECK(strstr(lazy_line, "tiler heap: " HEAP_MIB " MiB given back") && strstr(lazy_line, "MM_IDLE_HEAP=1"),
         "and it says so: \"%s\"", lazy_line);
   CHECK(live_bytes(x.f) < (1u << 20), "what is left is under 1 MiB (%llu bytes)", (unsigned long long)live_bytes(x.f));
   CHECK(mm_objects_trim(x.dev, "test: pressure again") == 0 && hs.releases == 1, "a second trim frees nothing more");

   /* the next pass makes it again and draws */
   lazy_line[0] = 0;
   mm_set_log_hook(lazy_log);
   lazy_pass(&x.fr);
   mm_set_log_hook(NULL);
   mm_device_heap_stats(x.md, &hs);
   CHECK(x.fr.ok && idle_heaps(&x) == 1 && hs.makes == 2 && hs.bytes == HEAP_BYTES,
         "the next render pass makes the heap again and completes (%u heaps, made %u times)", idle_heaps(&x), hs.makes);
   CHECK(strstr(lazy_line, "tiler heap: " HEAP_MIB " MiB made again"), "and it says so: \"%s\"", lazy_line);
   lazy_pass(&x.fr);
   mm_device_heap_stats(x.md, &hs);
   CHECK(x.fr.ok && idle_heaps(&x) == 1 && hs.makes == 2, "the pass after it uses the same heap");

   /* the background: caches and heap */
   const uint64_t bg = mm_objects_background(x.dev);
   mm_device_heap_stats(x.md, &hs);
   CHECK(bg >= HEAP_BYTES && mm_objects_backgrounds(x.dev) == 1 && idle_heaps(&x) == 0 && hs.releases == 2,
         "entering the background gives the heap back (%llu bytes)", (unsigned long long)bg);
   CHECK(live_bytes(x.f) < (1u << 20), "a process in the background holds under 1 MiB beside its own textures "
         "(%llu bytes)", (unsigned long long)live_bytes(x.f));
   lazy_pass(&x.fr);
   CHECK(x.fr.ok && idle_heaps(&x) == 1, "back in front, the first pass makes it again");
   idle_close(&x);
}

static void
test_idle_heap_in_flight(void)
{
   CHECK(heap_stays_under_pass(), "a give-back asked for under a live render pass leaves the heap");
   CHECK(heap_goes_after_pass(), "and is done when that pass has ended");

   /* asked for under a pass, but another pass begins before the first ends: the process is drawing, the heap stays */
   struct idle_dev x;
   CHECK(idle_open(&x, true), "device: %s", mmd_last_error());
   NmbCommandBuffer *cb1 = NULL, *cb2 = NULL;
   NmbEncoder *e1 = idle_begin(&x, &cb1);
   struct mm_heap_stats hs;
   mm_device_heap_stats(x.md, &hs);
   CHECK(e1 && hs.users == 1, "an open render pass holds the heap (%u)", hs.users);
   mm_objects_trim(x.dev, "test: pressure under a pass");
   mm_device_heap_stats(x.md, &hs);
   CHECK(hs.release_wanted && idle_heaps(&x) == 1, "the give-back waits");
   const bool ok1 = idle_finish(e1, cb1);
   mm_device_heap_stats(x.md, &hs);
   CHECK(ok1 && idle_heaps(&x) == 0 && hs.releases == 1, "and is done at that pass's end");
   e1 = idle_begin(&x, &cb1);
   mm_objects_trim(x.dev, "test: pressure under a pass");
   NmbEncoder *e2 = NULL;
   const bool ended1 = e1 && mmd_encoder_end(e1);
   e2 = idle_begin(&x, &cb2);
   mm_device_heap_stats(x.md, &hs);
   CHECK(ended1 && e2 && !hs.release_wanted && hs.users == 2, "a pass begun meanwhile calls the give-back off "
         "(wanted %d, %u users)", hs.release_wanted, hs.users);
   const bool okb = mmd_command_buffer_commit(cb1) && mmd_command_buffer_wait(cb1, 5000) == 0;
   mmd_command_buffer_release(cb1);
   const bool ok2 = idle_finish(e2, cb2);
   mm_device_heap_stats(x.md, &hs);
   CHECK(okb && ok2 && idle_heaps(&x) == 1 && hs.users == 0 && hs.releases == 1 && hs.makes == 2,
         "both passes ended: the heap is still there (%u heaps, %u users, %u releases)", idle_heaps(&x), hs.users,
         hs.releases);
   idle_close(&x);
}

/* The trim thread: no commit for the deep-idle time gives the heap back; the first idle trim does not */
static void
test_idle_heap_deep(void)
{
   struct idle_dev x;
   CHECK(idle_open(&x, true), "device: %s", mmd_last_error());
   mm_objects_idle_trim_ms(x.dev, 100);
   mm_objects_idle_deep(x.dev, 0, MM_IDLE_DEEP_KEEP_PASS_DEFAULT, MM_IDLE_DEEP_KEEP_RES_DEFAULT);
   lazy_pass(&x.fr);
   uint64_t idle0 = 0;
   mm_objects_trim_stats(x.dev, &idle0, NULL, NULL);
   for (unsigned i = 0; i < 500; i++) {
      uint64_t idle = 0;
      mm_objects_trim_stats(x.dev, &idle, NULL, NULL);
      if (idle > idle0)
         break;
      usleep(10000);
   }
   uint64_t idle1 = 0;
   mm_objects_trim_stats(x.dev, &idle1, NULL, NULL);
   usleep(50000);
   CHECK(x.fr.ok && idle1 > idle0 && idle_heaps(&x) == 1, "the first idle trim (100 ms) keeps the heap");
   const uint64_t deep0 = mm_objects_trims_deep(x.dev);
   mm_objects_idle_deep(x.dev, 300, MM_IDLE_DEEP_KEEP_PASS_DEFAULT, MM_IDLE_DEEP_KEEP_RES_DEFAULT);
   for (unsigned i = 0; i < 1000 && (mm_objects_trims_deep(x.dev) == deep0 || idle_heaps(&x)); i++)
      usleep(10000);
   struct mm_heap_stats hs;
   mm_device_heap_stats(x.md, &hs);
   CHECK(mm_objects_trims_deep(x.dev) > deep0 && idle_heaps(&x) == 0 && hs.releases == 1,
         "the deep idle trim gives the heap back (%u heaps, %u releases)", idle_heaps(&x), hs.releases);
   lazy_pass(&x.fr);
   CHECK(x.fr.ok && idle_heaps(&x) == 1, "and the next pass makes it again");
   mm_objects_idle_deep(x.dev, MM_IDLE_DEEP_MS_DEFAULT, MM_IDLE_DEEP_KEEP_PASS_DEFAULT, MM_IDLE_DEEP_KEEP_RES_DEFAULT);
   idle_close(&x);
}

static void
test_idle_heap_twins(void)
{
   mm_idle_heap_mutation = 1; /* the heap freed under a live pass */
   CHECK(!heap_stays_under_pass(), "twin: with the heap freed whoever holds it, a live pass loses it");
   mm_idle_heap_mutation = 2; /* the waiting give-back forgotten */
   CHECK(!heap_goes_after_pass(), "twin: with the waiting give-back forgotten, the heap stays after the pass");
   mm_idle_heap_mutation = 0;
   CHECK(heap_stays_under_pass() && heap_goes_after_pass(), "and without the twins both hold again");
}

void
mm_test_lazy(void)
{
   test_default_is_eager();
   test_lazy_device();
   test_lazy_threads();
   test_lazy_close();
   test_lazy_twins();
   test_idle_heap_release(); /* on lazy devices */
   test_idle_heap_in_flight();
   test_idle_heap_deep();
   test_idle_heap_twins();
   lazy_switch(false); /* the tests after this one: the default */
   test_idle_heap_off();
   test_idle_heap_release(); /* and on devices whose heap is made at the open */
}
