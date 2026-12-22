/* SPDX-License-Identifier: MIT */
/*
 * MM_MSAA=1 through the Metal object layer (the mmd_ ABI the frontend calls): a memoryless 2DMultisample texture of
 * four samples, a render pipeline of rasterSampleCount 4, and a pass of four samples whose colour leaves through
 * MTLStoreActionMultisampleResolve (and StoreAndMultisampleResolve) into a resolveTexture -- drawn, committed, and the
 * fragment job's framebuffer compared with the one the encoder writes for the same pass made directly (the core path
 * tests/test_msaa.c checks field by field). The refusals by name: 2 and 8 samples, a multisampled texture with memory,
 * a resolve without a texture or into a slice; and with the switch off, the three refusals as they were.
 * alphaToCoverageEnabled: the draw's RENDERER_STATE has the mask on (and forward pixel kill off) for that pipeline
 * only. Broken-variant twins: each checker below is run over a damaged copy (a field of the framebuffer changed; the switch
 * ignored; a sample count the encoder takes) and must report a problem.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

#define AW 64
#define AH 64
#define ML (3ull << 4) /* MTLResourceStorageModeMemoryless */

/* What a pass of four samples resolved at the store comes to in the job chains: the fields both paths must agree on */
struct msig {
   unsigned width, height, samples, pattern, rts;
   uint64_t locations;
   unsigned rt_msaa, rt_write, rt_internal, rt_block, rt_stride;
   uint64_t rt_base;
   unsigned tiler_pattern;
   unsigned ms_enable, sample_mask, per_sample;
};

static bool
msig_read(struct mm_fake_gpu *f, uint64_t fbd_va, uint64_t vtc, struct msig *s)
{
   memset(s, 0, sizeof(*s));
   const uint8_t *fbd = mm_fake_gpu_cpu(f, fbd_va, 1024);
   if (!fbd)
      return false;
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   s->width = fb.width;
   s->height = fb.height;
   s->samples = fb.sample_count;
   s->pattern = fb.sample_pattern;
   s->rts = fb.render_target_count;
   s->locations = fb.sample_locations;
   unsigned off = pan_size(FRAMEBUFFER);
   if (fb.has_zs_crc_extension)
      off = ALIGN_POT(off, pan_alignment(ZS_CRC_EXTENSION)) + pan_size(ZS_CRC_EXTENSION);
   off = ALIGN_POT(off, pan_alignment(RENDER_TARGET));
   pan_cast_and_unpack(fbd + off, RENDER_TARGET, rt);
   s->rt_msaa = rt.rgb.writeback_msaa;
   s->rt_write = rt.rgb.write_enable;
   s->rt_internal = rt.rgb.internal_format;
   s->rt_block = rt.rgb.writeback_block_format;
   s->rt_stride = rt.rgb.writeback_buffer.row_stride;
   s->rt_base = rt.rgb.writeback_buffer.base;
   for (uint64_t va = vtc; va;) {
      const void *job = mm_fake_gpu_cpu(f, va, pan_size(TILER_JOB));
      if (!job)
         return false;
      pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
      if (h.type == MALI_JOB_TYPE_TILER) {
         pan_section_unpack(job, TILER_JOB, TILER, t);
         const void *ctx = mm_fake_gpu_cpu(f, t.address, pan_size(TILER_CONTEXT));
         pan_section_unpack(job, TILER_JOB, DRAW, d);
         const void *st = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
         if (!ctx || !st)
            return false;
         pan_cast_and_unpack(ctx, TILER_CONTEXT, tc);
         s->tiler_pattern = tc.sample_pattern;
         pan_cast_and_unpack(st, RENDERER_STATE, r);
         s->ms_enable = r.multisample_misc.multisample_enable;
         s->sample_mask = r.multisample_misc.sample_mask;
         s->per_sample = r.multisample_misc.evaluate_per_sample;
         return true;
      }
      va = h.next;
   }
   return false;
}

#define SPROBLEM(quiet, n, ...)                                                                                \
   do {                                                                                                         \
      (n)++;                                                                                                    \
      if (!(quiet)) {                                                                                           \
         fprintf(stderr, "  msaa abi: ");                                                                       \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

/* the object layer's pass (o) against the core path's (c), and against what a pass of four samples resolved into
 * `resolve` is */
static unsigned
msig_check(const struct msig *o, const struct msig *c, uint64_t resolve, bool quiet)
{
   unsigned n = 0;
#define SAME(field)                                                                                             \
   if (o->field != c->field)                                                                                    \
      SPROBLEM(quiet, n, #field ": the object layer's %llu, the encoder's %llu", (unsigned long long)o->field,   \
               (unsigned long long)c->field);
   SAME(width) SAME(height) SAME(samples) SAME(pattern) SAME(rts) SAME(locations) SAME(rt_msaa) SAME(rt_write)
   SAME(rt_internal) SAME(rt_block) SAME(rt_stride) SAME(rt_base) SAME(tiler_pattern) SAME(ms_enable)
   SAME(sample_mask) SAME(per_sample)
#undef SAME
   if (o->samples != 4 || o->pattern != MALI_SAMPLE_PATTERN_ROTATED_4X_GRID ||
       o->tiler_pattern != MALI_SAMPLE_PATTERN_ROTATED_4X_GRID)
      SPROBLEM(quiet, n, "%u samples, patterns %u/%u: not four on the rotated grid", o->samples, o->pattern,
               o->tiler_pattern);
   if (o->rt_msaa != MALI_MSAA_AVERAGE || !o->rt_write || o->rt_base != resolve)
      SPROBLEM(quiet, n, "the writeback: mode %u, write %u, at 0x%llx (the resolve texture is at 0x%llx)", o->rt_msaa,
               o->rt_write, (unsigned long long)o->rt_base, (unsigned long long)resolve);
   if (!o->ms_enable || o->per_sample)
      SPROBLEM(quiet, n, "the draw: multisample %u, once a sample %u", o->ms_enable, o->per_sample);
   return n;
}

struct stwin {
   const char *name;
   void (*fn)(struct msig *);
};
static void st_one(struct msig *s) { s->samples = 1; }
static void st_pattern(struct msig *s) { s->pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED; }
static void st_positions(struct msig *s) { s->locations -= 64; }
static void st_single(struct msig *s) { s->rt_msaa = MALI_MSAA_SINGLE; }
static void st_base(struct msig *s) { s->rt_base += 4096; }
static void st_unwritten(struct msig *s) { s->rt_write = 0; }
static void st_tiler(struct msig *s) { s->tiler_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED; }
static void st_state(struct msig *s) { s->ms_enable = 0; }
static void st_per_sample(struct msig *s) { s->per_sample = 1; }

/* The objects one test makes */
struct afix {
   NmbDevice *dev;
   NmbBuffer *vbo, *ubo, *rbuf;
   NmbTexture *tex, *resolve, *ms;
   NmbSampler *smp;
   NmbLibrary *lib, *lib2;
   NmbFunction *vs, *fs;
   struct NmbRenderPipelineDescriptor *rpd;
   NmbQueue *q;
};

static NmbTexture *
ms_texture(NmbDevice *dev, uint64_t samples, uint64_t options)
{
   struct NmbTextureDescriptor td = {.type = 4, .format = 80, .width = AW, .height = AH, .levels = 1,
                                     .samples = samples, .options = options};
   return mmd_texture_new(dev, &td);
}

static NmbRenderPipeline *
ms_pipeline(struct afix *x, uint64_t samples)
{
   x->rpd->samples = samples;
   return x->vs && x->fs ? mmd_render_pipeline_new(x->dev, x->rpd) : NULL;
}

static bool
afix_init(struct afix *x)
{
   memset(x, 0, sizeof(*x));
   x->dev = mmd_device_open("fake", NULL);
   CHECK(x->dev, "device: %s", mmd_last_error());
   if (!x->dev)
      return false;
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   x->vbo = mmd_buffer_new(x->dev, sizeof(v), 0, v);
   const float tint[8] = {0, 0, 0, 0, 1, 0.5f, 0.25f, 1};
   x->ubo = mmd_buffer_new(x->dev, sizeof(tint), 0, tint);
   x->rbuf = mmd_buffer_new(x->dev, AW * 4 * AH, 0, NULL);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = AW, .height = AH, .levels = 1, .samples = 1};
   x->tex = mmd_texture_new(x->dev, &td);
   /* the resolve texture over a buffer: its address is the buffer's, what the writeback must point at */
   x->resolve = x->rbuf ? mmd_texture_new_on_buffer(x->rbuf, &td, 0, AW * 4, false) : NULL;
   struct NmbSamplerDescriptor sd = {.min_filter = 1, .mag_filter = 1, .normalized = 1, .lod_max = 1000};
   x->smp = mmd_sampler_new(x->dev, &sd);
   x->lib = mmd_library_new(x->dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   x->lib2 = mmd_library_new(x->dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   x->vs = x->lib ? mmd_function_new(x->lib, "mm_tint_vs") : NULL;
   x->fs = x->lib2 ? mmd_function_new(x->lib2, "mm_tint_fs") : NULL;
   x->rpd = calloc(1, sizeof(*x->rpd));
   x->rpd->vertex = x->vs;
   x->rpd->fragment = x->fs;
   x->rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
   x->rpd->vertex_inputs = 1;
   x->rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   x->rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   x->rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   x->q = mmd_queue_new(x->dev);
   const bool ok = x->vbo && x->ubo && x->rbuf && x->tex && x->resolve && x->smp && x->vs && x->fs && x->q;
   CHECK(ok, "objects: %s", mmd_last_error());
   return ok;
}

static void
afix_finish(struct afix *x)
{
   free(x->rpd);
   mmd_queue_release(x->q);
   mmd_function_release(x->vs);
   mmd_function_release(x->fs);
   mmd_library_release(x->lib);
   mmd_library_release(x->lib2);
   mmd_sampler_release(x->smp);
   mmd_texture_release(x->ms);
   mmd_texture_release(x->resolve);
   mmd_texture_release(x->tex);
   mmd_buffer_release(x->rbuf);
   mmd_buffer_release(x->ubo);
   mmd_buffer_release(x->vbo);
   mmd_device_release(x->dev);
}

static bool
abi_draw(NmbEncoder *enc, NmbRenderPipeline *rp, struct afix *x)
{
   const float offset[2] = {0, 0};
   return mmd_render_set_pipeline(enc, rp) && mmd_encoder_set_buffer(enc, 1, x->vbo, 0, 0) &&
          mmd_encoder_set_texture(enc, 2, x->tex, 0) && mmd_encoder_set_sampler(enc, 2, x->smp, 0) &&
          mmd_encoder_set_bytes(enc, 1, offset, sizeof(offset), 1) && mmd_encoder_set_buffer(enc, 2, x->ubo, 16, 0) &&
          mmd_render_draw(enc, 4, 0, 4, 1, 0);
}

/* The same pass made with the encoder directly (tests/test_msaa.c's path): a memoryless image, the resolve image at
 * the resolve texture's memory, a built-in pipeline of four samples, one draw */
static bool
core_sig(struct afix *x, struct msig *s)
{
   struct mm_device *mdev = mm_objects_mm_device(x->dev);
   struct mm_fake_gpu *f = mm_objects_fake_gpu(x->dev);
   const uint64_t at = mmd_buffer_gpu_address(x->rbuf);
   struct mm_image *ms = mm_image_new(mdev, MM_FMT_BGRA8_UNORM, AW, AH, 0, AW * 4);
   struct mm_image *res = mm_image_new(mdev, MM_FMT_BGRA8_UNORM, AW, AH, at, AW * 4);
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_SOLID, .color_formats = {MM_FMT_BGRA8_UNORM}, .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16}, .solid_color = {1, 0, 0, 1}, .sample_count = 4,
   };
   struct mm_pipeline *p = ms && res ? mm_pipeline_new(mdev, &pdesc) : NULL;
   struct mm_pass_desc pd = {
      .colors = {{.image = ms, .load = MM_LOAD_CLEAR, .store = MM_STORE_RESOLVE, .resolve = res}},
      .sample_count = 4,
   };
   struct mm_pass *pass = p ? mm_pass_begin(mdev, &pd) : NULL;
   bool ok = false;
   if (pass) {
      struct mm_draw d = {
         .pipeline = p, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
         .vertex_buffers = {mmd_buffer_gpu_address(x->vbo)}, .vertex_buffer_size = {64},
      };
      uint64_t vtc = 0, frag = 0;
      struct mm_pass_stats st;
      ok = mm_pass_draw(pass, &d) && mm_pass_end(pass, &vtc, &frag);
      if (ok) {
         mm_pass_get_stats(pass, &st);
         ok = msig_read(f, st.fbd, vtc, s);
      }
      mm_pass_destroy(pass);
   }
   CHECK(ok, "the core path's pass of four samples: %s", mm_last_error());
   mm_pipeline_destroy(p);
   mm_image_destroy(ms);
   mm_image_destroy(res);
   return ok;
}

/* store: MTLStoreActionMultisampleResolve (2) or StoreAndMultisampleResolve (3) */
static void
test_msaa_abi_resolve(uint64_t store)
{
   struct afix x;
   if (!afix_init(&x)) {
      afix_finish(&x);
      return;
   }
   x.ms = ms_texture(x.dev, 4, ML);
   CHECK(x.ms, "a memoryless 2DMultisample texture of 4 samples: %s", mmd_last_error());
   NmbRenderPipeline *rp = ms_pipeline(&x, 4);
   CHECK(rp, "a render pipeline of 4 samples: %s", mmd_last_error());
   NmbRenderPipeline *one = ms_pipeline(&x, 1);
   CHECK(one, "a render pipeline of one sample: %s", mmd_last_error());
   NmbCommandBuffer *cb = mmd_command_buffer_new(x.q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = x.ms, .load = 2, .store = store, .clear = {0.25, 0.5, 0.75, 1},
                                                .resolve_texture = x.resolve};
   pass->width = AW;
   pass->height = AH;
   NmbEncoder *enc = x.ms && rp ? mmd_render_encoder_new(cb, pass) : NULL;
   CHECK(enc, "a render pass of 4 samples (store action %llu): %s", (unsigned long long)store, mmd_last_error());
   if (enc) {
      CHECK(abi_draw(enc, rp, &x), "a draw of 4 samples: %s", mmd_last_error());
      CHECK(!abi_draw(enc, one, &x) && strstr(mmd_last_error(), "sample count"),
            "a pipeline of one sample in a pass of four: %s", mmd_last_error());
      CHECK(mmd_encoder_end(enc), "end: %s", mmd_last_error());
   }
   CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0, "commit: %s", mmd_last_error());
   struct mm_fake_gpu *f = mm_objects_fake_gpu(x.dev);
   CHECK(f && f->nr_submits == 1, "one submission (%u)", f ? f->nr_submits : 0);
   if (enc && f && f->nr_submits == 1) {
      const uint64_t vtc = f->submits[0].vtc_jc, frag = f->submits[0].frag_jc;
      char *text = NULL;
      CHECK(mm_test_decode(f, vtc, &text), "pandecode of the object layer's draw:\n%s", text ? text : "(none)");
      free(text);
      text = NULL;
      CHECK(mm_test_decode(f, frag, &text) && text && strstr(text, "Average"),
            "pandecode of the object layer's fragment job (the average):\n%s", text ? text : "(none)");
      free(text);
      const void *job = mm_fake_gpu_cpu(f, frag, pan_size(FRAGMENT_JOB));
      struct msig o, c;
      bool got = job != NULL;
      if (got) {
         pan_section_unpack(job, FRAGMENT_JOB, PAYLOAD, payload);
         got = msig_read(f, payload.framebuffer & ~0x3full, vtc, &o);
      }
      CHECK(got, "the object layer's framebuffer and draw");
      if (got && core_sig(&x, &c)) {
         const uint64_t at = mmd_buffer_gpu_address(x.rbuf);
         CHECK(msig_check(&o, &c, at, false) == 0, "the object layer's pass of four samples is not the encoder's");
         static const struct stwin twins[] = {
            {"one sample a pixel", st_one},        {"single-sample pattern", st_pattern},
            {"sample positions moved", st_positions}, {"written back unresolved", st_single},
            {"resolve moved", st_base},             {"resolve not written", st_unwritten},
            {"tiler single-sampled", st_tiler},     {"draw without multisampling", st_state},
            {"function once a sample", st_per_sample},
         };
         for (unsigned i = 0; i < ARRAY_SIZE(twins); i++) {
            struct msig bad = o;
            twins[i].fn(&bad);
            CHECK(msig_check(&bad, &c, at, true) > 0, "twin \"%s\": the checker did not see it", twins[i].name);
         }
      }
   }
   mmd_command_buffer_release(cb);
   free(pass);
   mmd_render_pipeline_release(rp);
   mmd_render_pipeline_release(one);
   afix_finish(&x);
}

/* With MM_MSAA=1: each of `counts` (other than 4) refused by name, for the texture and the pipeline */
static unsigned
count_problems(struct afix *x, const uint64_t *counts, unsigned n_counts, bool quiet)
{
   unsigned n = 0;
   for (unsigned i = 0; i < n_counts; i++) {
      NmbTexture *t = ms_texture(x->dev, counts[i], ML);
      if (t || !strstr(mmd_last_error(), "multisampled texture"))
         SPROBLEM(quiet, n, "a 2DMultisample texture of %llu samples: %s", (unsigned long long)counts[i],
                  t ? "made" : mmd_last_error());
      mmd_texture_release(t);
      char want[64];
      snprintf(want, sizeof(want), "a render pipeline of %llu samples", (unsigned long long)counts[i]);
      NmbRenderPipeline *rp = ms_pipeline(x, counts[i]);
      if (rp || !strstr(mmd_last_error(), want))
         SPROBLEM(quiet, n, "a pipeline of %llu samples: %s", (unsigned long long)counts[i],
                  rp ? "made" : mmd_last_error());
      mmd_render_pipeline_release(rp);
   }
   return n;
}

/* With the switch off: the three refusals SpringBoard's log shows, by the names they had */
static unsigned
off_problems(struct afix *x, bool quiet)
{
   unsigned n = 0;
   NmbTexture *t = ms_texture(x->dev, 4, ML);
   if (t || !strstr(mmd_last_error(), "texture type 4 format 80") || !strstr(mmd_last_error(), "M3: 2D or 1D"))
      SPROBLEM(quiet, n, "switch off: a 2DMultisample texture: %s", t ? "made" : mmd_last_error());
   mmd_texture_release(t);
   NmbRenderPipeline *rp = ms_pipeline(x, 4);
   if (rp || !strstr(mmd_last_error(), "this render pipeline (M2: no depth/stencil, one sample"))
      SPROBLEM(quiet, n, "switch off: a pipeline of 4 samples: %s", rp ? "made" : mmd_last_error());
   mmd_render_pipeline_release(rp);
   NmbCommandBuffer *cb = mmd_command_buffer_new(x->q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = x->tex, .load = 2, .store = 1};
   pass->width = AW;
   pass->height = AH;
   pass->samples = 4;
   NmbEncoder *enc = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   if (enc || !strstr(mmd_last_error(), "this render pass: more than one sample a pixel"))
      SPROBLEM(quiet, n, "switch off: a pass of 4 samples: %s", enc ? "made" : mmd_last_error());
   if (enc)
      mmd_encoder_discard(enc);
   mmd_command_buffer_release(cb);
   free(pass);
   return n;
}

static void
test_msaa_abi_refusals(void)
{
   struct afix x;
   if (!afix_init(&x)) {
      afix_finish(&x);
      return;
   }
   static const uint64_t bad[] = {2, 8}, good[] = {4};
   CHECK(count_problems(&x, bad, ARRAY_SIZE(bad), false) == 0, "2 or 8 samples not refused by name");
   /* twin: the same checker over the count the encoder takes must report it made */
   CHECK(count_problems(&x, good, 1, true) > 0, "twin \"4 samples\": the count checker did not see it");

   /* A Private or Shared 2DMultisample texture (MapKit allocates Private 4x MSAA colour targets and loads/stores them
    * across passes) now has memory: load/store/resolve work across passes, while CPU bytes and sampling remain refused. */
   NmbTexture *t = ms_texture(x.dev, 4, 0 /* shared */);
   CHECK(t, "a Shared 2DMultisample texture: %s", mmd_last_error());
   mmd_texture_release(t);
   t = ms_texture(x.dev, 4, 2ull << 4 /* private */);
   CHECK(t, "a Private 2DMultisample texture: %s", mmd_last_error());
   NmbRenderPipeline *ms_rp = ms_pipeline(&x, 4);
   CHECK(ms_rp, "4-sample ABI pipeline: %s", mmd_last_error());
   if (t && ms_rp) {
      uint8_t px[AW * 4];
      const uint64_t region[6] = {0, 0, 0, AW, 1, 1};
      CHECK(!mmd_texture_get_bytes(t, px, AW * 4, 0, sizeof(px), region, 0, 0), "getBytes of a Private 2DMultisample");
      NmbCommandBuffer *pcb = mmd_command_buffer_new(x.q);
      struct NmbRenderPassDescriptor *pp = calloc(1, sizeof(*pp));
      pp->colors[0] = (struct NmbPassAttachment){.texture = t, .load = 2, .store = 1};
      pp->width = AW;
      pp->height = AH;
      NmbEncoder *pe = pcb ? mmd_render_encoder_new(pcb, pp) : NULL;
      CHECK(pe && abi_draw(pe, ms_rp, &x) && mmd_encoder_end(pe),
            "a pass that stores a Private 2DMultisample texture: %s", mmd_last_error());
      pp->colors[0] = (struct NmbPassAttachment){.texture = t, .load = 1, .store = 2, .resolve_texture = x.resolve};
      NmbEncoder *pe2 = pcb ? mmd_render_encoder_new(pcb, pp) : NULL;
      CHECK(pe2 && abi_draw(pe2, ms_rp, &x) && mmd_encoder_end(pe2),
            "a pass that loads and resolves a Private 2DMultisample texture: %s", mmd_last_error());
      CHECK(mmd_command_buffer_commit(pcb) && mmd_command_buffer_wait(pcb, 1000) == 0,
            "two-pass Private 2DMultisample commit: %s", mmd_last_error());
      struct NmbRenderPassDescriptor *sp = calloc(1, sizeof(*sp));
      sp->colors[0] = (struct NmbPassAttachment){.texture = x.resolve, .load = 2, .store = 1};
      NmbCommandBuffer *scb = mmd_command_buffer_new(x.q);
      NmbEncoder *se = scb ? mmd_render_encoder_new(scb, sp) : NULL;
      CHECK(se && !mmd_encoder_set_texture(se, 2, t, 0) && strstr(mmd_last_error(), "no memory to sample"),
            "a function sampling a Private 2DMultisample texture: %s", mmd_last_error());
      if (se)
         mmd_encoder_discard(se);
      mmd_command_buffer_release(scb);
      free(sp);
      free(pp);
      mmd_command_buffer_release(pcb);
   }
   mmd_render_pipeline_release(ms_rp);
   mmd_texture_release(t);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = AW, .height = AH, .levels = 1, .samples = 4,
                                     .options = ML};
   t = mmd_texture_new(x.dev, &td);
   CHECK(!t && strstr(mmd_last_error(), "multisampled texture of type 2"), "a 2D texture of 4 samples: %s",
         t ? "made" : mmd_last_error());
   mmd_texture_release(t);

   /* the pass: a resolve without a texture, into a slice, attachments that disagree */
   x.ms = ms_texture(x.dev, 4, ML);
   td.samples = 1;
   NmbTexture *ml1 = mmd_texture_new(x.dev, &td); /* a memoryless texture of one sample */
   CHECK(x.ms && ml1, "textures: %s", mmd_last_error());
   NmbCommandBuffer *cb = mmd_command_buffer_new(x.q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = x.ms, .load = 2, .store = 2};
   pass->width = AW;
   pass->height = AH;
   CHECK(!mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "resolves into no image"),
         "a multisample resolve without a resolve texture: %s", mmd_last_error());
   pass->colors[0].resolve_texture = x.resolve;
   pass->colors[0].resolve_slice = 1;
   CHECK(!mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "resolves into a texture of type 2"),
         "a resolve into slice 1: %s", mmd_last_error());
   pass->colors[0].resolve_slice = 0;
   pass->colors[1] = (struct NmbPassAttachment){.texture = ml1, .load = 2, .store = 0};
   CHECK(!mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "attachments are of 4 and 1 samples"),
         "attachments of 4 and 1 samples: %s", mmd_last_error());
   pass->colors[1] = (struct NmbPassAttachment){0};
   pass->samples = 2;
   CHECK(!mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "of 2 and 4 samples"),
         "defaultRasterSampleCount 2 over a texture of 4: %s", mmd_last_error());
   /* a resolve in a pass of one sample stays refused as before */
   pass->samples = 0;
   pass->colors[0].texture = x.tex;
   CHECK(!mmd_render_encoder_new(cb, pass) && strstr(mmd_last_error(), "store 2"),
         "a resolve in a pass of one sample: %s", mmd_last_error());
   /* a don't-care store of four samples needs no resolve texture */
   pass->colors[0] = (struct NmbPassAttachment){.texture = x.ms, .load = 2, .store = 0};
   NmbEncoder *enc = mmd_render_encoder_new(cb, pass);
   CHECK(enc, "a pass of 4 samples that stores nothing: %s", mmd_last_error());
   if (enc)
      mmd_encoder_discard(enc);
   mmd_command_buffer_release(cb);
   free(pass);
   mmd_texture_release(ml1);

   /* the switch off: the refusals as they were; twin: the same checker with the switch on (a driver that ignored
    * it) must report each as made */
   unsetenv("MM_MSAA");
   mm_switches_reread();
   CHECK(off_problems(&x, false) == 0, "switch off: not the refusals as they were");
   setenv("MM_MSAA", "1", 1);
   mm_switches_reread();
   CHECK(off_problems(&x, true) == 3, "twin \"the switch ignored\": the checker did not see all three");
   afix_finish(&x);
}

/* alphaToCoverageEnabled: what a draw's RENDERER_STATE says. MercuryPosterExtension's celosia layers are drawn
 * unblended at two samples (four here) with their opacity as alpha; with the mask off a layer of opacity 0 wrote its
 * colour over what was under it. */
struct a2c_sig {
   unsigned a2c, fpk, ms_enable;
};

/* the RENDERER_STATEs of the first `n` tiler jobs in `vtc` */
static unsigned
a2c_read(struct mm_fake_gpu *f, uint64_t vtc, struct a2c_sig *s, unsigned n)
{
   unsigned got = 0;
   for (uint64_t va = vtc; va && got < n;) {
      const void *job = mm_fake_gpu_cpu(f, va, pan_size(TILER_JOB));
      if (!job)
         break;
      pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
      if (h.type == MALI_JOB_TYPE_TILER) {
         pan_section_unpack(job, TILER_JOB, DRAW, d);
         const void *st = mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
         if (!st)
            break;
         pan_cast_and_unpack(st, RENDERER_STATE, r);
         s[got].a2c = r.stencil_mask_misc.alpha_to_coverage;
         s[got].fpk = r.properties.allow_forward_pixel_to_kill;
         s[got].ms_enable = r.multisample_misc.multisample_enable;
         got++;
      }
      va = h.next;
   }
   return got;
}

/* the draw of the pipeline with alphaToCoverageEnabled (on) and the one without (off) */
static unsigned
a2c_check(const struct a2c_sig *on, const struct a2c_sig *off, bool quiet)
{
   unsigned n = 0;
   if (!on->a2c)
      SPROBLEM(quiet, n, "alphaToCoverageEnabled: the draw's alpha_to_coverage is off");
   if (on->fpk)
      SPROBLEM(quiet, n, "alphaToCoverageEnabled: forward pixel kill on (what is under a dropped sample must stay)");
   if (off->a2c)
      SPROBLEM(quiet, n, "a pipeline without alpha-to-coverage: the draw's alpha_to_coverage is on");
   if (!on->ms_enable || !off->ms_enable)
      SPROBLEM(quiet, n, "multisample %u/%u", on->ms_enable, off->ms_enable);
   return n;
}

static void
test_msaa_abi_a2c(void)
{
   struct afix x;
   if (!afix_init(&x)) {
      afix_finish(&x);
      return;
   }
   x.ms = ms_texture(x.dev, 4, ML);
   x.rpd->alpha_to_coverage = 1;
   NmbRenderPipeline *on = ms_pipeline(&x, 4);
   CHECK(on, "a pipeline of 4 samples with alpha-to-coverage: %s", mmd_last_error());
   x.rpd->alpha_to_coverage = 0;
   NmbRenderPipeline *off = ms_pipeline(&x, 4);
   CHECK(off, "a pipeline of 4 samples without: %s", mmd_last_error());
   NmbCommandBuffer *cb = mmd_command_buffer_new(x.q);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = x.ms, .load = 2, .store = 2, .clear = {0, 0, 0, 0},
                                                .resolve_texture = x.resolve};
   pass->width = AW;
   pass->height = AH;
   NmbEncoder *enc = x.ms && on && off ? mmd_render_encoder_new(cb, pass) : NULL;
   CHECK(enc, "a render pass of 4 samples: %s", mmd_last_error());
   if (enc) {
      CHECK(abi_draw(enc, on, &x) && abi_draw(enc, off, &x), "the two draws: %s", mmd_last_error());
      CHECK(mmd_encoder_end(enc), "end: %s", mmd_last_error());
   }
   CHECK(mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0, "commit: %s", mmd_last_error());
   struct mm_fake_gpu *f = mm_objects_fake_gpu(x.dev);
   struct a2c_sig s[2];
   const bool got = enc && f && f->nr_submits == 1 && a2c_read(f, f->submits[0].vtc_jc, s, 2) == 2;
   CHECK(got, "the two draws' renderer states");
   if (got) {
      char *text = NULL;
      CHECK(mm_test_decode(f, f->submits[0].vtc_jc, &text) && text && strstr(text, "Alpha-to-coverage: true"),
            "pandecode of the draws (alpha to coverage):\n%s", text ? text : "(none)");
      free(text);
      CHECK(a2c_check(&s[0], &s[1], false) == 0, "alpha-to-coverage is not the pipeline's");
      /* twins: the encoder as it was (the mask hard-coded off), forward pixel kill left on, the mask on for all */
      struct a2c_sig b0 = s[0], b1 = s[1];
      b0.a2c = 0;
      CHECK(a2c_check(&b0, &s[1], true) > 0, "twin \"the mask hard-coded off\": the checker did not see it");
      b0 = s[0];
      b0.fpk = 1;
      CHECK(a2c_check(&b0, &s[1], true) > 0, "twin \"forward pixel kill on\": the checker did not see it");
      b1.a2c = 1;
      CHECK(a2c_check(&s[0], &b1, true) > 0, "twin \"the mask on for every pipeline\": the checker did not see it");
   }
   mmd_command_buffer_release(cb);
   free(pass);
   mmd_render_pipeline_release(on);
   mmd_render_pipeline_release(off);
   afix_finish(&x);
}

void
mm_test_msaa_abi(void)
{
   test_msaa_abi_resolve(2);
   test_msaa_abi_resolve(3);
   test_msaa_abi_a2c();
   test_msaa_abi_refusals();
}
