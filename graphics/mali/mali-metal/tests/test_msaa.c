/* SPDX-License-Identifier: MIT */
/*
 * MM_MSAA=1: a pass of four samples a pixel whose colour is resolved at the store (MTLStoreActionMultisampleResolve),
 * on the fake GPU. What the encoder writes is read back from the fake GPU's memory and compared, field by field, with
 * what Mesa's genxml says Bifrost v6 reads:
 *   - the FRAMEBUFFER: 4 samples, the rotated 4x grid, the sample positions' address;
 *   - the RENDER_TARGET: written back averaged (MALI_MSAA_AVERAGE) into the one-sample resolve image;
 *   - the tiler context's sample pattern; the draw's RENDERER_STATE (multisample enable, once a pixel);
 *   - with a (tile buffer only) depth attachment, the extension's internal depth and no writeback.
 * pandecode decodes every chain. Broken-variant twins: the same checker over a damaged copy must report a problem.
 * With the switch off, and for what this slice does not have, the refusals by name.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "lib/pan_format.h"
#include "lib/pan_samples.h"

#define W 256
#define H 128
#define FMT_D32F 252
#define FMT_R32F 55

struct mfix {
   struct mm_fake_gpu *f;
   struct mm_device *dev;
   struct mm_bo resolve_bo, small_bo, r32_bo, vbo;
   struct mm_image *ms, *resolve, *small, *ms_r32, *r32, *ms_depth, *backed;
};

struct mrun {
   struct mfix *x;
   struct mm_pass_stats st;
   uint64_t vtc, frag;
   bool depth;
};

#define MPROBLEM(quiet, n, ...)                                                                                \
   do {                                                                                                         \
      (n)++;                                                                                                    \
      if (!(quiet)) {                                                                                           \
         fprintf(stderr, "  msaa: ");                                                                           \
         fprintf(stderr, __VA_ARGS__);                                                                          \
         fputc('\n', stderr);                                                                                   \
      }                                                                                                         \
   } while (0)

static uint8_t *
m_fbd(struct mm_fake_gpu *f, const struct mm_pass_stats *st)
{
   return mm_fake_gpu_cpu(f, st->fbd, 1024);
}

static unsigned
m_rt_offset(const uint8_t *fbd)
{
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   unsigned off = pan_size(FRAMEBUFFER);
   if (fb.has_zs_crc_extension)
      off = ALIGN_POT(off, pan_alignment(ZS_CRC_EXTENSION)) + pan_size(ZS_CRC_EXTENSION);
   return ALIGN_POT(off, pan_alignment(RENDER_TARGET));
}

/* the first tiler job of a chain */
static void *
m_tiler_job(struct mm_fake_gpu *f, uint64_t vtc)
{
   for (uint64_t va = vtc; va;) {
      void *job = mm_fake_gpu_cpu(f, va, pan_size(TILER_JOB));
      if (!job)
         return NULL;
      pan_section_unpack(job, COMPUTE_JOB, HEADER, h);
      if (h.type == MALI_JOB_TYPE_TILER)
         return job;
      va = h.next;
   }
   return NULL;
}

static void *
m_state(struct mm_fake_gpu *f, uint64_t vtc)
{
   void *job = m_tiler_job(f, vtc);
   if (!job)
      return NULL;
   pan_section_unpack(job, TILER_JOB, DRAW, d);
   return mm_fake_gpu_cpu(f, d.state, pan_size(RENDERER_STATE));
}

static void *
m_tiler_ctx(struct mm_fake_gpu *f, uint64_t vtc)
{
   void *job = m_tiler_job(f, vtc);
   if (!job)
      return NULL;
   pan_section_unpack(job, TILER_JOB, TILER, t);
   return mm_fake_gpu_cpu(f, t.address, pan_size(TILER_CONTEXT));
}

static unsigned
m_check(const struct mrun *r, bool quiet)
{
   unsigned n = 0;
   struct mm_fake_gpu *f = r->x->f;
   const uint8_t *fbd = m_fbd(f, &r->st);
   if (!fbd) {
      MPROBLEM(quiet, n, "no framebuffer descriptor");
      return n;
   }
   pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
   if (fb.width != W || fb.height != H)
      MPROBLEM(quiet, n, "framebuffer %ux%u", fb.width, fb.height);
   if (fb.sample_count != 4)
      MPROBLEM(quiet, n, "%u samples a pixel, not 4", fb.sample_count);
   if (fb.sample_pattern != MALI_SAMPLE_PATTERN_ROTATED_4X_GRID)
      MPROBLEM(quiet, n, "sample pattern %u, not the rotated 4x grid", fb.sample_pattern);
   const uint64_t positions = r->x->dev->sample_positions.gpu +
                              pan_sample_positions_offset(MALI_SAMPLE_PATTERN_ROTATED_4X_GRID);
   if (fb.sample_locations != positions)
      MPROBLEM(quiet, n, "sample positions at 0x%llx, not the 4x grid's 0x%llx", (unsigned long long)fb.sample_locations,
               (unsigned long long)positions);
   if (fb.render_target_count != 1)
      MPROBLEM(quiet, n, "%u render targets", fb.render_target_count);
   /* a tile of four samples: Mesa's tile size for 16 bytes a pixel of colour is at most 16x16 pixels */
   if (fb.effective_tile_size > 16 * 16)
      MPROBLEM(quiet, n, "tiles of %u pixels for four BGRA8 samples a pixel", fb.effective_tile_size);
   if (fb.has_zs_crc_extension != r->depth)
      MPROBLEM(quiet, n, "the Z/S extension is %s", fb.has_zs_crc_extension ? "there" : "not there");
   if (r->depth) {
      if (fb.z_internal_format != MALI_Z_INTERNAL_FORMAT_D32)
         MPROBLEM(quiet, n, "internal depth format %u", fb.z_internal_format);
      if (fb.z_write_enable || fb.s_write_enable)
         MPROBLEM(quiet, n, "a depth or stencil writeback of a tile-buffer-only attachment");
      if (fb.z_clear != 1.0f)
         MPROBLEM(quiet, n, "depth clear %f", fb.z_clear);
   }
   pan_cast_and_unpack(fbd + m_rt_offset(fbd), RENDER_TARGET, rt);
   if (rt.rgb.writeback_msaa != MALI_MSAA_AVERAGE)
      MPROBLEM(quiet, n, "the writeback's sampling mode is %u, not the average", rt.rgb.writeback_msaa);
   if (!rt.rgb.write_enable)
      MPROBLEM(quiet, n, "the resolve is not written");
   if (rt.rgb.writeback_buffer.base != r->x->resolve_bo.gpu)
      MPROBLEM(quiet, n, "the writeback is at 0x%llx, not the resolve image's 0x%llx",
               (unsigned long long)rt.rgb.writeback_buffer.base, (unsigned long long)r->x->resolve_bo.gpu);
   if (rt.rgb.writeback_buffer.row_stride != W * 4)
      MPROBLEM(quiet, n, "the writeback's row stride is %u", (unsigned)rt.rgb.writeback_buffer.row_stride);
   if (rt.rgb.writeback_block_format != MALI_BLOCK_FORMAT_LINEAR)
      MPROBLEM(quiet, n, "the writeback's block format is %u", rt.rgb.writeback_block_format);
   if (rt.rgb.internal_format != MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8)
      MPROBLEM(quiet, n, "internal colour format %u", rt.rgb.internal_format);

   const void *ctx = m_tiler_ctx(f, r->vtc);
   if (!ctx) {
      MPROBLEM(quiet, n, "no tiler context");
   } else {
      pan_cast_and_unpack(ctx, TILER_CONTEXT, t);
      if (t.sample_pattern != MALI_SAMPLE_PATTERN_ROTATED_4X_GRID)
         MPROBLEM(quiet, n, "the tiler's sample pattern is %u", t.sample_pattern);
      if (t.fb_width != W || t.fb_height != H)
         MPROBLEM(quiet, n, "the tiler's framebuffer is %ux%u", t.fb_width, t.fb_height);
   }
   const void *state = m_state(f, r->vtc);
   if (!state) {
      MPROBLEM(quiet, n, "no renderer state");
   } else {
      pan_cast_and_unpack(state, RENDERER_STATE, s);
      if (!s.multisample_misc.multisample_enable)
         MPROBLEM(quiet, n, "the draw's multisample enable is off");
      if (s.multisample_misc.sample_mask != 0xFFFF)
         MPROBLEM(quiet, n, "the draw's sample mask is 0x%x", s.multisample_misc.sample_mask);
      if (s.multisample_misc.evaluate_per_sample)
         MPROBLEM(quiet, n, "the fragment function runs once a sample");
      if (s.multisample_misc.depth_function != (r->depth ? MALI_FUNC_LESS : MALI_FUNC_ALWAYS))
         MPROBLEM(quiet, n, "depth function %u", s.multisample_misc.depth_function);
   }
   return n;
}

#define M_FB_MUT(name, stmt)                                                                                   \
   static void name(const struct mrun *r)                                                                       \
   {                                                                                                            \
      uint8_t *fbd = m_fbd(r->x->f, &r->st);                                                                    \
      pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);                                                     \
      stmt;                                                                                                     \
      MALI_FRAMEBUFFER_PARAMETERS_pack(pan_section_ptr(fbd, FRAMEBUFFER, PARAMETERS), &fb);                     \
   }
M_FB_MUT(mmut_one_sample, fb.sample_count = 1)
M_FB_MUT(mmut_pattern, fb.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED)
M_FB_MUT(mmut_positions, fb.sample_locations -= 64)
M_FB_MUT(mmut_z_write, fb.z_write_enable = true)

#define M_RT_MUT(name, stmt)                                                                                   \
   static void name(const struct mrun *r)                                                                       \
   {                                                                                                            \
      uint8_t *fbd = m_fbd(r->x->f, &r->st);                                                                    \
      uint8_t *p = fbd + m_rt_offset(fbd);                                                                      \
      pan_cast_and_unpack(p, RENDER_TARGET, rt);                                                                \
      stmt;                                                                                                     \
      /* the pack ORs the record's other readings (YUV, AFBC) over the RGB one: zero, so the change is what is written */ \
      memset(&rt.yuv, 0, sizeof(rt.yuv));                                                                       \
      memset(&rt.afbc_rgb, 0, sizeof(rt.afbc_rgb));                                                             \
      memset(&rt.afbc_yuv, 0, sizeof(rt.afbc_yuv));                                                             \
      MALI_RENDER_TARGET_pack((struct mali_render_target_packed *)p, &rt);                                      \
   }
M_RT_MUT(mmut_single, rt.rgb.writeback_msaa = MALI_MSAA_SINGLE)
M_RT_MUT(mmut_layered, rt.rgb.writeback_msaa = MALI_MSAA_LAYERED)
M_RT_MUT(mmut_base, rt.rgb.writeback_buffer.base += 4096)
M_RT_MUT(mmut_stride, rt.rgb.writeback_buffer.row_stride *= 4)
M_RT_MUT(mmut_unwritten, rt.rgb.write_enable = false)

static void
mmut_state(const struct mrun *r)
{
   void *p = m_state(r->x->f, r->vtc);
   pan_cast_and_unpack(p, RENDERER_STATE, s);
   s.multisample_misc.multisample_enable = false;
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)p, &s);
}

static void
mmut_per_sample(const struct mrun *r)
{
   void *p = m_state(r->x->f, r->vtc);
   pan_cast_and_unpack(p, RENDERER_STATE, s);
   s.multisample_misc.evaluate_per_sample = true;
   MALI_RENDERER_STATE_pack((struct mali_renderer_state_packed *)p, &s);
}

static void
mmut_tiler(const struct mrun *r)
{
   void *p = m_tiler_ctx(r->x->f, r->vtc);
   pan_cast_and_unpack(p, TILER_CONTEXT, t);
   t.sample_pattern = MALI_SAMPLE_PATTERN_SINGLE_SAMPLED;
   MALI_TILER_CONTEXT_pack((struct mali_tiler_context_packed *)p, &t);
}

struct mtwin {
   const char *name;
   void (*fn)(const struct mrun *);
};

static void
m_twins(const struct mrun *r, const struct mtwin *twins, unsigned n)
{
   struct mm_fake_gpu *f = r->x->f;
   for (unsigned i = 0; i < n; i++) {
      uint8_t *saved[MM_FAKE_MAX_BOS] = {0};
      for (unsigned b = 0; b < f->nr_bos; b++) {
         if (f->live[b]) {
            saved[b] = malloc(f->bos[b].size);
            memcpy(saved[b], f->bos[b].cpu, f->bos[b].size);
         }
      }
      twins[i].fn(r);
      CHECK(m_check(r, true) > 0, "twin \"%s\": the checker did not see it", twins[i].name);
      for (unsigned b = 0; b < f->nr_bos; b++) {
         if (saved[b]) {
            memcpy(f->bos[b].cpu, saved[b], f->bos[b].size);
            free(saved[b]);
         }
      }
      CHECK(m_check(r, true) == 0, "twin \"%s\": the chain is not as it was after the restore", twins[i].name);
   }
}

static bool
mfix_init(struct mfix *x)
{
   memset(x, 0, sizeof(*x));
   x->f = mm_fake_gpu_new();
   struct mm_gpu *g = &x->f->gpu;
   x->dev = mm_device_new(g);
   CHECK(x->dev, "device: %s", mm_last_error());
   if (!x->dev)
      return false;
   CHECK(g->ops->bo_new(g->impl, W * 4 * H, false, "resolve", &x->resolve_bo), "resolve");
   CHECK(g->ops->bo_new(g->impl, W * 4 * H, false, "small", &x->small_bo), "small");
   CHECK(g->ops->bo_new(g->impl, W * 4 * H, false, "r32", &x->r32_bo), "r32");
   CHECK(g->ops->bo_new(g->impl, 4096, false, "vertices", &x->vbo), "vbo");
   x->ms = mm_image_new(x->dev, MM_FMT_BGRA8_UNORM, W, H, 0, W * 4); /* the tile buffer only */
   x->resolve = mm_image_new(x->dev, MM_FMT_BGRA8_UNORM, W, H, x->resolve_bo.gpu, W * 4);
   x->small = mm_image_new(x->dev, MM_FMT_BGRA8_UNORM, W / 2, H / 2, x->small_bo.gpu, W * 2);
   x->backed = mm_image_new(x->dev, MM_FMT_BGRA8_UNORM, W, H, x->small_bo.gpu, W * 4);
   x->ms_r32 = mm_image_new(x->dev, FMT_R32F, W, H, 0, W * 4);
   x->r32 = mm_image_new(x->dev, FMT_R32F, W, H, x->r32_bo.gpu, W * 4);
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   memcpy(x->vbo.cpu, v, sizeof(v));
   CHECK(x->ms && x->resolve && x->small && x->backed && x->ms_r32 && x->r32, "images: %s", mm_last_error());
   return x->ms && x->resolve && x->small && x->backed && x->ms_r32 && x->r32;
}

static void
mfix_finish(struct mfix *x)
{
   mm_image_destroy(x->ms);
   mm_image_destroy(x->resolve);
   mm_image_destroy(x->small);
   mm_image_destroy(x->backed);
   mm_image_destroy(x->ms_r32);
   mm_image_destroy(x->r32);
   mm_image_destroy(x->ms_depth);
   mm_device_destroy(x->dev);
   mm_fake_gpu_destroy(x->f);
}

static struct mm_pipeline *
mpipeline(struct mfix *x, uint64_t color, uint64_t depth, uint32_t samples)
{
   struct mm_pipeline_desc pdesc = {
      .vs = MM_VS_POS_UV, .fs = MM_FS_SOLID, .color_formats = {color}, .attribute_count = 2,
      .attributes = {{29, 0, 0}, {29, 8, 0}}, .buffer_stride = {16}, .solid_color = {1, 0, 0, 1},
      .depth_format = depth, .sample_count = samples,
   };
   return mm_pipeline_new(x->dev, &pdesc);
}

static void
m_decode(struct mfix *x, uint64_t jc, const char *what, const char *must_show)
{
   char *text = NULL;
   const bool clean = jc && mm_test_decode(x->f, jc, &text);
   /* a tile-buffer-only depth: Mesa leaves the extension's two writeback records zero, and pandecode prints their
    * write format, 0, as invalid -- those lines are the emitter's */
   unsigned complaints = 0, absent = 0;
   for (const char *t = text; t && (t = strstr(t, "XXX")); t += 3)
      complaints++;
   for (const char *t = text; t && (t = strstr(t, "Write Format: XXX: INVALID")); t += 3)
      absent++;
   CHECK(text && (clean || complaints == absent) && !strstr(text, "unknown memory") && !strstr(text, "Incomplete job") &&
            !strstr(text, "overrun"),
         "pandecode of %s (%u complaints, %u an absent Z/S target's):\n%s", what, complaints, absent,
         text ? text : "(none)");
   mm_test_dump(what, text);
   if (must_show && text)
      CHECK(strstr(text, must_show), "pandecode of %s does not show \"%s\"", what, must_show);
   free(text);
}

/* k 0: colour alone; k 1: with a depth attachment in the tile buffer (MM_DEPTH) */
static void
test_msaa_resolve(unsigned k)
{
   struct mfix x;
   if (!mfix_init(&x))
      return;
   if (k)
      x.ms_depth = mm_image_new(x.dev, FMT_D32F, W, H, 0, W * 4);
   struct mm_pipeline *pipe = mpipeline(&x, MM_FMT_BGRA8_UNORM, k ? FMT_D32F : 0, 4);
   CHECK(pipe && (!k || x.ms_depth), "a pipeline of 4 samples: %s", mm_last_error());
   struct mm_pass_desc pd = {
      .colors = {{.image = x.ms, .load = MM_LOAD_CLEAR, .store = MM_STORE_RESOLVE, .resolve = x.resolve,
                  .clear = {0.25f, 0.5f, 0.75f, 1}}},
      .sample_count = 4,
   };
   if (k)
      pd.depth = (struct mm_pass_zs){.image = x.ms_depth, .load = MM_LOAD_CLEAR, .clear_depth = 1.0f};
   struct mm_pass *pass = pipe ? mm_pass_begin(x.dev, &pd) : NULL;
   CHECK(pass, "a pass of 4 samples: %s", mm_last_error());
   if (pass) {
      struct mm_draw d = {
         .pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
         .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
      };
      if (k) {
         struct mali_multisample_misc_packed ms;
         pan_pack(&ms, MULTISAMPLE_MISC, cfg) {
            cfg.depth_function = MALI_FUNC_LESS;
            cfg.depth_write_mask = true;
            cfg.fixed_function_near_discard = cfg.fixed_function_far_discard = true;
            cfg.fixed_function_depth_range_fixed = cfg.shader_depth_range_fixed = true;
         }
         struct mali_stencil_mask_misc_packed sm;
         pan_pack(&sm, STENCIL_MASK_MISC, cfg) {
            cfg.alpha_test_compare_function = MALI_FUNC_ALWAYS;
         }
         struct mali_stencil_packed st;
         pan_pack(&st, STENCIL, cfg) {
            cfg.compare_function = MALI_FUNC_ALWAYS;
         }
         d.zs = (struct mm_draw_zs){.set = true, .multisample_misc = ms.opaque[0], .stencil_mask_misc = sm.opaque[0],
                                    .stencil_front = st.opaque[0], .stencil_back = st.opaque[0]};
      }
      CHECK(mm_pass_draw(pass, &d), "draw: %s", mm_last_error());
      /* a pipeline of one sample does not draw into it */
      struct mm_pipeline *one = mpipeline(&x, MM_FMT_BGRA8_UNORM, k ? FMT_D32F : 0, 1);
      struct mm_draw d1 = d;
      d1.pipeline = one;
      CHECK(one && !mm_pass_draw(pass, &d1) && strstr(mm_last_error(), "sample count"),
            "a pipeline of one sample in a pass of four: %s", mm_last_error());
      struct mrun r = {.x = &x, .depth = k != 0};
      CHECK(mm_pass_end(pass, &r.vtc, &r.frag), "end: %s", mm_last_error());
      mm_pass_get_stats(pass, &r.st);
      m_decode(&x, r.vtc, "the multisampled draw", NULL);
      m_decode(&x, r.frag, "the multisampled fragment job", "Average");
      CHECK(m_check(&r, false) == 0, "the multisampled pass (%s) has problems", k ? "with depth" : "colour");
      static const struct mtwin twins[] = {
         {"one sample a pixel", mmut_one_sample},  {"single-sample pattern", mmut_pattern},
         {"sample positions moved", mmut_positions}, {"written back unresolved", mmut_single},
         {"written back layered", mmut_layered},    {"resolve moved", mmut_base},
         {"resolve's stride", mmut_stride},          {"resolve not written", mmut_unwritten},
         {"draw without multisampling", mmut_state}, {"function once a sample", mmut_per_sample},
         {"tiler single-sampled", mmut_tiler},
      };
      m_twins(&r, twins, ARRAY_SIZE(twins));
      if (k) {
         static const struct mtwin ztwin[] = {{"tile-buffer depth written back", mmut_z_write}};
         m_twins(&r, ztwin, 1);
      }
      mm_pass_destroy(pass);
      mm_pipeline_destroy(one);
   }
   mm_pipeline_destroy(pipe);
   mfix_finish(&x);
}

#define REFUSED(expr, what)                                                                                     \
   do {                                                                                                         \
      void *got_ = (expr);                                                                                      \
      CHECK(!got_ && strstr(mm_last_error(), what), "expected a refusal naming \"%s\": %s", what,              \
            got_ ? "(made)" : mm_last_error());                                                                 \
   } while (0)

static void
test_msaa_refusals(void)
{
   struct mfix x;
   if (!mfix_init(&x))
      return;
   struct mm_pass_desc ok = {
      .colors = {{.image = x.ms, .load = MM_LOAD_CLEAR, .store = MM_STORE_RESOLVE, .resolve = x.resolve}},
      .sample_count = 4,
   };
   struct mm_pass_desc pd = ok;
   pd.sample_count = 2;
   REFUSED(mm_pass_begin(x.dev, &pd), "a render pass of 2 samples");
   REFUSED(mpipeline(&x, MM_FMT_BGRA8_UNORM, 0, 8), "a render pipeline of 8 samples");
   pd = ok;
   pd.colors[0].image = x.backed; /* a 1-sample backed image in a 4-sample pass is refused */
   REFUSED(mm_pass_begin(x.dev, &pd), "not a 4-sample image");
   pd = ok;
   pd.colors[0].load = MM_LOAD_LOAD;
   REFUSED(mm_pass_begin(x.dev, &pd), "cannot be loaded");
   pd = ok;
   pd.colors[0].store = MM_STORE_STORE;
   REFUSED(mm_pass_begin(x.dev, &pd), "cannot be stored");
   pd = ok;
   pd.colors[0].resolve = NULL;
   REFUSED(mm_pass_begin(x.dev, &pd), "resolves into no image");
   pd = ok;
   pd.colors[0].resolve = x.ms;
   REFUSED(mm_pass_begin(x.dev, &pd), "resolves into a memoryless image");
   pd = ok;
   pd.colors[0].resolve = x.small;
   REFUSED(mm_pass_begin(x.dev, &pd), "resolves into a 128x64 image");
   pd = ok;
   pd.colors[0].resolve = x.r32;
   REFUSED(mm_pass_begin(x.dev, &pd), "resolves into an image of format");
   pd = ok;
   pd.colors[0].image = x.ms_r32;
   pd.colors[0].resolve = x.r32;
   REFUSED(mm_pass_begin(x.dev, &pd), "the hardware averages its blendable formats only");
   /* a resolve in a pass of one sample */
   pd = ok;
   pd.sample_count = 1;
   REFUSED(mm_pass_begin(x.dev, &pd), "store action 2");
   /* a don't-care store needs no resolve image: nothing leaves the pass */
   pd = ok;
   pd.colors[0].store = MM_STORE_DONT_CARE;
   pd.colors[0].resolve = NULL;
   struct mm_pass *pass = mm_pass_begin(x.dev, &pd);
   CHECK(pass, "a pass of 4 samples that stores nothing: %s", mm_last_error());
   if (pass)
      mm_pass_destroy(pass);

   /* the switch off: by name, and a pass or pipeline of one sample as ever */
   unsetenv("MM_MSAA");
   mm_switches_reread();
   REFUSED(mm_pass_begin(x.dev, &ok), "MM_MSAA=1 turns 4 on");
   REFUSED(mpipeline(&x, MM_FMT_BGRA8_UNORM, 0, 4), "MM_MSAA=1 turns 4 on");
   struct mm_pipeline *one = mpipeline(&x, MM_FMT_BGRA8_UNORM, 0, 1);
   CHECK(one, "switch off: a pipeline of one sample: %s", mm_last_error());
   mm_pipeline_destroy(one);
   setenv("MM_MSAA", "1", 1);
   mm_switches_reread();
   mfix_finish(&x);
}

/* Two-pass 4x MSAA on a backed 4-sample image: pass 1 stores all 4 samples (Layered), pass 2 loads all 4 samples via
 * pre-frame shader and resolves (Average) into resolve. */
static void
test_msaa_backed(void)
{
   struct mfix x;
   if (!mfix_init(&x))
      return;
   const uint64_t ms_sz = mm_image_size_msaa(MM_FMT_BGRA8_UNORM, W, H, 4);
   CHECK(ms_sz >= (uint64_t)W * H * 4 * 4, "4x MSAA image size %llu", (unsigned long long)ms_sz);
   struct mm_bo ms_bo = {0};
   CHECK(x.f->gpu.ops->bo_new(x.f->gpu.impl, ms_sz, false, "msaa4", &ms_bo), "ms_bo");
   struct mm_image *ms4 = mm_image_new_msaa(x.dev, MM_FMT_BGRA8_UNORM, W, H, 4, ms_bo.gpu);
   struct mm_pipeline *pipe = mpipeline(&x, MM_FMT_BGRA8_UNORM, 0, 4);
   CHECK(ms4 && pipe, "backed 4x MSAA image/pipeline: %s", mm_last_error());

   struct mm_pass_desc pd1 = {
      .colors = {{.image = ms4, .load = MM_LOAD_CLEAR, .store = MM_STORE_STORE, .clear = {0, 0.25f, 0.5f, 1}}},
      .sample_count = 4,
   };
   struct mm_pass *p1 = pipe ? mm_pass_begin(x.dev, &pd1) : NULL;
   struct mm_draw d = {
      .pipeline = pipe, .primitive = MM_PRIM_TRIANGLE_STRIP, .vertex_count = 4,
      .vertex_buffers = {x.vbo.gpu}, .vertex_buffer_size = {64},
   };
   uint64_t vtc1 = 0, frag1 = 0;
   CHECK(p1 && mm_pass_draw(p1, &d) && mm_pass_end(p1, &vtc1, &frag1), "pass 1 store MSAA: %s", mm_last_error());
   m_decode(&x, vtc1, "backed MSAA pass 1 vtc", NULL);
   m_decode(&x, frag1, "backed MSAA pass 1 frag", "Layered");

   struct mm_pass_desc pd2 = {
      .colors = {{.image = ms4, .load = MM_LOAD_LOAD, .store = MM_STORE_RESOLVE, .resolve = x.resolve}},
      .sample_count = 4,
   };
   struct mm_pass *p2 = pipe ? mm_pass_begin(x.dev, &pd2) : NULL;
   uint64_t vtc2 = 0, frag2 = 0;
   CHECK(p2 && mm_pass_draw(p2, &d) && mm_pass_end(p2, &vtc2, &frag2), "pass 2 load MSAA: %s", mm_last_error());
   m_decode(&x, vtc2, "backed MSAA pass 2 vtc", NULL);
   m_decode(&x, frag2, "backed MSAA pass 2 frag", "Average");
   struct mrun r2 = {.x = &x};
   mm_pass_get_stats(p2, &r2.st);
   const uint8_t *fbd = m_fbd(x.f, &r2.st);
   CHECK(fbd != NULL, "no fbd on pass 2");
   if (fbd) {
      pan_section_unpack(fbd, FRAMEBUFFER, PARAMETERS, fb);
      CHECK(fb.pre_frame_0 != 0, "pass 2 MM_LOAD_LOAD missing pre_frame_0 shader");
   }
   mm_pass_destroy(p1);
   mm_pass_destroy(p2);
   mm_pipeline_destroy(pipe);
   mm_image_destroy(ms4);
   x.f->gpu.ops->bo_free(x.f->gpu.impl, &ms_bo);
   mfix_finish(&x);
}

void
mm_test_msaa(void)
{
   const char *was = getenv("MM_MSAA"), *wasd = getenv("MM_DEPTH");
   char *keep = was ? strdup(was) : NULL, *keepd = wasd ? strdup(wasd) : NULL;
   setenv("MM_MSAA", "1", 1);
   setenv("MM_DEPTH", "1", 1);
   mm_switches_reread();
   test_msaa_resolve(0);
   test_msaa_resolve(1);
   test_msaa_backed();
   test_msaa_refusals();
   mm_test_msaa_abi(); /* the same through the mmd_ ABI */
   if (keep)
      setenv("MM_MSAA", keep, 1);
   else
      unsetenv("MM_MSAA");
   if (keepd)
      setenv("MM_DEPTH", keepd, 1);
   else
      unsetenv("MM_DEPTH");
   free(keep);
   free(keepd);
   mm_switches_reread();
}
