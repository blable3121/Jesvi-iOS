/* SPDX-License-Identifier: MIT */
/*
 * mmtest depth W H: the phone test of MM_DEPTH=1 (depth and stencil attachments), every picture against the CPU's.
 * Run as `MM_DEPTH=1 mmtest depth 128 64`; without the switch the first texture is refused and the program says so
 * (exit 3), which is the check that the switch is off by default.
 *
 * All draws are rectangles whose edges lie on pixel columns (W a multiple of 4), at one depth each (the vertex
 * function writes z = 0, the viewport's znear is the depth), in a single colour (mm_tint_fs over a white texture), so
 * the rasterisation rule and filtering do not matter and the GPU's values must be the CPU's exactly.
 *
 *   pass A  colour cleared black, Depth32Float cleared 0.5, Stencil8 cleared 0, all stored
 *     1  x in [0, 3W/4)   red    depth 0.25   Less, write                          -> passes
 *     2  x in [W/4, W)    green  depth 0.375  Less, write; stencil Always, depth-fail IncrementClamp, pass Replace(5)
 *                                              -> fails over draw 1 (stencil 1), passes right of it (stencil 5)
 *     3  everywhere       blue   no depth test; stencil Equal 1                    -> the strip where draw 2 failed
 *   pass B  all three loaded (the pre-frame shaders)
 *     4  the upper half   yellow depth 0.3    Greater, no write; stencil NotEqual 1 -> x in [0, W/4) only
 *   pass C  depth only, Depth16Unorm cleared 1
 *     5  x in [0, W/4)      depth 0.25, Less, write
 *     6  x in [W/4, W/2)    depth 0.25 and setDepthBias 8 units       -> 8 steps of the 16-bit buffer behind draw 5
 *     7  x in [W/2, 3W/4)   depth 0.75
 *   pass D  colour, sampling pass C's depth texture: red = depth
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mali_metal.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

int mmtest_depth(NmbDevice *dev, NmbQueue *q, uint32_t w, uint32_t h, bool fake);

enum { D_BGRA8 = 80, D_RGBA8 = 70, D_D16 = 250, D_D32F = 252, D_S8 = 253, D_STRIP = 4 };

static uint32_t
depth_fnv(const void *p, size_t n)
{
   uint32_t hsh = 2166136261u;
   for (size_t i = 0; i < n; i++)
      hsh = (hsh ^ ((const uint8_t *)p)[i]) * 16777619u;
   return hsh;
}

static int
depth_run(NmbCommandBuffer *cb)
{
   if (!mmd_command_buffer_commit(cb) || mmd_command_buffer_wait(cb, 5000) != 0) {
      fprintf(stderr, "mali-metal: commit: %s\n", mmd_last_error());
      return 1;
   }
   if (mmd_command_buffer_status(cb) != 4) {
      char err[256];
      mmd_command_buffer_error(cb, err, sizeof(err));
      fprintf(stderr, "mali-metal: the command buffer failed (status %llu): %s\n",
              (unsigned long long)mmd_command_buffer_status(cb), err);
      return 1;
   }
   return 0;
}

/* BGRA8's word for (r, g, b, 1) */
static uint32_t
depth_word(unsigned r, unsigned g, unsigned b)
{
   return 0xff000000u | r << 16 | g << 8 | b;
}

struct depth_draw {
   NmbDepthStencil *ds;
   unsigned quad; /* which rectangle of the vertex buffer */
   float tint[4];
   double z;
   uint32_t ref;
   float bias;
};

static bool
depth_draws(NmbEncoder *enc, NmbRenderPipeline *p, NmbBuffer *vbo, NmbTexture *tex, NmbSampler *smp, uint32_t w,
            uint32_t h, const struct depth_draw *d, unsigned n)
{
   static const float zero[2];
   bool ok = enc && mmd_render_set_pipeline(enc, p) && mmd_encoder_set_buffer(enc, 1, vbo, 0, 0) &&
             mmd_encoder_set_bytes(enc, 1, zero, sizeof(zero), 1) && mmd_encoder_set_texture(enc, 2, tex, 0) &&
             mmd_encoder_set_sampler(enc, 2, smp, 0);
   for (unsigned i = 0; ok && i < n; i++) {
      const double vp[6] = {0, 0, w, h, d[i].z, 1};
      ok = mmd_render_set_viewport(enc, vp) && mmd_encoder_set_bytes(enc, 2, d[i].tint, 16, 0) &&
           (!d[i].ds || (mmd_render_set_depth_stencil(enc, d[i].ds) &&
                         mmd_render_set_stencil_reference(enc, d[i].ref, d[i].ref) &&
                         mmd_render_set_depth_bias(enc, d[i].bias, 0, 0))) &&
           mmd_render_draw(enc, D_STRIP, d[i].quad * 4, 4, 1, 0);
   }
   return ok && mmd_encoder_end(enc);
}

static NmbRenderPipeline *
depth_pipeline(NmbDevice *dev, NmbFunction *vs, NmbFunction *fs, uint64_t colour, uint64_t z, uint64_t s)
{
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = vs;
   rpd->fragment = fs;
   if (colour)
      rpd->colors[0] = (struct NmbColorAttachment){.format = colour, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 0};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 0};
   rpd->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   rpd->depth_format = z;
   rpd->stencil_format = s;
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, rpd);
   free(rpd);
   return p;
}

int
mmtest_depth(NmbDevice *dev, NmbQueue *q, uint32_t w, uint32_t h, bool fake)
{
   int rc = 1;
   const uint32_t q1 = w / 4, q2 = w / 2, q3 = 3 * (w / 4);
   printf("mali-metal: mmtest depth %ux%u (MM_DEPTH %s)\n", w, h, mm_switch_depth() ? "on" : "off");
   if (w % 4 || h % 2) {
      fprintf(stderr, "mali-metal: depth: W a multiple of 4 and H even, please\n");
      return 2;
   }
   struct NmbTextureDescriptor td = {.type = 2, .format = D_D32F, .width = w, .height = h, .levels = 1, .samples = 1,
                                     .usage = 5};
   NmbTexture *z = mmd_texture_new(dev, &td);
   if (!z) {
      printf("mali-metal: mmtest depth: a Depth32Float texture is refused (%s): %s\n", mmd_last_error(),
             mm_switch_depth() ? "FAIL" : "as it must be with the switch off");
      return mm_switch_depth() ? 1 : 3;
   }
   td.format = D_S8;
   NmbTexture *s = mmd_texture_new(dev, &td);
   td.format = D_D16;
   NmbTexture *z16 = mmd_texture_new(dev, &td);
   td.format = D_BGRA8;
   NmbTexture *c = mmd_texture_new(dev, &td), *c2 = mmd_texture_new(dev, &td);
   td = (struct NmbTextureDescriptor){.type = 2, .format = D_RGBA8, .width = 64, .height = 64, .levels = 1, .samples = 1};
   NmbTexture *white = mmd_texture_new(dev, &td);
   struct NmbSamplerDescriptor sd = {.min_filter = 0, .mag_filter = 0, .normalized = 1, .lod_max = 1000};
   NmbSampler *smp = mmd_sampler_new(dev, &sd);
   NmbLibrary *lv = mmd_library_new(dev, mm_tint_vs_bc, mm_tint_vs_bc_size, true);
   NmbLibrary *lf = mmd_library_new(dev, mm_tint_fs_bc, mm_tint_fs_bc_size, true);
   NmbFunction *vs = lv ? mmd_function_new(lv, "mm_tint_vs") : NULL, *fs = lf ? mmd_function_new(lf, "mm_tint_fs") : NULL;
   NmbRenderPipeline *pzs = vs && fs ? depth_pipeline(dev, vs, fs, D_BGRA8, D_D32F, D_S8) : NULL;
   NmbRenderPipeline *pz = vs && fs ? depth_pipeline(dev, vs, fs, 0, D_D16, 0) : NULL;
   NmbRenderPipeline *pc = vs && fs ? depth_pipeline(dev, vs, fs, D_BGRA8, 0, 0) : NULL;
   /* compare functions: Less 1, Equal 2, Greater 4, NotEqual 5, Always 7; operations: Keep 0, Replace 2,
    * IncrementClamp 3 */
   const struct NmbStencil nil = {.compare = 7, .read_mask = 0xff, .write_mask = 0xff};
   const struct NmbStencil count = {.compare = 7, .depth_failure = 3, .pass = 2, .read_mask = 0xff, .write_mask = 0xff};
   const struct NmbStencil equal = {.compare = 2, .read_mask = 0xff, .write_mask = 0xff};
   const struct NmbStencil differs = {.compare = 5, .read_mask = 0xff, .write_mask = 0xff};
   const struct NmbDepthStencilDescriptor d1 = {.compare = 1, .write = 1, .front = nil, .back = nil};
   const struct NmbDepthStencilDescriptor d2 = {.compare = 1, .write = 1, .front = count, .back = count};
   const struct NmbDepthStencilDescriptor d3 = {.compare = 7, .write = 0, .front = equal, .back = equal};
   const struct NmbDepthStencilDescriptor d4 = {.compare = 4, .write = 0, .front = differs, .back = differs};
   NmbDepthStencil *ds1 = mmd_depth_stencil_new(dev, &d1), *ds2 = mmd_depth_stencil_new(dev, &d2);
   NmbDepthStencil *ds3 = mmd_depth_stencil_new(dev, &d3), *ds4 = mmd_depth_stencil_new(dev, &d4);
   /* the rectangles, as strips of (position, uv): 0 [0, 3W/4), 1 [W/4, W), 2 all, 3 the upper half, 4 [0, W/4),
    * 5 [W/4, W/2), 6 [W/2, 3W/4) */
   const float rects[7][4] = {{0, 0, q3, h}, {q1, 0, w, h}, {0, 0, w, h}, {0, 0, w, h / 2},
                              {0, 0, q1, h}, {q1, 0, q2, h}, {q2, 0, q3, h}};
   float verts[7 * 16];
   for (unsigned i = 0; i < 7; i++)
      for (unsigned k = 0; k < 4; k++) {
         const float px = rects[i][k & 1 ? 2 : 0], py = rects[i][k & 2 ? 3 : 1];
         float *v = &verts[i * 16 + k * 4];
         v[0] = 2.0f * px / w - 1.0f;
         v[1] = 1.0f - 2.0f * py / h;
         v[2] = px / w;
         v[3] = py / h;
      }
   NmbBuffer *vbo = mmd_buffer_new(dev, sizeof(verts), 0, verts);
   const size_t px_count = (size_t)w * h;
   uint32_t *got = malloc(px_count * 4), *want = malloc(px_count * 4), *ones = malloc(64 * 64 * 4);
   const uint64_t all[6] = {0, 0, 0, w, h, 1}, r64[6] = {0, 0, 0, 64, 64, 1};
   if (!s || !z16 || !c || !c2 || !white || !smp || !pzs || !pz || !pc || !ds1 || !ds2 || !ds3 || !ds4 || !vbo || !got ||
       !want || !ones) {
      fprintf(stderr, "mali-metal: depth: setup: %s\n", mmd_last_error());
      goto out;
   }
   memset(ones, 0xff, 64 * 64 * 4);
   if (!mmd_texture_replace(white, r64, 0, 0, ones, 256, 0, 64 * 64 * 4)) {
      fprintf(stderr, "mali-metal: depth: setup: %s\n", mmd_last_error());
      goto out;
   }
   const char *nothing = fake ? " (fake GPU: nothing executes)" : "";
   unsigned bad[6] = {0};
   int faults = 0;

   /* pass A */
   {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
      pass->width = w;
      pass->height = h;
      pass->colors[0] = (struct NmbPassAttachment){.texture = c, .load = 2, .store = 1, .clear = {0, 0, 0, 1}};
      pass->depth = (struct NmbPassAttachment){.texture = z, .load = 2, .store = 1, .clear = {0.5}};
      pass->stencil = (struct NmbPassAttachment){.texture = s, .load = 2, .store = 1, .clear = {0}};
      const struct depth_draw d[] = {
         {ds1, 0, {1, 0, 0, 1}, 0.25, 0, 0},
         {ds2, 1, {0, 1, 0, 1}, 0.375, 5, 0},
         {ds3, 2, {0, 0, 1, 1}, 0.0, 1, 0},
      };
      int f = !depth_draws(mmd_render_encoder_new(cb, pass), pzs, vbo, white, smp, w, h, d, 3);
      if (f)
         fprintf(stderr, "mali-metal: depth: pass A: %s\n", mmd_last_error());
      else
         f = depth_run(cb);
      faults |= f;
      mmd_command_buffer_release(cb);
      free(pass);
      /* the colour */
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++)
            want[y * w + x] = x < q1 ? depth_word(255, 0, 0) : x < q3 ? depth_word(0, 0, 255) : depth_word(0, 255, 0);
      memset(got, 0x5a, px_count * 4);
      if (!mmd_texture_get_bytes(c, got, w * 4, px_count * 4, px_count * 4, all, 0, 0))
         faults = 1;
      for (size_t i = 0; i < px_count; i++)
         bad[0] += got[i] != want[i];
      printf("mali-metal: depth: pass A colour: %u of %zu pixels differ (checksum %08x, the CPU's %08x)%s\n", bad[0],
             px_count, depth_fnv(got, px_count * 4), depth_fnv(want, px_count * 4), nothing);
      /* the depth buffer, bit for bit */
      float *fg = (float *)got, *fw = (float *)want;
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++)
            fw[y * w + x] = x < q3 ? 0.25f : 0.375f;
      memset(got, 0x5a, px_count * 4);
      if (!mmd_texture_get_bytes(z, got, w * 4, px_count * 4, px_count * 4, all, 0, 0))
         faults = 1;
      for (size_t i = 0; i < px_count; i++)
         bad[1] += memcmp(&fg[i], &fw[i], 4) != 0;
      printf("mali-metal: depth: pass A depth: %u of %zu values differ (at x 0 %.6f, at x %u %.6f; checksum %08x, the "
             "CPU's %08x)%s\n", bad[1], px_count, fg[0], w - 1, fg[w - 1], depth_fnv(got, px_count * 4),
             depth_fnv(want, px_count * 4), nothing);
      /* the stencil buffer */
      uint8_t *sg = (uint8_t *)got, *sw = (uint8_t *)want;
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++)
            sw[y * w + x] = x < q1 ? 0 : x < q3 ? 1 : 5;
      memset(got, 0x5a, px_count);
      if (!mmd_texture_get_bytes(s, got, w, px_count, px_count, all, 0, 0))
         faults = 1;
      for (size_t i = 0; i < px_count; i++)
         bad[2] += sg[i] != sw[i];
      printf("mali-metal: depth: pass A stencil: %u of %zu values differ (at x 0 %u, at x %u %u, at x %u %u; checksum "
             "%08x, the CPU's %08x)%s\n", bad[2], px_count, sg[0], q1, sg[q1], w - 1, sg[w - 1], depth_fnv(got, px_count),
             depth_fnv(want, px_count), nothing);
   }

   /* pass B: everything loaded */
   {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
      pass->width = w;
      pass->height = h;
      pass->colors[0] = (struct NmbPassAttachment){.texture = c, .load = 1, .store = 1};
      pass->depth = (struct NmbPassAttachment){.texture = z, .load = 1, .store = 0};
      pass->stencil = (struct NmbPassAttachment){.texture = s, .load = 1, .store = 0};
      const struct depth_draw d[] = {{ds4, 3, {1, 1, 0, 1}, 0.3, 1, 0}};
      int f = !depth_draws(mmd_render_encoder_new(cb, pass), pzs, vbo, white, smp, w, h, d, 1);
      if (f)
         fprintf(stderr, "mali-metal: depth: pass B: %s\n", mmd_last_error());
      else
         f = depth_run(cb);
      faults |= f;
      mmd_command_buffer_release(cb);
      free(pass);
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++)
            want[y * w + x] = x < q1 ? (y < h / 2 ? depth_word(255, 255, 0) : depth_word(255, 0, 0))
                              : x < q3 ? depth_word(0, 0, 255) : depth_word(0, 255, 0);
      memset(got, 0x5a, px_count * 4);
      if (!mmd_texture_get_bytes(c, got, w * 4, px_count * 4, px_count * 4, all, 0, 0))
         faults = 1;
      for (size_t i = 0; i < px_count; i++)
         bad[3] += got[i] != want[i];
      printf("mali-metal: depth: pass B (depth and stencil loaded): %u of %zu pixels differ (checksum %08x, the CPU's "
             "%08x)%s\n", bad[3], px_count, depth_fnv(got, px_count * 4), depth_fnv(want, px_count * 4), nothing);
   }

   /* pass C: depth only; pass D: its depth texture sampled */
   {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
      pass->width = w;
      pass->height = h;
      pass->depth = (struct NmbPassAttachment){.texture = z16, .load = 2, .store = 1, .clear = {1.0}};
      const struct depth_draw d[] = {
         {ds1, 4, {1, 1, 1, 1}, 0.25, 0, 0},
         {ds1, 5, {1, 1, 1, 1}, 0.25, 0, 8},
         {ds1, 6, {1, 1, 1, 1}, 0.75, 0, 0},
      };
      int f = !depth_draws(mmd_render_encoder_new(cb, pass), pz, vbo, white, smp, w, h, d, 3);
      if (f)
         fprintf(stderr, "mali-metal: depth: pass C: %s\n", mmd_last_error());
      else
         f = depth_run(cb);
      faults |= f;
      mmd_command_buffer_release(cb);
      memset(got, 0x5a, px_count * 2);
      if (!mmd_texture_get_bytes(z16, got, w * 2, px_count * 2, px_count * 2, all, 0, 0))
         faults = 1;
      /* 0.25 is 16383.75 steps and 0.75 49151.25: the nearest step or the one below; the bias exactly 8 steps */
      const uint16_t *g16 = (const uint16_t *)got;
      const unsigned base = g16[0], biased = g16[q1], far = g16[q2];
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++) {
            const unsigned v = g16[y * w + x];
            bad[4] += x < q1 ? v != base || (v != 16383 && v != 16384) : x < q2 ? v != base + 8
                      : x < q3 ? v != far || (v != 49151 && v != 49152) : v != 65535;
         }
      printf("mali-metal: depth: pass C (depth only, Depth16Unorm): %u of %zu values differ (0.25 is %u, with "
             "setDepthBias 8 %u: %d steps; 0.75 is %u; cleared %u)%s\n", bad[4], px_count, base, biased,
             (int)biased - (int)base, far, g16[w - 1], nothing);

      cb = mmd_command_buffer_new(q);
      memset(pass, 0, sizeof(*pass));
      pass->width = w;
      pass->height = h;
      pass->colors[0] = (struct NmbPassAttachment){.texture = c2, .load = 2, .store = 1, .clear = {0, 0, 0, 1}};
      const struct depth_draw dd[] = {{NULL, 2, {1, 1, 1, 1}, 0.0, 0, 0}};
      f = !depth_draws(mmd_render_encoder_new(cb, pass), pc, vbo, z16, smp, w, h, dd, 1);
      if (f)
         fprintf(stderr, "mali-metal: depth: pass D: %s\n", mmd_last_error());
      else
         f = depth_run(cb);
      faults |= f;
      mmd_command_buffer_release(cb);
      free(pass);
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++)
            want[y * w + x] = depth_word(x < q2 ? 64 : x < q3 ? 191 : 255, 0, 0);
      memset(got, 0x5a, px_count * 4);
      if (!mmd_texture_get_bytes(c2, got, w * 4, px_count * 4, px_count * 4, all, 0, 0))
         faults = 1;
      for (size_t i = 0; i < px_count; i++)
         bad[5] += got[i] != want[i];
      printf("mali-metal: depth: pass D (the depth texture sampled): %u of %zu pixels differ (checksum %08x, the CPU's "
             "%08x)%s\n", bad[5], px_count, depth_fnv(got, px_count * 4), depth_fnv(want, px_count * 4), nothing);
   }
   const bool same = !bad[0] && !bad[1] && !bad[2] && !bad[3] && !bad[4] && !bad[5];
   if (faults)
      printf("mali-metal: mmtest depth: FAIL (a pass was refused or faulted)\n");
   else if (fake)
      printf("mali-metal: mmtest depth: encoded (fake GPU: no picture to compare)\n");
   else
      printf("mali-metal: mmtest depth: %s\n", same ? "PASS" : "FAIL");
   rc = faults || (!fake && !same) ? 1 : 0;
out:
   free(got);
   free(want);
   free(ones);
   mmd_buffer_release(vbo);
   mmd_depth_stencil_release(ds1);
   mmd_depth_stencil_release(ds2);
   mmd_depth_stencil_release(ds3);
   mmd_depth_stencil_release(ds4);
   mmd_render_pipeline_release(pzs);
   mmd_render_pipeline_release(pz);
   mmd_render_pipeline_release(pc);
   mmd_function_release(vs);
   mmd_function_release(fs);
   mmd_library_release(lv);
   mmd_library_release(lf);
   mmd_sampler_release(smp);
   mmd_texture_release(white);
   mmd_texture_release(c);
   mmd_texture_release(c2);
   mmd_texture_release(z16);
   mmd_texture_release(s);
   mmd_texture_release(z);
   return rc;
}
