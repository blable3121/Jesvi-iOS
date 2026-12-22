/* SPDX-License-Identifier: MIT */
/*
 * mmtest pictures [NAME...]: what a GPU draws and computes, feature by feature, each against the CPU's answer. Small
 * passes of 64x64 pixels, most of them into RGBA32Float so a value is seen as it is and not as a byte of it:
 *
 *   sample    every colour format the library makes a texture of, sampled by a kernel and by a fragment function
 *   target    every colour format it makes a pipeline for: drawn into, then loaded and blended over
 *   blend     fixed-function blending: every factor on both sides, every operation, write masks
 *   shapes    points, lines, strips, triangles, 16- and 32-bit indices, strip restarts, base vertex, instances, culling
 *   sampler   every address mode with nearest and linear filtering, coordinates from -1 to 2; the levels of a mip chain
 *   types     1D, 2D, array, cube and 3D textures; a vertex function's; a function's own sampler; the null texture
 *   compute   threadgroup memory and barriers, private arrays, written textures, a kernel with calls
 *   msaa      four samples a pixel, resolved at the store (MM_MSAA=1)
 *   afbc      compressed targets: drawn, loaded, sampled, odd sizes
 *   clip      [[clip_distance]], device buffers read and written by a pass, scissors, viewports
 *   heavy     200,000 small triangles in one pass, and a pass of 2,000 draws
 *
 * Exit 0: every picture right. The fake GPU executes nothing, so there only the calls are checked.
 */
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "util/format/u_format.h"
#include "util/format_srgb.h"
#include "util/half_float.h"

#include "mali_metal.h"
#include "mmt_tables.h"
#include "mm_tri_air.h"
#include "mmd_abi.h"

int mmtest_pictures(NmbDevice *dev, NmbQueue *q, char **names, int count, bool fake);

enum { N = 64, RGBA8 = 70, BGRA8 = 80, RGBA16F = 115, RGBA32F = 125, RGBA32U = 123, R32F = 55, FLOAT2 = 29 };
enum { POINT, LINE, LINE_STRIP, TRIANGLE, STRIP };

static NmbDevice *dev;
static NmbQueue *q;
static bool fake;
static unsigned bad_tests, tests;
static const char *group;
static unsigned only; /* MM_PICTURES_FORMAT: one MTLPixelFormat of sample and target */

static void __attribute__((format(printf, 2, 3)))
report(bool ok, const char *fmt, ...)
{
   char text[400];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(text, sizeof(text), fmt, ap);
   va_end(ap);
   tests++;
   bad_tests += !ok;
   if (!ok || getenv("MM_PICTURES_ALL"))
      printf("%s %s: %s\n", ok ? "  ok " : "WRONG", group, text);
}

/* ---- the shared pieces ---- */

static NmbFunction *
fn(const char *name, const void *bc, size_t size)
{
   NmbLibrary *l = mmd_library_new(dev, bc, size, true);
   NmbFunction *f = l ? mmd_function_new(l, name) : NULL;
   if (!f)
      report(false, "function %s: %s", name, mmd_last_error());
   return f;
}
#define FN(name) fn(#name, name##_bc, name##_bc_size)

static NmbTexture *
tex(uint64_t type, uint64_t format, uint64_t w, uint64_t h, uint64_t depth, uint64_t levels, uint64_t layers, uint64_t usage)
{
   struct NmbTextureDescriptor d = {.type = type, .format = format, .width = w, .height = h, .depth = depth,
                                    .levels = levels, .samples = 1, .array_length = layers, .usage = usage};
   return mmd_texture_new(dev, &d);
}

static NmbSampler *
sampler(unsigned filter, unsigned mip, unsigned address, unsigned border)
{
   struct NmbSamplerDescriptor d = {.min_filter = filter, .mag_filter = filter, .mip_filter = mip, .s_address = address,
                                    .t_address = address, .r_address = address, .border_color = border,
                                    .normalized = 1, .lod_max = 1000};
   return mmd_sampler_new(dev, &d);
}

static struct NmbRenderPipelineDescriptor *
rpd(NmbFunction *vs, NmbFunction *fs, uint64_t format, bool inputs)
{
   struct NmbRenderPipelineDescriptor *d = calloc(1, sizeof(*d));
   d->vertex = vs;
   d->fragment = fs;
   d->colors[0] = (struct NmbColorAttachment){.format = format, .write_mask = 0xf};
   if (inputs) {
      d->vertex_inputs = 1;
      d->attributes[0] = (struct NmbVertexAttribute){FLOAT2, 0, 0};
      d->attributes[1] = (struct NmbVertexAttribute){FLOAT2, 8, 0};
      d->layouts[0] = (struct NmbVertexLayout){16, 1, 1};
   }
   return d;
}

static NmbRenderPipeline *
pipe_free(struct NmbRenderPipelineDescriptor *d)
{
   NmbRenderPipeline *p = mmd_render_pipeline_new(dev, d);
   free(d);
   return p;
}

static NmbEncoder *
pass_on(NmbCommandBuffer *cb, NmbTexture *t, bool load, const double clear[4])
{
   struct NmbTextureDescriptor d;
   mmd_texture_describe(t, &d);
   struct NmbRenderPassDescriptor *p = calloc(1, sizeof(*p));
   p->width = d.width;
   p->height = d.height;
   p->samples = 1;
   p->colors[0] = (struct NmbPassAttachment){.texture = t, .load = load ? 1 : 2, .store = 1};
   if (clear)
      memcpy(p->colors[0].clear, clear, sizeof(p->colors[0].clear));
   NmbEncoder *e = mmd_render_encoder_new(cb, p);
   free(p);
   return e;
}

static bool
run(NmbCommandBuffer *cb, bool ok, const char *what)
{
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 20000) == 0;
   if (ok && mmd_command_buffer_status(cb) != 4) {
      char err[256];
      mmd_command_buffer_error(cb, err, sizeof(err));
      report(false, "%s: the GPU said: %s", what, err);
      ok = false;
   } else if (!ok)
      report(false, "%s: %s", what, mmd_last_error());
   mmd_command_buffer_release(cb);
   return ok;
}

/* a texture's level read back as floats */
static float (*pixels(NmbTexture *t, unsigned w, unsigned h, unsigned level, unsigned slice))[4]
{
   struct NmbTextureDescriptor d;
   mmd_texture_describe(t, &d);
   const enum pipe_format f = (enum pipe_format)mmt_pipe_format(d.format);
   const size_t row = (size_t)util_format_get_stride(f, w), n = row * util_format_get_nblocksy(f, h);
   uint8_t *raw = calloc(1, n);
   float(*out)[4] = calloc((size_t)w * h, sizeof(*out));
   const uint64_t r[6] = {0, 0, 0, w, h, 1};
   if (!mmd_texture_get_bytes(t, raw, row, 0, n, r, level, slice))
      report(false, "reading a texture of format %llu back: %s", (unsigned long long)d.format, mmd_last_error());
   else
      util_format_read_4(f, out, w * 16, raw, row, 0, 0, w, h);
   free(raw);
   return out;
}

static float
rnd(void)
{
   static uint32_t s = 12345;
   s = s * 1664525u + 1013904223u;
   return (float)(s >> 8) / 16777216.0f;
}

/* counts pixels off by more than `tol` (absolute up to 1, relative past it), says the first */
static unsigned
differ(float (*got)[4], float (*want)[4], unsigned w, unsigned h, float tol, char *first, size_t size)
{
   unsigned bad = 0;
   first[0] = 0;
   for (unsigned i = 0; i < w * h; i++) {
      bool off = false;
      for (unsigned c = 0; c < 4; c++)
         off |= !(fabsf(got[i][c] - want[i][c]) <= tol * fmaxf(1.0f, fabsf(want[i][c])));
      if (off && !bad++)
         snprintf(first, size, "at %u,%u got (%g %g %g %g), want (%g %g %g %g)", i % w, i / w, got[i][0], got[i][1],
                  got[i][2], got[i][3], want[i][0], want[i][1], want[i][2], want[i][3]);
   }
   return bad;
}

static void
judge(NmbTexture *t, float (*want)[4], float tol, const char *fmt, ...)
{
   char text[200], first[240];
   va_list ap;
   va_start(ap, fmt);
   vsnprintf(text, sizeof(text), fmt, ap);
   va_end(ap);
   struct NmbTextureDescriptor d;
   mmd_texture_describe(t, &d);
   float(*got)[4] = pixels(t, d.width, d.height, 0, 0);
   const unsigned bad = differ(got, want, d.width, d.height, tol, first, sizeof(first));
   report(fake || !bad, "%s: %u of %u pixels wrong %s", text, bad, (unsigned)(d.width * d.height), first);
   free(got);
}

/* a rectangle in pixels of an NxN target as a strip of (position, uv) */
static void
rect(float *v, float x0, float y0, float x1, float y1, float u0, float v0, float u1, float v1)
{
   for (unsigned k = 0; k < 4; k++) {
      v[k * 4 + 0] = 2.0f * (k & 1 ? x1 : x0) / N - 1.0f;
      v[k * 4 + 1] = 1.0f - 2.0f * (k & 2 ? y1 : y0) / N;
      v[k * 4 + 2] = k & 1 ? u1 : u0;
      v[k * 4 + 3] = k & 2 ? v1 : v0;
   }
}

static struct {
   NmbFunction *tri_vs, *tri_fs, *tint_vs, *tint_fs;
   NmbTexture *white, *noise, *out;
   float noise_px[N * N][4];
   NmbSampler *near;
   NmbBuffer *full;
   NmbRenderPipeline *copy; /* the noise or any texture, 1:1 into RGBA32Float */
} g;

static const float zero2[2], ones4[4] = {1, 1, 1, 1};

static bool
setup(void)
{
   const uint64_t r[6] = {0, 0, 0, N, N, 1};
   float v[16];
   rect(v, 0, 0, N, N, 0, 0, 1, 1);
   g.tri_vs = FN(mm_tri_vs);
   g.tri_fs = FN(mm_tri_fs);
   g.tint_vs = FN(mm_tint_vs);
   g.tint_fs = FN(mm_tint_fs);
   g.white = tex(2, RGBA32F, N, N, 1, 1, 1, 1);
   g.noise = tex(2, RGBA32F, N, N, 1, 1, 1, 1);
   g.out = tex(2, RGBA32F, N, N, 1, 1, 1, 5);
   g.near = sampler(0, 0, 0, 0);
   g.full = mmd_buffer_new(dev, sizeof(v), 0, v);
   g.copy = pipe_free(rpd(g.tri_vs, g.tri_fs, RGBA32F, true));
   float(*w)[4] = malloc(sizeof(g.noise_px));
   for (unsigned i = 0; i < N * N; i++)
      for (unsigned c = 0; c < 4; c++) {
         w[i][c] = 1;
         g.noise_px[i][c] = rnd();
      }
   const bool ok = g.white && g.noise && g.out && g.near && g.full && g.copy &&
                   mmd_texture_replace(g.white, r, 0, 0, w, N * 16, 0, N * N * 16) &&
                   mmd_texture_replace(g.noise, r, 0, 0, g.noise_px, N * 16, 0, N * N * 16);
   free(w);
   if (!ok)
      report(false, "setup: %s", mmd_last_error());
   return ok;
}

static bool
quad(NmbEncoder *e, NmbRenderPipeline *p, NmbTexture *t, NmbSampler *s, const float *tint)
{
   return e && p && mmd_render_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 1, g.full, 0, 0) &&
          mmd_encoder_set_bytes(e, 1, zero2, 8, 1) && mmd_encoder_set_texture(e, 2, t, 0) &&
          mmd_encoder_set_sampler(e, 2, s, 0) && mmd_encoder_set_bytes(e, 2, tint ? tint : ones4, 16, 0) &&
          mmd_render_draw(e, STRIP, 0, 4, 1, 0);
}

/* what a format keeps of `in` */
static void
through(enum pipe_format f, float (*in)[4], float (*out)[4], unsigned w, unsigned h, uint8_t *raw)
{
   const unsigned row = util_format_get_stride(f, w);
   util_format_write_4(f, in, w * 16, raw, row, 0, 0, w, h);
   util_format_read_4(f, out, w * 16, raw, row, 0, 0, w, h);
}

static float
tolerance(enum pipe_format f)
{
   const struct util_format_description *d = util_format_description(f);
   const unsigned bits = d->channel[0].size;
   return util_format_is_srgb(f) ? 0.012f : util_format_is_float(f) ? 0.02f : bits <= 6 ? 0.04f : bits <= 8 ? 0.006f : 0.002f;
}

static bool
colour(enum pipe_format f)
{
   return f != PIPE_FORMAT_NONE && (util_format_is_compressed(f) || util_format_pack_description(f)->pack_rgba_float) &&
          !util_format_is_depth_or_stencil(f) && !util_format_is_pure_integer(f) &&
          !util_format_is_yuv(f) && util_format_description(f)->layout != UTIL_FORMAT_LAYOUT_SUBSAMPLED;
}

/* ---- sample ---- */
static void
t_sample(void)
{
   NmbFunction *k = FN(mm_sample_cs);
   NmbComputePipeline *cp = k ? mmd_compute_pipeline_new(dev, k) : NULL;
   NmbBuffer *out = mmd_buffer_new(dev, N * N * 16, 0, NULL);
   const uint64_t r[6] = {0, 0, 0, N, N, 1}, grid[3] = {N, N, 1}, per[3] = {8, 8, 1};
   unsigned made = 0;
   for (unsigned m = 1; m < 640; m++) {
      const enum pipe_format f = (enum pipe_format)mmt_pipe_format(m);
      if (only && m != only)
         continue;
      if (!colour(f))
         continue;
      const bool compressed = util_format_is_compressed(f);
      NmbTexture *t = tex(2, m, N, N, 1, 1, 1, 1);
      if (!t)
         continue;
      made++;
      const unsigned row = util_format_get_stride(f, N), size = row * util_format_get_nblocksy(f, N);
      uint8_t *raw = calloc(1, size);
      float(*want)[4] = calloc(N * N, 16), first[1];
      (void)first;
      if (compressed) { /* a block's bytes: ETC2 and BC decode any; ASTC's void-extent blocks (one colour each) */
         for (unsigned i = 0; i < size; i++)
            raw[i] = (uint8_t)(rnd() * 256);
         const struct util_format_description *fd = util_format_description(f);
         if (fd->layout == UTIL_FORMAT_LAYOUT_ASTC) {
            const bool hdr = util_format_is_float(f);
            const unsigned bw = fd->block.width, bh = fd->block.height;
            for (unsigned i = 0; i + 16 <= size; i += 16) {
               memset(raw + i, 0xff, 8);
               raw[i] = 0xfc, raw[i + 1] = hdr ? 0xff : 0xfd;
               for (unsigned c = 0; c < 4; c++) {
                  const float v = rnd();
                  const uint16_t u = hdr ? _mesa_float_to_half(v * 4) : (uint16_t)(v * 65535);
                  memcpy(raw + i + 8 + 2 * c, &u, 2);
                  const float w = hdr ? _mesa_half_to_float(u) : util_format_is_srgb(f) && c < 3 ? util_format_srgb_8unorm_to_linear_float(u >> 8) : u / 65535.0f;
                  const unsigned x0 = i % row / 16 * bw, y0 = i / row * bh;
                  for (unsigned y = y0; y < y0 + bh && y < N; y++)
                     for (unsigned x = x0; x < x0 + bw && x < N; x++)
                        want[y * N + x][c] = w;
               }
            }
         } else if (!util_format_unpack_description(f)->unpack_rgba && !util_format_unpack_description(f)->unpack_rgba_rect) {
            printf("mali-metal: pictures: sample: %s has no reader on the CPU\n", util_format_short_name(f));
            free(raw);
            free(want);
            continue;
         } else
            util_format_read_4(f, want, N * 16, raw, row, 0, 0, N, N);
      } else
         through(f, g.noise_px, want, N, N, raw);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      bool ok = mmd_texture_replace(t, r, 0, 0, raw, row, 0, size);
      NmbEncoder *e = ok ? mmd_compute_encoder_new(cb) : NULL;
      ok = ok && e && mmd_compute_set_pipeline(e, cp) && mmd_encoder_set_texture(e, 0, t, 0) &&
           mmd_encoder_set_sampler(e, 0, g.near, 0) && mmd_encoder_set_buffer(e, 0, out, 0, 0) &&
           mmd_compute_dispatch(e, grid, per, true) && mmd_encoder_end(e);
      e = ok ? pass_on(cb, g.out, false, NULL) : NULL;
      ok = ok && quad(e, g.copy, t, g.near, NULL) && mmd_encoder_end(e);
      if (run(cb, ok, util_format_short_name(f))) {
         char why[240];
         const unsigned bad = differ(mmd_buffer_contents(out), want, N, N, tolerance(f), why, sizeof(why));
         report(fake || !bad, "%s (%u) by a kernel: %u of %u pixels wrong %s", util_format_short_name(f), m, bad, N * N, why);
         judge(g.out, want, tolerance(f), "%s (%u) by a fragment function", util_format_short_name(f), m);
      }
      free(raw);
      free(want);
      mmd_texture_release(t);
   }
   printf("mali-metal: pictures: %u formats sampled\n", made);
}

/* ---- target ---- */
static void
t_target(void)
{
   unsigned made = 0, blended = 0;
   for (unsigned m = 1; m < 640; m++) {
      const enum pipe_format f = (enum pipe_format)mmt_pipe_format(m);
      if (only && m != only)
         continue;
      if (!colour(f) || util_format_is_compressed(f))
         continue;
      if (util_format_is_snorm(f) && !util_format_has_alpha(f))
         continue; /* RGBX8Snorm: read, never drawn into */
      NmbRenderPipeline *p = pipe_free(rpd(g.tint_vs, g.tint_fs, m, true));
      NmbTexture *t = p ? tex(2, m, N, N, 1, 1, 1, 5) : NULL;
      if (!p || !t)
         continue;
      made++;
      struct NmbRenderPipelineDescriptor *d = rpd(g.tint_vs, g.tint_fs, m, true);
      d->colors[0].blending = 1;
      d->colors[0].source_rgb = 4, d->colors[0].destination_rgb = 5; /* source over, straight alpha */
      d->colors[0].source_alpha = 1, d->colors[0].destination_alpha = 5;
      NmbRenderPipeline *pb = pipe_free(d);
      float(*want)[4] = calloc(N * N, 16), (*over)[4] = calloc(N * N, 16);
      uint8_t *raw = calloc(N * N, 16);
      const float tint[4] = {0.25f, 1, 0.5f, 0.75f};
      through(f, g.noise_px, want, N, N, raw);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = pass_on(cb, t, false, NULL);
      if (run(cb, quad(e, p, g.noise, g.near, NULL) && mmd_encoder_end(e), util_format_short_name(f)))
         judge(t, want, tolerance(f), "%s (%u) drawn", util_format_short_name(f), m);
      if (pb) {
         blended++;
         for (unsigned i = 0; i < N * N; i++)
            for (unsigned c = 0; c < 4; c++) {
               const float a = tint[3];
               over[i][c] = c < 3 ? tint[c] * a + want[i][c] * (1 - a) : a + want[i][3] * (1 - a);
            }
         through(f, over, want, N, N, raw);
         cb = mmd_command_buffer_new(q);
         e = pass_on(cb, t, true, NULL);
         if (run(cb, quad(e, pb, g.white, g.near, tint) && mmd_encoder_end(e), util_format_short_name(f)))
            judge(t, want, 2 * tolerance(f), "%s (%u) loaded and blended", util_format_short_name(f), m);
         mmd_render_pipeline_release(pb);
      }
      free(want);
      free(over);
      free(raw);
      mmd_render_pipeline_release(p);
      mmd_texture_release(t);
   }
   printf("mali-metal: pictures: %u formats drawn into, %u blended over\n", made, blended);
}

/* ---- blend ---- */
static float
factor(unsigned f, unsigned c, const float *s, const float *d, const float *k)
{
   switch (f) {
   case 0: return 0;
   case 1: return 1;
   case 2: return s[c];
   case 3: return 1 - s[c];
   case 4: return s[3];
   case 5: return 1 - s[3];
   case 6: return d[c];
   case 7: return 1 - d[c];
   case 8: return d[3];
   case 9: return 1 - d[3];
   case 10: return c == 3 ? 1 : fminf(s[3], 1 - d[3]);
   case 11: return k[c];
   case 12: return 1 - k[c];
   case 13: return k[3];
   default: return 1 - k[3];
   }
}

static void
t_blend(void)
{
   static const float src[4] = {0.8f, 0.4f, 0.2f, 0.6f};
   static const uint64_t formats[] = {BGRA8, RGBA16F, 40 /* B5G6R5 */, 92 /* RG11B10Float */, 81 /* BGRA8 sRGB */, 90 /* RGB10A2 */};
   for (unsigned fi = 0; fi < 6; fi++) {
      const enum pipe_format f = (enum pipe_format)mmt_pipe_format(formats[fi]);
      const bool has_alpha = util_format_has_alpha(f);
      float dst[4] = {0.3f, 0.7f, 0.5f, has_alpha ? 1 / 3.0f : 1}; /* a target with no alpha reads 1 */
      if (fi == 2) /* what five and six bits hold */
         dst[0] = 10 / 31.0f, dst[1] = 45 / 63.0f, dst[2] = 15 / 31.0f;
      NmbTexture *t = tex(2, formats[fi], N, N, 1, 1, 1, 5);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      const double clear[4] = {dst[0], dst[1], dst[2], dst[3]};
      /* the blend constant is one value in all channels here: the encoder says no to others where the hardware has one */
      const float k[4] = {0.35f, 0.35f, 0.35f, 0.35f};
      float(*want)[4] = calloc(N * N, 16);
      NmbEncoder *e = pass_on(cb, t, false, clear);
      bool ok = e && mmd_render_set_blend_color(e, k);
      unsigned cell = 0, refused = 0;
      for (unsigned i = 0; i < N * N; i++)
         memcpy(want[i], dst, 16);
      /* cells of 4x4 pixels: each factor as source (0..14) and as destination (15..29) with each operation (x5), then masks */
      for (unsigned op = 0; ok && op < 5; op++)
         for (unsigned n = 0; ok && n < 31; n++, cell++) {
            struct NmbRenderPipelineDescriptor *d = rpd(g.tint_vs, g.tint_fs, formats[fi], true);
            struct NmbColorAttachment *a = &d->colors[0];
            const unsigned sf = n < 15 ? n : 4, df = n < 15 ? 5 : n < 30 ? n - 15 : 1;
            a->blending = 1;
            a->source_rgb = a->source_alpha = sf;
            a->destination_rgb = a->destination_alpha = df;
            a->rgb_operation = a->alpha_operation = op;
            if (n == 30)
               a->write_mask = op; /* the masks 0 to 4, bit 3 red */
            NmbRenderPipeline *p = pipe_free(d);
            if (!p) {
               refused++;
               printf("mali-metal: pictures: blend: refused: %s\n", mmd_last_error());
               continue;
            }
            const unsigned x = cell % 16 * 4, y = cell / 16 * 4;
            const uint64_t sc[4] = {x, y, 4, 4};
            ok = mmd_render_set_scissor(e, sc) && quad(e, p, g.white, g.near, src);
            float o[4];
            for (unsigned c = 0; c < 4; c++) {
               const float s = src[c] * factor(sf, c, src, dst, k), dd = dst[c] * factor(df, c, src, dst, k);
               o[c] = op == 0 ? s + dd : op == 1 ? s - dd : op == 2 ? dd - s : op == 3 ? fminf(src[c], dst[c]) : fmaxf(src[c], dst[c]);
               if (!util_format_is_float(f))
                  o[c] = fminf(fmaxf(o[c], 0), 1);
               if (fi == 3) /* no sign, no alpha */
                  o[c] = c == 3 ? 1 : fmaxf(o[c], 0);
               if (!has_alpha && c == 3)
                  o[c] = 1;
               if (n == 30 && !(op >> (3 - c) & 1))
                  o[c] = dst[c];
            }
            for (unsigned i = 0; i < 16; i++)
               memcpy(want[(y + i / 4) * N + x + i % 4], o, 16);
         }
      if (run(cb, ok && mmd_encoder_end(e), "blend"))
         judge(t, want, fi == 2 ? 0.034f : fi == 5 ? 0.17f : fi == 0 ? 0.006f : 0.012f, "%u equations on format %llu", cell - refused, (unsigned long long)formats[fi]);
      free(want);
      mmd_texture_release(t);
   }
}

/* ---- shapes ---- */
static void
fill(float (*w)[4], int x0, int y0, int x1, int y1, float r, float gg, float b, float a)
{
   for (int y = y0 < 0 ? 0 : y0; y < y1 && y < N; y++)
      for (int x = x0 < 0 ? 0 : x0; x < x1 && x < N; x++)
         w[y * N + x][0] = r, w[y * N + x][1] = gg, w[y * N + x][2] = b, w[y * N + x][3] = a;
}

static bool
shape(NmbEncoder *e, NmbRenderPipeline *p, NmbBuffer *vb, const float tint[4])
{
   return mmd_render_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 1, vb, 0, 0) &&
          mmd_encoder_set_bytes(e, 1, zero2, 8, 1) && mmd_encoder_set_texture(e, 2, g.white, 0) &&
          mmd_encoder_set_sampler(e, 2, g.near, 0) && mmd_encoder_set_bytes(e, 2, tint, 16, 0);
}

static void
t_shapes(void)
{
   NmbFunction *ps = FN(mm_psiz_vs), *vid = FN(mm_vid_vs), *sm = FN(mm_sm_fs), *np = FN(mm_np_fs);
   NmbRenderPipeline *tint = pipe_free(rpd(g.tint_vs, g.tint_fs, RGBA32F, true));
   struct NmbRenderPipelineDescriptor *d = rpd(ps, g.tint_fs, RGBA32F, true);
   d->topology = 1; /* MTLPrimitiveTopologyClassPoint */
   NmbRenderPipeline *points = pipe_free(d);
   d = rpd(g.tint_vs, g.tint_fs, RGBA32F, true);
   d->topology = 2; /* ...Line */
   NmbRenderPipeline *lines = pipe_free(d);
   NmbRenderPipeline *psm = pipe_free(rpd(vid, sm, RGBA32F, false)), *pnp = pipe_free(rpd(vid, np, RGBA32F, false));
   if (!tint || !points || !lines || !psm || !pnp) {
      report(false, "pipelines: %s", mmd_last_error());
      return;
   }
   static float want[N * N][4];
   static const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
   NmbCommandBuffer *cb;
   NmbEncoder *e;
   {  /* points of 8 pixels, centred on a corner of the grid */
      float v[2][4] = {{2.0f * 16 / N - 1, 1 - 2.0f * 16 / N, 0, 0}, {2.0f * 40 / N - 1, 1 - 2.0f * 20 / N, 0, 0}};
      NmbBuffer *b = mmd_buffer_new(dev, sizeof(v), 0, v);
      memset(want, 0, sizeof(want));
      fill(want, 12, 12, 20, 20, 1, 0, 0, 1);
      fill(want, 36, 16, 44, 24, 1, 0, 0, 1);
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && shape(e, points, b, red) && mmd_render_draw(e, POINT, 0, 2, 1, 0) && mmd_encoder_end(e), "points"))
         judge(g.out, want, 0, "two points of 8 pixels");
   }
   {  /* a horizontal and a vertical line through pixel centres, then a strip of two; line ends are the hardware's */
      float v[7][4] = {{-0.5f, 1 - 2 * 10.5f / N}, {0.5f, 1 - 2 * 10.5f / N}, {2 * 5.5f / N - 1, 0.5f}, {2 * 5.5f / N - 1, -0.5f},
                       {-0.5f, 1 - 2 * 40.5f / N}, {2 * 48.5f / N - 1, 1 - 2 * 40.5f / N}, {2 * 48.5f / N - 1, -0.75f}};
      NmbBuffer *b = mmd_buffer_new(dev, sizeof(v), 0, v);
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && shape(e, lines, b, red) && mmd_render_draw(e, LINE, 0, 4, 1, 0) &&
                     mmd_render_draw(e, LINE_STRIP, 4, 3, 1, 0) && mmd_encoder_end(e), "lines")) {
         float(*got)[4] = pixels(g.out, N, N, 0, 0);
         unsigned missing = 0, extra = 0;
         for (int y = 0; y < N; y++)
            for (int x = 0; x < N; x++) {
               const bool on = got[y * N + x][0] == 1;
               const bool h = y == 10 && x >= 16 && x < 48, vv = x == 5 && y >= 16 && y < 48;
               const bool s1 = y == 40 && x >= 16 && x <= 48, s2 = x == 48 && y >= 40 && y < 56;
               const bool end = (y == 10 && (x == 16 || x == 47 || x == 48)) || (x == 5 && (y == 16 || y == 47 || y == 48)) ||
                                (y == 40 && (x == 16 || x >= 47)) || (x == 48 && (y == 40 || y >= 55));
               missing += (h || vv || s1 || s2) && !on && !end;
               extra += on && !(h || vv || s1 || s2) && !end;
            }
         report(fake || (!missing && !extra), "lines and a line strip: %u pixels missing, %u too many", missing, extra);
         free(got);
      }
   }
   {  /* indexed: 16- and 32-bit, an offset, a base vertex, strips cut by the restart index */
      float v[24 * 4];
      for (unsigned i = 0; i < 6; i++)
         rect(v + i * 16, 4 + i * 10, 8, 12 + i * 10, 24, 0, 0, 0, 0);
      const uint16_t i16[] = {9, 9, 0, 1, 2, 3, 0xffff, 4, 5, 6, 7};
      const uint32_t i32[] = {0, 1, 2, 3, 0xffffffffu, 4, 5, 6, 7};
      const uint16_t tri[] = {0, 1, 2, 2, 1, 3};
      NmbBuffer *b = mmd_buffer_new(dev, sizeof(v), 0, v), *b16 = mmd_buffer_new(dev, sizeof(i16), 0, i16);
      NmbBuffer *b32 = mmd_buffer_new(dev, sizeof(i32), 0, i32), *bt = mmd_buffer_new(dev, sizeof(tri), 0, tri);
      memset(want, 0, sizeof(want));
      for (unsigned i = 0; i < 6; i++)
         fill(want, 4 + i * 10, 8, 12 + i * 10, 24, i < 2 || i > 3, i == 2 || i == 3, 0, 1);
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && shape(e, tint, b, red) && mmd_render_draw_indexed(e, STRIP, 9, 0, b16, 4, 1, 0, 0) &&
                     mmd_encoder_set_bytes(e, 2, green, 16, 0) && mmd_render_draw_indexed(e, STRIP, 9, 1, b32, 0, 1, 8, 0) &&
                     mmd_encoder_set_bytes(e, 2, red, 16, 0) && mmd_render_draw_indexed(e, TRIANGLE, 6, 0, bt, 0, 1, 16, 0) &&
                     mmd_render_draw_indexed(e, TRIANGLE, 6, 0, bt, 0, 1, 20, 0) && mmd_encoder_end(e), "indexed"))
         judge(g.out, want, 0, "indexed strips with restarts, a base vertex, 16- and 32-bit");
   }
   {  /* [[vertex_id]], [[instance_id]] with their bases, a w that is not 1, both interpolations */
      for (unsigned i = 0; i < 2; i++) {
         memset(want, 0, sizeof(want));
         fill(want, 0, 0, 32, N, 4, 0, 0, 1);     /* five instances: the last one's id */
         fill(want, 32, 0, N, N, 9, 0, 0, 1);     /* base instance 7, three instances */
         const uint64_t l[4] = {0, 0, 32, N}, r[4] = {32, 0, 32, N};
         cb = mmd_command_buffer_new(q);
         e = pass_on(cb, g.out, false, NULL);
         if (run(cb, e && mmd_render_set_pipeline(e, i ? pnp : psm) && mmd_render_set_scissor(e, l) &&
                        mmd_render_draw(e, STRIP, 0, 4, 5, 0) && mmd_render_set_scissor(e, r) &&
                        mmd_render_draw(e, STRIP, 4, 4, 3, 7) && mmd_encoder_end(e), "instances"))
            judge(g.out, want, i ? 1e-6f : 0, "instances and vertex ids with bases, %s", i ? "no perspective" : "perspective");
      }
   }
   {  /* culling: cells with either order of corners, under every cull mode and winding */
      float v[2][16];
      memset(want, 0, sizeof(want));
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      bool ok = e != NULL;
      for (unsigned c = 0; ok && c < 12; c++) {
         const unsigned cull = c % 3, winding = c / 3 % 2, flip = c / 6, x = c % 6 * 10, y = c / 6 * 20;
         rect(v[0], x, y, x + 8, y + 16, 0, 0, 0, 0);
         if (flip)
            rect(v[0], x + 8, y, x, y + 16, 0, 0, 0, 0);
         ok = shape(e, tint, g.full, red) && mmd_encoder_set_bytes(e, 1, v[0], 64, 0) &&
              mmd_render_set_raster(e, cull, winding, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0);
         /* the strip's first triangle is top left, top right, bottom left: clockwise on screen unless mirrored */
         const bool clockwise = !flip, front = clockwise == (winding == 0);
         if (!(cull == 1 && front) && !(cull == 2 && !front))
            fill(want, x, y, x + 8, y + 16, 1, 0, 0, 1);
      }
      if (run(cb, ok && mmd_encoder_end(e), "culling"))
         judge(g.out, want, 0, "cull modes and windings");
   }
}

/* ---- sampler ---- */
static int
wrap(int i, int n, unsigned mode, bool *border)
{
   switch (mode) {
   case 0: return i < 0 ? 0 : i >= n ? n - 1 : i;
   case 1: i = i < 0 ? -1 - i : i; return i >= n ? n - 1 : i;
   case 2: return ((i % n) + n) % n;
   case 3: i = ((i % (2 * n)) + 2 * n) % (2 * n); return i >= n ? 2 * n - 1 - i : i;
   default: *border |= i < 0 || i >= n; return i < 0 ? 0 : i >= n ? n - 1 : i;
   }
}

static void
t_sampler(void)
{
   enum { T = 8 };
   static float want[N * N][4], px[T * T][4];
   const uint64_t r[6] = {0, 0, 0, T, T, 1};
   NmbTexture *t = tex(2, RGBA16F, T, T, 1, 1, 1, 1);
   uint16_t half[T * T * 4];
   for (unsigned i = 0; i < T * T * 4; i++) {
      half[i] = _mesa_float_to_half(rnd());
      px[i / 4][i % 4] = _mesa_half_to_float(half[i]);
   }
   bool ok = t && mmd_texture_replace(t, r, 0, 0, half, T * 8, 0, sizeof(half));
   float v[16];
   rect(v, 0, 0, N, N, -1.0f, -1.0f, 2.0f, 2.0f);
   static const float borders[3][4] = {{0, 0, 0, 0}, {0, 0, 0, 1}, {1, 1, 1, 1}};
   for (unsigned mode = 0; ok && mode < 6; mode++)
      for (unsigned filter = 0; filter < 2; filter++)
         for (unsigned bc = 0; bc < (mode == 5 ? 3 : 1); bc++) {
            NmbSampler *s = sampler(filter, 0, mode, bc);
            if (!s) {
               report(false, "address mode %u, filter %u, border %u: %s", mode, filter, bc, mmd_last_error());
               continue;
            }
            for (unsigned y = 0; y < N; y++)
               for (unsigned x = 0; x < N; x++) {
                  float u = (-1 + 3 * (x + 0.5f) / N) * T, w = (-1 + 3 * (y + 0.5f) / N) * T, fx = 0, fy = 0;
                  if (filter)
                     u -= 0.5f, w -= 0.5f;
                  const int x0 = (int)floorf(u), y0 = (int)floorf(w);
                  if (filter)
                     fx = u - x0, fy = w - y0;
                  float o[4] = {0};
                  for (unsigned k = 0; k < (filter ? 4 : 1); k++) {
                     bool border = false;
                     const int xi = wrap(x0 + (k & 1), T, mode, &border), yi = wrap(y0 + (k >> 1), T, mode, &border);
                     const float weight = (k & 1 ? fx : 1 - fx) * (k >> 1 ? fy : 1 - fy);
                     for (unsigned c = 0; c < 4; c++)
                        o[c] += weight * (border ? borders[bc][c] : px[yi * T + xi][c]);
                  }
                  memcpy(want[y * N + x], o, 16);
               }
            NmbCommandBuffer *cb = mmd_command_buffer_new(q);
            NmbEncoder *e = pass_on(cb, g.out, false, NULL);
            if (run(cb, e && mmd_render_set_pipeline(e, g.copy) && mmd_encoder_set_bytes(e, 1, v, 64, 0) &&
                           mmd_encoder_set_texture(e, 2, t, 0) && mmd_encoder_set_sampler(e, 2, s, 0) &&
                           mmd_render_draw(e, STRIP, 0, 4, 1, 0) && mmd_encoder_end(e), "sampler"))
               judge(g.out, want, filter ? 0.012f : 0.001f, "address mode %u, %s, border %u", mode, filter ? "linear" : "nearest", bc);
            mmd_sampler_release(s);
         }
   /* a mip chain: each level one colour; a quad that covers N/2^k pixels of the 64x64 texture picks level k */
   NmbTexture *m = tex(2, RGBA8, N, N, 1, 7, 1, 1);
   uint32_t *one = malloc(N * N * 4);
   ok = m != NULL;
   for (unsigned l = 0; ok && l < 7; l++) {
      const uint64_t lr[6] = {0, 0, 0, N >> l, N >> l, 1};
      for (unsigned i = 0; i < N * N; i++)
         one[i] = 0xff000000u | (l * 40);
      ok = mmd_texture_replace(m, lr, l, 0, one, (N >> l) * 4, 0, (uint64_t)(N >> l) * (N >> l) * 4);
   }
   for (unsigned mip = 0; ok && mip < 3; mip++) {
      NmbSampler *s = sampler(1, mip, 0, 0);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = pass_on(cb, g.out, false, NULL);
      ok = e && s && mmd_render_set_pipeline(e, g.copy) && mmd_encoder_set_texture(e, 2, m, 0) && mmd_encoder_set_sampler(e, 2, s, 0);
      memset(want, 0, sizeof(want));
      for (unsigned l = 0, x = 0; ok && l < 5; l++) {
         const unsigned side = (N / 2) >> l;
         rect(v, x, 0, x + side, side, 0, 0, 1, 1);
         ok = mmd_encoder_set_bytes(e, 1, v, 64, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0);
         fill(want, x, 0, x + side, side, mip ? (l + 1) * 40 / 255.0f : 0, 0, 0, 1);
         x += side;
      }
      if (run(cb, ok && mmd_encoder_end(e), "mips"))
         judge(g.out, want, 0.003f, "a mip chain, mip filter %u", mip);
      ok = true;
   }
   free(one);
}

/* ---- types ---- */
static void
t_types(void)
{
   static float want[N * N][4], px[6][8 * 8][4];
   const uint64_t r8[6] = {0, 0, 0, 8, 8, 1};
   NmbFunction *f3 = FN(mm_tex3d_fs), *fc = FN(mm_cube_fs), *fx = FN(mm_txs_fs), *fo = FN(mm_ctex_fs), *f33 = FN(mm_tex3_fs);
   NmbFunction *vt = FN(mm_vtex_vs), *k1 = FN(mm_sample1d_cs);
   for (unsigned s = 0; s < 6; s++)
      for (unsigned i = 0; i < 64; i++)
         for (unsigned c = 0; c < 4; c++)
            px[s][i][c] = rnd();
   NmbCommandBuffer *cb;
   NmbEncoder *e;
   {  /* 3D: 8x8x4, z = 0.5 with nearest is plane 2 */
      NmbTexture *t = tex(7, RGBA32F, 8, 8, 4, 1, 1, 1);
      const uint64_t r[6] = {0, 0, 0, 8, 8, 4};
      NmbRenderPipeline *p = pipe_free(rpd(g.tri_vs, f3, RGBA32F, true));
      if (!t || !p || !mmd_texture_replace(t, r, 0, 0, px, 128, 1024, 4096))
         report(false, "a 3D texture: %s", mmd_last_error());
      else {
         for (unsigned i = 0; i < N * N; i++)
            memcpy(want[i], px[2][i / N / 8 * 8 + i % N / 8], 16);
         cb = mmd_command_buffer_new(q);
         e = pass_on(cb, g.out, false, NULL);
         if (run(cb, e && mmd_render_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 1, g.full, 0, 0) && mmd_encoder_set_texture(e, 2, t, 1) &&
                        mmd_encoder_set_sampler(e, 2, g.near, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0) && mmd_encoder_end(e), "3D"))
            judge(g.out, want, 0.0001f, "a 3D texture");
      }
   }
   {  /* a cube, direction (u, v, 1), u and v in 0..1: the quarter of +Z with s = (u+1)/2, t = (1-v)/2 */
      NmbTexture *t = tex(5, RGBA32F, 8, 8, 1, 1, 1, 1);
      NmbRenderPipeline *p = pipe_free(rpd(g.tri_vs, fc, RGBA32F, true));
      bool ok = t && p;
      for (unsigned s = 0; ok && s < 6; s++)
         ok = mmd_texture_replace(t, r8, 0, s, px[s], 128, 0, 1024);
      if (!ok)
         report(false, "a cube: %s", mmd_last_error());
      else {
         for (unsigned y = 0; y < N; y++)
            for (unsigned x = 0; x < N; x++) {
               const float u = (x + 0.5f) / N, w = (y + 0.5f) / N;
               memcpy(want[y * N + x], px[4][(unsigned)((1 - w) / 2 * 8) * 8 + (unsigned)((u + 1) / 2 * 8)], 16);
            }
         cb = mmd_command_buffer_new(q);
         e = pass_on(cb, g.out, false, NULL);
         if (run(cb, e && mmd_render_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 1, g.full, 0, 0) && mmd_encoder_set_texture(e, 2, t, 1) &&
                        mmd_encoder_set_sampler(e, 2, g.near, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0) && mmd_encoder_end(e), "cube"))
            judge(g.out, want, 0.0001f, "a cube texture");
      }
   }
   {  /* an array: slice 1 drawn into, a 2D view of slice 2 sampled */
      NmbTexture *t = tex(3, RGBA32F, N, N, 1, 1, 3, 5);
      const uint64_t lv[2] = {0, 1}, s1[2] = {1, 1}, r[6] = {0, 0, 0, N, N, 1};
      NmbTexture *v1 = t ? mmd_texture_new_view(t, RGBA32F, 2, lv, s1, false) : NULL;
      if (!t || !v1 || !mmd_texture_replace(t, r, 0, 2, g.noise_px, N * 16, 0, N * N * 16))
         report(false, "an array: %s", mmd_last_error());
      else {
         cb = mmd_command_buffer_new(q);
         struct NmbRenderPassDescriptor *p = calloc(1, sizeof(*p));
         p->width = p->height = N;
         p->samples = 1;
         p->colors[0] = (struct NmbPassAttachment){.texture = t, .slice = 1, .load = 2, .store = 1};
         e = mmd_render_encoder_new(cb, p);
         free(p);
         bool ok = quad(e, g.copy, g.noise, g.near, NULL) && mmd_encoder_end(e);
         e = ok ? pass_on(cb, g.out, false, NULL) : NULL;
         if (run(cb, ok && quad(e, g.copy, v1, g.near, NULL) && mmd_encoder_end(e), "array")) {
            judge(g.out, g.noise_px, 0, "an array's slice drawn into, then sampled through a view");
            char why[240];
            float(*got)[4] = pixels(t, N, N, 0, 2);
            report(!differ(got, g.noise_px, N, N, 0, why, sizeof(why)), "the array's other slice kept %s", why);
            free(got);
         }
      }
   }
   for (unsigned cube = 0; cube < 2; cube++) {
      /* 6 slices of 2 levels: slice 4's level 1 drawn into, copied on to slice 5's, viewed as slice 1 of an array of
       * slices 4 and 5, and slice 5 alone sampled; what no pass or copy named stays as it was */
      const char *what = cube ? "a cube's faces" : "an array's slices";
      NmbTexture *t = tex(cube ? 5 : 3, RGBA32F, N * 2, N * 2, 1, 2, cube ? 1 : 6, 5);
      const uint64_t lv[2] = {1, 1}, s45[2] = {4, 2}, s5[2] = {5, 1}, r[6] = {0, 0, 0, N, N, 1}, o[3] = {0}, sz[3] = {N, N, 1};
      NmbTexture *v45 = t ? mmd_texture_new_view(t, RGBA32F, 3, lv, s45, false) : NULL;
      NmbTexture *v5 = t ? mmd_texture_new_view(t, RGBA32F, 2, lv, s5, false) : NULL;
      static float flat[6][N * N][4];
      bool ok = v45 && v5;
      for (unsigned s = 0; ok && s < 6; s++) {
         for (unsigned i = 0; i < N * N * 4; i++)
            flat[s][i / 4][i % 4] = (float)s + 2;
         ok = mmd_texture_replace(t, r, 1, s, flat[s], N * 16, 0, N * N * 16);
      }
      if (!ok) {
         report(false, "%s: %s", what, mmd_last_error());
         continue;
      }
      cb = mmd_command_buffer_new(q);
      struct NmbRenderPassDescriptor *p = calloc(1, sizeof(*p));
      p->width = p->height = N;
      p->samples = 1;
      p->colors[0] = (struct NmbPassAttachment){.texture = t, .slice = 4, .level = 1, .load = 2, .store = 1};
      e = mmd_render_encoder_new(cb, p);
      free(p);
      ok = quad(e, g.copy, g.noise, g.near, NULL) && mmd_encoder_end(e);
      e = ok ? mmd_blit_encoder_new(cb) : NULL;
      ok = e && mmd_blit_copy_texture(e, t, 4, 1, o, sz, v45, 1, 0, o) && mmd_encoder_end(e);
      e = ok ? pass_on(cb, g.out, false, NULL) : NULL;
      if (!run(cb, ok && quad(e, g.copy, v5, g.near, NULL) && mmd_encoder_end(e), what))
         continue;
      judge(g.out, g.noise_px, 0, "%s: drawn into, copied, sampled through a view", what);
      for (unsigned s = 0; s < 6; s++) {
         char why[240];
         float(*got)[4] = s < 4 ? pixels(t, N, N, 1, s) : pixels(v45, N, N, 0, s - 4);
         const unsigned n = differ(got, s < 4 ? flat[s] : g.noise_px, N, N, 0, why, sizeof(why));
         report(fake || !n, "%s: %u's bytes %s", what, s, why);
         free(got);
      }
   }
   {  /* a 1D row through a kernel */
      NmbComputePipeline *cp = k1 ? mmd_compute_pipeline_new(dev, k1) : NULL;
      NmbTexture *t = tex(0, R32F, 1024, 1, 1, 1, 1, 1);
      NmbBuffer *o = mmd_buffer_new(dev, 1024 * 16, 0, NULL);
      float *row = malloc(4096);
      for (unsigned i = 0; i < 1024; i++)
         row[i] = rnd();
      const uint64_t r[6] = {0, 0, 0, 1024, 1, 1}, grid[3] = {1024, 1, 1}, per[3] = {64, 1, 1};
      cb = mmd_command_buffer_new(q);
      e = mmd_compute_encoder_new(cb);
      if (run(cb, cp && t && mmd_texture_replace(t, r, 0, 0, row, 4096, 0, 4096) && mmd_compute_set_pipeline(e, cp) &&
                     mmd_encoder_set_texture(e, 0, t, 0) && mmd_encoder_set_sampler(e, 0, g.near, 0) && mmd_encoder_set_buffer(e, 0, o, 0, 0) &&
                     mmd_compute_dispatch(e, grid, per, true) && mmd_encoder_end(e), "1D")) {
         const float(*got)[4] = mmd_buffer_contents(o);
         unsigned bad = 0;
         for (unsigned i = 0; i < 1024; i++)
            bad += got[i][0] != row[i];
         report(fake || !bad, "a 1D texture: %u of 1024 wrong (first %g, want %g)", bad, got[0][0], row[0]);
      }
      free(row);
   }
   {  /* sizes asked in a fragment function: 64x64 of 7 levels, its level 2's width */
      NmbTexture *m = tex(2, RGBA8, N, N / 2, 1, 6, 1, 1);
      NmbRenderPipeline *p = pipe_free(rpd(g.tri_vs, fx, RGBA32F, true));
      fill(want, 0, 0, N, N, N, N / 2, 6, N / 4);
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && m && p && mmd_render_set_pipeline(e, p) && mmd_encoder_set_texture(e, 2, m, 1) && quad(e, p, g.white, g.near, NULL) &&
                     mmd_encoder_end(e), "sizes"))
         judge(g.out, want, 0, "texture sizes asked in a fragment function");
      /* a sampler of the function's own (linear, clamp to edge) beside the encoder's, over 1:1 textures */
      p = pipe_free(rpd(g.tri_vs, fo, RGBA32F, true));
      for (unsigned i = 0; i < N * N; i++)
         for (unsigned c = 0; c < 4; c++)
            want[i][c] = g.noise_px[i][c] + 1;
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && p && mmd_render_set_pipeline(e, p) && mmd_encoder_set_texture(e, 2, g.white, 1) && quad(e, p, g.noise, g.near, NULL) &&
                     mmd_encoder_end(e), "own sampler"))
         judge(g.out, want, 0.01f, "a function's own sampler");
      /* texture 3 and the null texture, which reads (0, 0, 0, 0 or 1) */
      p = pipe_free(rpd(g.tri_vs, f33, RGBA32F, true));
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && p && mmd_render_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 1, g.full, 0, 0) && mmd_encoder_set_texture(e, 2, g.noise, 3) &&
                     mmd_encoder_set_sampler(e, 2, g.near, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0) && mmd_encoder_end(e), "null texture"))
         judge(g.out, g.noise_px, 0, "texture 3 and the null texture");
   }
   {  /* the vertex function samples a 4x1 texture for the uv it hands on: the corners' uv */
      NmbRenderPipeline *p = pipe_free(rpd(vt, g.tri_fs, RGBA32F, true));
      NmbTexture *t = tex(2, RGBA32F, 2, 2, 1, 1, 1, 1);
      const float uv[4][4] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
      const uint64_t r[6] = {0, 0, 0, 2, 2, 1};
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && p && t && mmd_texture_replace(t, r, 0, 0, uv, 32, 0, 64) && mmd_render_set_pipeline(e, p) && mmd_encoder_set_texture(e, 1, t, 0) &&
                     mmd_encoder_set_sampler(e, 1, g.near, 0) && quad(e, p, g.noise, g.near, NULL) && mmd_encoder_end(e), "vertex texture"))
         judge(g.out, g.noise_px, 0, "a texture in a vertex function");
   }
}

/* ---- compute ---- */
static void
t_compute(void)
{
   NmbFunction *tg = FN(mm_tg_cs), *sc = FN(mm_scratch_cs), *tw = FN(mm_texw_cs), *ts = FN(mm_texsz_cs), *st = FN(mm_stitch_cs);
   NmbBuffer *out = mmd_buffer_new(dev, 65536, 0, NULL), *info = mmd_buffer_new(dev, 64, 0, NULL);
   uint32_t *o = mmd_buffer_contents(out), *in = mmd_buffer_contents(info);
   const uint32_t c = 7;
   {
      NmbComputePipeline *p = tg ? mmd_compute_pipeline_new(dev, tg) : NULL;
      static const unsigned sizes[] = {1, 7, 16, 32, 64};
      for (unsigned i = 0; i < 5; i++) {
         const unsigned n = sizes[i], groups = 24;
         const uint64_t gr[3] = {groups, 1, 1}, per[3] = {n, 1, 1};
         memset(o, 0, 65536);
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         NmbEncoder *e = mmd_compute_encoder_new(cb);
         if (run(cb, p && mmd_compute_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 0, out, 0, 0) && mmd_encoder_set_bytes(e, 0, &c, 4, 1) &&
                        mmd_encoder_set_buffer(e, 0, info, 0, 2) && mmd_compute_set_threadgroup_memory(e, 128 * n, 0) &&
                        mmd_compute_dispatch(e, gr, per, false) && mmd_encoder_end(e), "threadgroup memory")) {
            unsigned bad = in[0] != groups || in[1] != n;
            for (unsigned t = 0; t < groups * n; t++)
               bad += o[2 * t] != (t % n + 1) % n + c || o[2 * t + 1] != (t % n + 1) % n + 2000;
            report(fake || !bad, "threadgroup memory, %u threads a group: %u wrong", n, bad);
         }
      }
   }
   {
      NmbComputePipeline *p = sc ? mmd_compute_pipeline_new(dev, sc) : NULL;
      const uint64_t gr[3] = {4096, 1, 1}, per[3] = {32, 1, 1};
      memset(o, 0, 65536);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_compute_encoder_new(cb);
      if (run(cb, p && mmd_compute_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 0, out, 0, 0) && mmd_encoder_set_bytes(e, 0, &c, 4, 1) &&
                     mmd_compute_dispatch(e, gr, per, true) && mmd_encoder_end(e), "a private array")) {
         unsigned bad = 0;
         for (unsigned t = 0; t < 4096; t++)
            bad += o[t] != (t & 15) * c;
         report(fake || !bad, "a private array: %u of 4096 wrong", bad);
      }
   }
   {
      NmbComputePipeline *p = tw ? mmd_compute_pipeline_new(dev, tw) : NULL, *p2 = ts ? mmd_compute_pipeline_new(dev, ts) : NULL;
      NmbTexture *t = tex(2, RGBA32U, N, N, 1, 1, 1, 3), *t2 = tex(2, RGBA32U, 48, 24, 1, 3, 1, 3);
      const uint64_t gr[3] = {N, N, 1}, g2[3] = {48, 24, 1}, per[3] = {8, 8, 1}, r[6] = {0, 0, 0, N, N, 1}, r2[6] = {0, 0, 0, 48, 24, 1};
      uint32_t(*got)[4] = malloc(N * N * 16);
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = mmd_compute_encoder_new(cb);
      if (run(cb, p && p2 && t && t2 && mmd_compute_set_pipeline(e, p) && mmd_encoder_set_texture(e, 0, t, 0) && mmd_encoder_set_bytes(e, 0, &c, 4, 0) &&
                     mmd_compute_dispatch(e, gr, per, true) && mmd_compute_set_pipeline(e, p2) && mmd_encoder_set_texture(e, 0, t2, 0) &&
                     mmd_compute_dispatch(e, g2, per, true) && mmd_encoder_end(e), "a written texture")) {
         unsigned bad = !mmd_texture_get_bytes(t, got, N * 16, 0, N * N * 16, r, 0, 0), bad2 = 0;
         for (unsigned i = 0; i < N * N; i++)
            bad += got[i][0] != i * 0x9E3779B1u + c || got[i][1] != i % N || got[i][2] != i / N || got[i][3] != 0xdead;
         report(fake || !bad, "a texture written by a kernel: %u of %u wrong", bad, N * N);
         bad2 = !mmd_texture_get_bytes(t2, got, 48 * 16, 0, 48 * 24 * 16, r2, 0, 0);
         for (unsigned i = 0; i < 48 * 24; i++)
            bad2 += got[i][0] != 48 || got[i][1] != 24 || got[i][2] != 24 || got[i][3] != 0xbeef;
         report(fake || !bad2, "a written texture's size: %u of 1152 wrong (%u %u %u %x)", bad2, got[0][0], got[0][1], got[0][2], got[0][3]);
      }
      free(got);
   }
   {  /* outside(rect), a sample at (gid + 0.5) / 8, times the tint: into each format a kernel may write */
      NmbComputePipeline *p = st ? mmd_compute_pipeline_new(dev, st) : NULL;
      static const uint64_t formats[] = {RGBA32F, RGBA16F, RGBA8, BGRA8, R32F, 10, 25, 30, 65, 90, 92};
      const float u[8] = {0, 0, 40, 50, 0.5f, 1, 0.25f, 1};
      static float want[N * N][4];
      NmbSampler *rep = sampler(0, 0, 2, 0);
      for (unsigned i = 0; i < sizeof(formats) / sizeof(formats[0]); i++) {
         NmbTexture *t = tex(2, formats[i], N, N, 1, 1, 1, 3);
         const uint64_t gr[3] = {N, N, 1}, per[3] = {8, 8, 1};
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         const double none[4] = {0, 0, 0, 0};
         NmbTexture *tt = t ? t : g.out;
         (void)none;
         if (!t) {
            printf("mali-metal: pictures: compute: format %llu cannot be written: %s\n", (unsigned long long)formats[i], mmd_last_error());
            mmd_command_buffer_release(cb);
            continue;
         }
         uint8_t *raw = calloc(N * N, 16);
         const enum pipe_format f = (enum pipe_format)mmt_pipe_format(formats[i]);
         const uint64_t r[6] = {0, 0, 0, N, N, 1};
         memset(want, 0, sizeof(want));
         for (unsigned y = 0; y < 50; y++)
            for (unsigned x = 0; x < 40; x++)
               for (unsigned ch = 0; ch < 4; ch++)
                  want[y * N + x][ch] = g.noise_px[((y * 8 + 4) % N) * N + (x * 8 + 4) % N][ch] * u[4 + ch];
         float(*keep)[4] = calloc(N * N, 16);
         through(f, want, keep, N, N, raw);
         memset(raw, 0, N * N * 16);
         bool ok = mmd_texture_replace(t, r, 0, 0, raw, util_format_get_stride(f, N), 0, util_format_get_stride(f, N) * N);
         NmbEncoder *e = mmd_compute_encoder_new(cb);
         ok = ok && p && mmd_compute_set_pipeline(e, p) && mmd_encoder_set_bytes(e, 0, u, 32, 0) && mmd_encoder_set_texture(e, 0, tt, 0) &&
              mmd_encoder_set_texture(e, 0, g.noise, 1) && mmd_encoder_set_sampler(e, 0, rep, 0) && mmd_compute_dispatch(e, gr, per, true) &&
              mmd_encoder_end(e);
         if (run(cb, ok, util_format_short_name(f))) {
            /* the untouched pixels' alpha is 1 where the format has none */
            judge(t, keep, tolerance(f), "a kernel with calls writes %s", util_format_short_name(f));
         }
         free(raw);
         free(keep);
         mmd_texture_release(t);
      }
   }
}

/* ---- msaa ---- */
static void
t_msaa(void)
{
   if (!mm_switch_msaa()) {
      printf("mali-metal: pictures: msaa: left out (MM_MSAA=1 turns it on)\n");
      return;
   }
   static const float at[4][2] = {{-1 / 8.0f, -3 / 8.0f}, {3 / 8.0f, -1 / 8.0f}, {-3 / 8.0f, 1 / 8.0f}, {1 / 8.0f, 3 / 8.0f}};
   static const uint64_t formats[] = {BGRA8, 90}; /* RGBA16Float is refused by name: the hardware averages no float */
   for (unsigned fi = 0; fi < 2; fi++) {
      struct NmbTextureDescriptor d = {.type = 4, .format = formats[fi], .width = N, .height = N, .levels = 1, .samples = 4, .usage = 4,
                                       .options = 3 << 4};
      NmbTexture *ms = mmd_texture_new(dev, &d), *t = tex(2, formats[fi], N, N, 1, 1, 1, 5);
      struct NmbRenderPipelineDescriptor *pd = rpd(g.tint_vs, g.tint_fs, formats[fi], true);
      pd->samples = 4;
      NmbRenderPipeline *p = pipe_free(pd);
      struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
      pass->width = pass->height = N;
      pass->samples = 4;
      pass->colors[0] = (struct NmbPassAttachment){.texture = ms, .load = 2, .store = 2, .clear = {0, 0, 1, 1}, .resolve_texture = t};
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = p && ms && t ? mmd_render_encoder_new(cb, pass) : NULL;
      free(pass);
      /* a triangle with slanted edges; each pixel is the share of its four samples inside */
      const float xy[3][2] = {{5.3f, 3.1f}, {60.2f, 20.7f}, {14.9f, 58.4f}};
      static const float red[4] = {1, 0, 0, 1};
      float v[3][4], (*want)[4] = calloc(N * N, 16);
      for (unsigned k = 0; k < 3; k++)
         v[k][0] = 2 * xy[k][0] / N - 1, v[k][1] = 1 - 2 * xy[k][1] / N, v[k][2] = v[k][3] = 0;
      unsigned edges = 0;
      for (unsigned i = 0; i < N * N; i++) {
         float in = 0;
         for (unsigned s = 0; s < 4; s++) {
            bool inside = true;
            const float x = i % N + 0.5f + at[s][0], y = i / N + 0.5f + at[s][1];
            for (unsigned k = 0; k < 3; k++) {
               const float *a = xy[k], *b = xy[(k + 1) % 3];
               inside &= (b[0] - a[0]) * (y - a[1]) - (b[1] - a[1]) * (x - a[0]) > 0;
            }
            in += inside * 0.25f;
         }
         edges += in > 0 && in < 1;
         want[i][0] = in, want[i][2] = 1 - in, want[i][3] = 1;
      }
      if (run(cb, e && shape(e, p, g.full, red) && mmd_encoder_set_bytes(e, 1, v, 48, 0) && mmd_render_draw(e, TRIANGLE, 0, 3, 1, 0) &&
                     mmd_encoder_end(e), "msaa")) {
         /* a sample within 1/256 of an edge may fall either way: a few pixels a quarter off are the rounding of positions */
         float(*got)[4] = pixels(t, N, N, 0, 0);
         char why[240], why1[240];
         const unsigned bad = differ(got, want, N, N, 0.01f, why, sizeof(why)), far = differ(got, want, N, N, 0.26f, why1, sizeof(why1));
         report(fake || (!far && bad <= edges / 20), "format %llu: %u of %u edge pixels off, %u by more than one sample %s", (unsigned long long)formats[fi],
                bad, edges, far, why);
         free(got);
      }
      free(want);
   }
}

/* ---- afbc ---- */
static void
t_afbc(void)
{
   static const unsigned sizes[][2] = {{64, 64}, {100, 70}, {17, 16}, {1000, 333}, {1440, 3088}};
   static const uint64_t formats[] = {BGRA8, RGBA16F, 90};
   for (unsigned fi = 0; fi < 3; fi++)
      for (unsigned si = 0; si < 5; si++) {
         const unsigned w = sizes[si][0], h = sizes[si][1];
         struct NmbTextureDescriptor d = {.type = 2, .format = formats[fi], .width = w, .height = h, .levels = 1, .samples = 1,
                                          .usage = 5, .options = 2 << 4 /* private */};
         NmbTexture *t = mmd_texture_new(dev, &d);
         d.format = BGRA8, d.options = 0;
         NmbTexture *o = mmd_texture_new(dev, &d);
         NmbRenderPipeline *p = pipe_free(rpd(g.tint_vs, g.tint_fs, formats[fi], true)), *c = pipe_free(rpd(g.tri_vs, g.tri_fs, BGRA8, true));
         struct NmbRenderPipelineDescriptor *bd = rpd(g.tint_vs, g.tint_fs, formats[fi], true);
         bd->colors[0].blending = 1;
         bd->colors[0].source_rgb = bd->colors[0].source_alpha = 13, bd->colors[0].destination_rgb = bd->colors[0].destination_alpha = 14;
         NmbRenderPipeline *pb = pipe_free(bd);
         static const float half[4] = {0.5f, 0.5f, 0.5f, 0.5f};
         if (!t || !o || !p || !c || !pb) {
            report(false, "%ux%u of format %llu: %s", w, h, (unsigned long long)formats[fi], mmd_last_error());
            continue;
         }
         /* noise drawn (pass 1), white over it by half after a load (pass 2), sampled into a linear texture (pass 3) */
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         NmbEncoder *e = pass_on(cb, t, false, NULL);
         bool ok = quad(e, p, g.noise, g.near, NULL) && mmd_encoder_end(e);
         e = ok ? pass_on(cb, t, true, NULL) : NULL;
         ok = ok && mmd_render_set_blend_color(e, half) && quad(e, pb, g.white, g.near, NULL) && mmd_encoder_end(e);
         e = ok ? pass_on(cb, o, false, NULL) : NULL;
         ok = ok && quad(e, c, t, g.near, NULL) && mmd_encoder_end(e);
         if (run(cb, ok, "afbc")) {
            float(*want)[4] = calloc((size_t)w * h, 16), (*got)[4] = pixels(o, w, h, 0, 0);
            char why[240];
            for (unsigned i = 0; i < w * h; i++)
               for (unsigned ch = 0; ch < 4; ch++) {
                  const unsigned x = (unsigned)((i % w + 0.5) * N / w), y = (unsigned)((i / w + 0.5) * N / h);
                  want[i][ch] = g.noise_px[y * N + x][ch] * 0.5f + 0.5f;
                  if (formats[fi] == 90 && ch == 3) /* two bits of alpha */
                     want[i][ch] = got[i][ch];
               }
            /* a texel's edge can fall a hair either side of a pixel's centre: 1 in 500 may name the neighbour */
            const unsigned bad = differ(got, want, w, h, 0.009f, why, sizeof(why));
            report(fake || bad <= (size_t)w * h / 500, "%ux%u of format %llu: %u of %u pixels wrong %s", w, h, (unsigned long long)formats[fi], bad, w * h, why);
            free(want);
            free(got);
         }
         mmd_render_pipeline_release(p);
         mmd_render_pipeline_release(pb);
         mmd_render_pipeline_release(c);
         mmd_texture_release(t);
         mmd_texture_release(o);
      }
}

/* ---- clip ---- */
static void
t_clip(void)
{
   static float want[N * N][4];
   NmbFunction *cv = FN(mm_clip_vs), *dv = FN(mm_devbuf_vs), *df = FN(mm_devbuf_fs);
   NmbCommandBuffer *cb;
   NmbEncoder *e;
   {  /* planes x >= 0 and y >= 0 in clip space: the upper right quarter is left */
      NmbRenderPipeline *p = pipe_free(rpd(cv, g.tint_fs, RGBA32F, true));
      memset(want, 0, sizeof(want));
      fill(want, N / 2, 0, N, N / 2, 1, 1, 1, 1);
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, quad(e, p, g.white, g.near, NULL) && mmd_encoder_end(e), "clip distances"))
         judge(g.out, want, 0, "clip distances");
   }
   {  /* positions from a device buffer, a colour from another, a store from the fragment function */
      NmbRenderPipeline *p = pipe_free(rpd(dv, df, RGBA32F, false));
      const float pos[4][4] = {{-1, 1, 0, 1}, {1, 1, 0, 1}, {-1, -1, 0, 1}, {1, -1, 0, 1}}, k[2][4] = {{9, 9, 9, 9}, {0.5f, 0.25f, 2, 1}};
      const float tint[4] = {1, 2, 3, 1};
      NmbBuffer *pb = mmd_buffer_new(dev, sizeof(pos), 0, pos), *kb = mmd_buffer_new(dev, sizeof(k), 0, k), *n = mmd_buffer_new(dev, 64, 0, NULL);
      fill(want, 0, 0, N, N, 0.5f, 0.5f, 6, 1);
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      if (run(cb, e && p && mmd_render_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 1, pb, 0, 2) && mmd_encoder_set_bytes(e, 1, tint, 16, 1) &&
                     mmd_encoder_set_buffer(e, 2, kb, 0, 0) && mmd_encoder_set_buffer(e, 2, n, 0, 3) && mmd_render_draw(e, STRIP, 0, 4, 1, 0) &&
                     mmd_encoder_end(e), "device buffers")) {
         judge(g.out, want, 0, "device buffers in both functions");
         report(fake || *(uint32_t *)mmd_buffer_contents(n) == 1, "the fragment function's store: %u", *(uint32_t *)mmd_buffer_contents(n));
      }
   }
   {  /* viewports with fractions and scissors, on their pixels */
      NmbRenderPipeline *p = pipe_free(rpd(g.tint_vs, g.tint_fs, RGBA32F, true));
      const double vps[3][6] = {{10, 12, 20, 16, 0, 1}, {40, 4, 16, 40, 0, 1}, {-20, 40, 60, 60, 0, 1}};
      const uint64_t scs[3][4] = {{0, 0, N, N}, {44, 8, 100, 20}, {3, 45, 30, 10}};
      memset(want, 0, sizeof(want));
      fill(want, 10, 12, 30, 28, 1, 1, 1, 1);
      fill(want, 44, 8, 56, 28, 1, 1, 1, 1);
      fill(want, 3, 45, 33, 55, 1, 1, 1, 1);
      cb = mmd_command_buffer_new(q);
      e = pass_on(cb, g.out, false, NULL);
      bool ok = e != NULL;
      for (unsigned i = 0; ok && i < 3; i++)
         ok = mmd_render_set_viewport(e, vps[i]) && mmd_render_set_scissor(e, scs[i]) && quad(e, p, g.white, g.near, NULL);
      if (run(cb, ok && mmd_encoder_end(e), "viewports"))
         judge(g.out, want, 0, "viewports and scissors");
   }
}

/* ---- heavy ---- */
static void
t_heavy(void)
{
   enum { COLS = 400, ROWS = 250, W = 1440, H = 3088 };
   NmbTexture *t = tex(2, BGRA8, W, H, 1, 1, 1, 5);
   NmbRenderPipeline *p = pipe_free(rpd(g.tri_vs, g.tri_fs, BGRA8, true)), *pt = pipe_free(rpd(g.tint_vs, g.tint_fs, BGRA8, true));
   float *v = malloc((COLS + 1) * (ROWS + 1) * 16);
   uint32_t *ix = malloc(COLS * ROWS * 24);
   for (unsigned y = 0; y <= ROWS; y++)
      for (unsigned x = 0; x <= COLS; x++) {
         float *o = v + (y * (COLS + 1) + x) * 4;
         o[0] = 2.0f * x / COLS - 1, o[1] = 1 - 2.0f * y / ROWS, o[2] = (float)x / COLS, o[3] = (float)y / ROWS;
      }
   for (unsigned i = 0; i < COLS * ROWS; i++) {
      const uint32_t a = i / COLS * (COLS + 1) + i % COLS, b[6] = {a, a + 1, a + COLS + 1, a + COLS + 1, a + 1, a + COLS + 2};
      memcpy(ix + i * 6, b, 24);
   }
   NmbBuffer *vb = mmd_buffer_new(dev, (COLS + 1) * (ROWS + 1) * 16, 0, v), *ib = mmd_buffer_new(dev, COLS * ROWS * 24, 0, ix);
   free(v);
   free(ix);
   if (!t || !p || !pt || !vb || !ib) {
      report(false, "setup: %s", mmd_last_error());
      return;
   }
   float(*want)[4] = malloc((size_t)W * H * 16);
   bool *edge = calloc((size_t)W * H, 1); /* a pixel's centre on two texels' edge: either is right */
   for (unsigned i = 0; i < W * H; i++) {
      const double u = (i % W + 0.5) * N / W, w = (i / W + 0.5) * N / H;
      memcpy(want[i], g.noise_px[(unsigned)w * N + (unsigned)u], 16);
      edge[i] = fabs(u - round(u)) < 0.004 || fabs(w - round(w)) < 0.004;
   }
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   const double pink[4] = {1, 0, 1, 1};
   NmbEncoder *e = pass_on(cb, t, false, pink);
   char why[240];
   if (run(cb, e && mmd_render_set_pipeline(e, p) && mmd_encoder_set_buffer(e, 1, vb, 0, 0) && mmd_encoder_set_texture(e, 2, g.noise, 0) &&
                  mmd_encoder_set_sampler(e, 2, g.near, 0) && mmd_render_draw_indexed(e, TRIANGLE, COLS * ROWS * 6, 1, ib, 0, 1, 0, 0) &&
                  mmd_encoder_end(e), "200,000 triangles")) {
      float(*got)[4] = pixels(t, W, H, 0, 0);
      for (unsigned i = 0; i < W * H; i++)
         if (edge[i] && !(got[i][0] == 1 && got[i][1] == 0 && got[i][2] == 1))
            memcpy(got[i], want[i], 16);
      const unsigned bad = differ(got, want, W, H, 0.006f, why, sizeof(why));
      report(fake || !bad, "200,000 triangles: %u of %u pixels wrong %s", bad, W * H, why);
      free(got);
   }
   free(edge);
   /* 2,000 draws of one small rectangle each, its place and colour its own */
   cb = mmd_command_buffer_new(q);
   e = pass_on(cb, t, false, NULL);
   bool ok = e && mmd_render_set_pipeline(e, pt) && mmd_encoder_set_texture(e, 2, g.white, 0) && mmd_encoder_set_sampler(e, 2, g.near, 0) &&
             mmd_encoder_set_bytes(e, 1, zero2, 8, 1);
   memset(want, 0, (size_t)W * H * 16);
   for (unsigned i = 0; ok && i < 2000; i++) {
      const unsigned x = i % 40 * 36, y = i / 40 * 60;
      const float tint[4] = {(i % 7) / 6.0f, (i % 11) / 10.0f, (i % 13) / 12.0f, 1};
      float r[16];
      for (unsigned k = 0; k < 4; k++)
         r[k * 4] = 2.0f * (k & 1 ? x + 30 : x) / W - 1, r[k * 4 + 1] = 1 - 2.0f * (k & 2 ? y + 50 : y) / H, r[k * 4 + 2] = r[k * 4 + 3] = 0;
      ok = mmd_encoder_set_bytes(e, 1, r, 64, 0) && mmd_encoder_set_bytes(e, 2, tint, 16, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0);
      for (unsigned b = 0; b < 50; b++)
         for (unsigned a = 0; a < 30; a++)
            memcpy(want[(y + b) * W + x + a], tint, 16);
   }
   if (run(cb, ok && mmd_encoder_end(e), "2,000 draws")) {
      float(*got)[4] = pixels(t, W, H, 0, 0);
      const unsigned bad = differ(got, want, W, H, 0.006f, why, sizeof(why));
      report(fake || !bad, "2,000 draws: %u of %u pixels wrong %s", bad, W * H, why);
      free(got);
   }
   free(want);
}

/* ---- order: every draw over all to the right of its own two columns, dear ones (many vertices) between cheap ones: were
 * two that follow one another swapped, the later one's columns would show the earlier one ---- */
static void
t_order(void)
{
   enum { DRAWS = 720, W = 1440, H = 32, GRID = 56 };
   static float want[W * H][4];
   NmbTexture *t = tex(2, BGRA8, W, H, 1, 1, 1, 5);
   NmbRenderPipeline *p = pipe_free(rpd(g.tint_vs, g.tint_fs, BGRA8, true));
   uint32_t *ix = malloc(GRID * GRID * 24);
   for (unsigned i = 0; i < GRID * GRID; i++) {
      const uint32_t a = i / GRID * (GRID + 1) + i % GRID, b[6] = {a, a + 1, a + GRID + 1, a + GRID + 1, a + 1, a + GRID + 2};
      memcpy(ix + i * 6, b, 24);
   }
   NmbBuffer *ib = mmd_buffer_new(dev, GRID * GRID * 24, 0, ix), *vb = mmd_buffer_new(dev, (GRID + 1) * (GRID + 1) * 16, 0, NULL);
   free(ix);
   if (!t || !p || !ib || !vb) {
      report(false, "setup: %s", mmd_last_error());
      return;
   }
   float *v = mmd_buffer_contents(vb);
   for (unsigned i = 0; i < (GRID + 1) * (GRID + 1); i++) /* two targets wide: moved so that its left edge is where it should */
      v[i * 4] = (i % (GRID + 1)) * 4.0f / GRID - 1, v[i * 4 + 1] = 1 - (i / (GRID + 1)) * 2.0f / GRID, v[i * 4 + 2] = v[i * 4 + 3] = 0;
   for (unsigned turn = 0; turn < 6; turn++) {
      NmbCommandBuffer *cb = mmd_command_buffer_new(q);
      NmbEncoder *e = pass_on(cb, t, false, NULL);
      bool ok = e && mmd_render_set_pipeline(e, p) && mmd_encoder_set_texture(e, 2, g.white, 0) && mmd_encoder_set_sampler(e, 2, g.near, 0);
      for (unsigned i = 0; ok && i < DRAWS; i++) {
         const float tint[4] = {(i & 15) / 15.0f, (i >> 4 & 15) / 15.0f, (i >> 8) / 15.0f, 1}, at[2] = {i * 4.0f / W, 0};
         const bool dear = turn < 2 ? i % 2 == turn : turn < 5 ? i % (turn + 1) == 0 : rnd() < 0.5f;
         ok = mmd_encoder_set_bytes(e, 2, tint, 16, 0) && mmd_encoder_set_bytes(e, 1, at, 8, 1);
         if (dear)
            ok = ok && mmd_encoder_set_buffer(e, 1, vb, 0, 0) &&
                 mmd_render_draw_indexed(e, TRIANGLE, GRID * GRID * 6, 1, ib, 0, 1, 0, 0);
         else {
            const float r[16] = {-1, 1, 0, 0, 3, 1, 0, 0, -1, -1, 0, 0, 3, -1, 0, 0};
            ok = ok && mmd_encoder_set_bytes(e, 1, r, 64, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0);
         }
         for (unsigned k = 0; k < H * 2; k++)
            memcpy(want[k / 2 * W + i * 2 + k % 2], tint, 16);
      }
      if (run(cb, ok && mmd_encoder_end(e), "order"))
         judge(t, want, 0.006f, "720 draws one over another, turn %u", turn);
   }
}

/* ---- speed: frames as a phone's home screen, lists and panes of glass draw them, for MM_REMOTE_RUNS to time ---- */
static struct {
   unsigned w, h; /* the screen's */
   NmbRenderPipeline *paint, *over, *blur, *glass;
   NmbTexture *wall, *icon;
   NmbSampler *linear;
} sp;

/* a rectangle of a w by h target, its texture's (u0, v0)-(u1, v1) on it */
static bool
sheet(NmbEncoder *e, float w, float h, float x, float y, float rw, float rh, const float uv[4])
{
   float r[16];
   for (unsigned k = 0; k < 4; k++) {
      r[k * 4] = 2 * (k & 1 ? x + rw : x) / w - 1;
      r[k * 4 + 1] = 1 - 2 * (k & 2 ? y + rh : y) / h;
      r[k * 4 + 2] = uv ? uv[k & 1 ? 2 : 0] : k & 1;
      r[k * 4 + 3] = uv ? uv[k & 2 ? 3 : 1] : (k & 2) / 2;
   }
   return mmd_encoder_set_bytes(e, 1, r, 64, 0) && mmd_render_draw(e, STRIP, 0, 4, 1, 0);
}

static bool
with(NmbEncoder *e, NmbRenderPipeline *p, NmbTexture *t, const float tint[4])
{
   return e && mmd_render_set_pipeline(e, p) && mmd_encoder_set_texture(e, 2, t, 0) && mmd_encoder_set_sampler(e, 2, sp.linear, 0) &&
          mmd_encoder_set_bytes(e, 1, zero2, 8, 1) && mmd_encoder_set_bytes(e, 2, tint, 16, 0);
}

static NmbTexture *
held(unsigned w, unsigned h, bool shared)
{
   struct NmbTextureDescriptor d = {.type = 2, .format = BGRA8, .width = w, .height = h, .depth = 1, .levels = 1, .samples = 1,
                                    .array_length = 1, .usage = 5, .options = shared ? 0 : 2 << 4 /* private: AFBC */};
   return mmd_texture_new(dev, &d);
}

/* a wallpaper, 12 cards, 60 icons and 600 letters */
static bool
page(NmbEncoder *e)
{
   const float W = sp.w, H = sp.h, u = W / 1440, card[4] = {0.55f, 0.55f, 0.6f, 0.6f}, ink[4] = {0.9f, 0.9f, 0.9f, 0.9f};
   bool ok = with(e, sp.paint, sp.wall, ones4) && sheet(e, W, H, 0, 0, W, H, NULL) && with(e, sp.over, g.white, card);
   for (unsigned i = 0; ok && i < 12; i++)
      ok = sheet(e, W, H, 40 * u, (60 + 250 * i) * u, W - 80 * u, 230 * u, NULL);
   ok = ok && with(e, sp.over, sp.icon, ones4);
   for (unsigned i = 0; ok && i < 60; i++)
      ok = sheet(e, W, H, (80 + 260 * (i % 5)) * u, (85 + 250 * (i / 5)) * u, 180 * u, 180 * u, NULL);
   ok = ok && with(e, sp.over, g.white, ink);
   for (unsigned i = 0; ok && i < 600; i++)
      ok = sheet(e, W, H, (70 + 26 * (i % 50)) * u, (270 + 250 * (i / 50)) * u, 18 * u, 14 * u, NULL);
   return ok;
}

/* `from`'s part (x, y, w, h) blurred: halved `halves` times and doubled again all but once */
static NmbTexture *
blurred(NmbCommandBuffer *cb, NmbTexture *from, float x, float y, float w, float h, unsigned halves)
{
   struct NmbTextureDescriptor d;
   mmd_texture_describe(from, &d);
   NmbTexture *at = from;
   for (unsigned i = 1; at && i < 2 * halves; i++) {
      const unsigned n = i <= halves ? i : 2 * halves - i;
      NmbTexture *to = held((unsigned)w >> n, (unsigned)h >> n, false);
      struct NmbTextureDescriptor a;
      mmd_texture_describe(at, &a);
      const float k[4] = {1.0f / a.width, 1.0f / a.height}, uv[4] = {x / d.width, y / d.height, (x + w) / d.width, (y + h) / d.height};
      NmbEncoder *e = to ? pass_on(cb, to, false, NULL) : NULL;
      at = with(e, sp.blur, at, k) && sheet(e, 1, 1, 0, 0, 1, 1, at == from ? uv : NULL) && mmd_encoder_end(e) ? to : NULL;
   }
   return at;
}

/* a pane of glass at (x, y) of the target over a blurred copy of its part (bx, by, bw, bh) */
static bool
pane(NmbEncoder *e, NmbTexture *soft, NmbTexture *sharp, const float b[4], float x, float y, float w, float h, float r)
{
   const float k[16] = {w, h, r, r * 0.8f, r * 0.6f, 1 / b[2], 1 / b[3], 0.35f, w / b[2], h / b[3], (x - b[0]) / b[2], (y - b[1]) / b[3], 0.3f, 0.5f, 0.04f};
   return e && mmd_render_set_pipeline(e, sp.glass) && mmd_encoder_set_texture(e, 2, soft, 0) && mmd_encoder_set_texture(e, 2, sharp, 1) &&
          mmd_encoder_set_sampler(e, 2, sp.linear, 0) && mmd_encoder_set_bytes(e, 1, zero2, 8, 1) &&
          mmd_encoder_set_bytes(e, 2, k, 64, 0) && sheet(e, (float)sp.w, (float)sp.h, x, y, w, h, NULL);
}

static void
dump(NmbTexture *t, const char *name)
{
   const char *dir = getenv("MM_SPEED_DUMP");
   char path[300];
   snprintf(path, sizeof(path), "%s/%s-%u.ppm", dir ? dir : "", name, sp.w);
   FILE *f = dir ? fopen(path, "wb") : NULL;
   if (!f)
      return;
   float(*p)[4] = pixels(t, sp.w, sp.h, 0, 0);
   fprintf(f, "P6 %u %u 255\n", sp.w, sp.h);
   for (unsigned i = 0; i < sp.w * sp.h; i++)
      for (unsigned c = 0; c < 3; c++)
         fputc((int)(p[i][c] * 255 + 0.5f), f);
   free(p);
   fclose(f);
}

static void
t_speed(void)
{
   NmbFunction *fb = FN(mm_blur_fs), *fg = FN(mm_glass_fs);
   sp.linear = sampler(1, 0, 0, 0);
   sp.paint = pipe_free(rpd(g.tri_vs, g.tint_fs, BGRA8, true));
   sp.blur = pipe_free(rpd(g.tri_vs, fb, BGRA8, true));
   for (unsigned i = 0; i < 2; i++) {
      struct NmbRenderPipelineDescriptor *d = rpd(g.tri_vs, i ? fg : g.tint_fs, BGRA8, true);
      d->colors[0].blending = 1; /* source over, premultiplied */
      d->colors[0].source_rgb = d->colors[0].source_alpha = 1;
      d->colors[0].destination_rgb = d->colors[0].destination_alpha = 5;
      *(i ? &sp.glass : &sp.over) = pipe_free(d);
   }
   /* 1440 is the panel; 1080 and 720 what it can also be asked for, scaled up by the display */
   static const unsigned widths[] = {1440, 1080, 720};
   const char *one = getenv("MM_SPEED_WIDTH");
   for (unsigned s = 0; s < 3; s++) {
      if (one && (unsigned)atoi(one) != widths[s])
         continue;
      const unsigned W = sp.w = widths[s], H = sp.h = W * 3088 / 1440 & ~1u;
      const float u = W / 1440.0f;
      sp.wall = tex(2, BGRA8, 512, 1024, 1, 1, 1, 1);
      sp.icon = tex(2, BGRA8, 180, 180, 1, 1, 1, 1);
      uint8_t *px = malloc(512 * 1024 * 4);
      for (unsigned i = 0; i < 512 * 1024; i++) {
         const float x = i % 512 / 512.0f, y = i / 512 / 1024.0f, z = 0.5f + 0.5f * sinf(9 * x + 14 * y * y);
         px[i * 4] = (uint8_t)(255 * (0.35f + 0.6f * z * (1 - y))), px[i * 4 + 1] = (uint8_t)(255 * (0.2f + 0.5f * z * x)), px[i * 4 + 2] = (uint8_t)(255 * (0.3f + 0.6f * y * z)), px[i * 4 + 3] = 255;
      }
      const uint64_t rw[6] = {0, 0, 0, 512, 1024, 1}, ri[6] = {0, 0, 0, 180, 180, 1};
      bool ok = sp.wall && mmd_texture_replace(sp.wall, rw, 0, 0, px, 2048, 0, 2048 * 1024);
      for (unsigned i = 0; i < 180 * 180; i++) {
         const float x = fmaxf(fabsf(i % 180 - 89.5f) - 49, 0), y = fmaxf(fabsf(i / 180 - 89.5f) - 49, 0), a = fminf(fmaxf(40.5f - sqrtf(x * x + y * y), 0), 1);
         px[i * 4] = (uint8_t)(230 * a), px[i * 4 + 1] = (uint8_t)(a * (90 + i / 180)), px[i * 4 + 2] = (uint8_t)(a * (i % 180)), px[i * 4 + 3] = (uint8_t)(255 * a);
      }
      ok = ok && sp.icon && mmd_texture_replace(sp.icon, ri, 0, 0, px, 720, 0, 720 * 180);
      free(px);
      NmbTexture *screen = held(W, H, true), *scene = held(W, H, false);
      if (!ok || !screen || !scene || !sp.paint || !sp.over || !sp.blur || !sp.glass) {
         report(false, "setup: %s", mmd_last_error());
         return;
      }
      static const char *const names[] = {"cleared", "wallpaper", "page", "page, glass bars", "page behind a glass control centre"};
      for (unsigned n = 0; n < 5; n++) {
         fprintf(stderr, "speed: %ux%u %s\n", W, H, names[n]);
         NmbCommandBuffer *cb = mmd_command_buffer_new(q);
         const double black[4] = {0, 0, 0, 1};
         NmbEncoder *e;
         if (n < 3) {
            e = pass_on(cb, screen, false, black);
            ok = e && (n == 0 || (n == 1 ? with(e, sp.paint, sp.wall, ones4) && sheet(e, W, H, 0, 0, W, H, NULL) : page(e))) && mmd_encoder_end(e);
         } else if (n == 3) {
            const float top[4] = {0, 0, W, 320 * u}, low[4] = {0, H - 420 * u, W, 420 * u};
            e = pass_on(cb, scene, false, black);
            ok = page(e) && mmd_encoder_end(e);
            NmbTexture *a = ok ? blurred(cb, scene, top[0], top[1], top[2], top[3], 3) : NULL, *b = a ? blurred(cb, scene, low[0], low[1], low[2], low[3], 3) : NULL;
            e = b ? pass_on(cb, screen, false, black) : NULL;
            ok = with(e, sp.paint, scene, ones4) && sheet(e, W, H, 0, 0, W, H, NULL) && pane(e, a, a, top, 40 * u, 100 * u, 160 * u, 160 * u, 80 * u) &&
                 pane(e, a, a, top, 1100 * u, 100 * u, 300 * u, 160 * u, 80 * u) && pane(e, b, b, low, 60 * u, H - 320 * u, 1060 * u, 240 * u, 120 * u) &&
                 pane(e, b, b, low, 1150 * u, H - 320 * u, 240 * u, 240 * u, 120 * u) && mmd_encoder_end(e);
         } else {
            const float all[4] = {0, 0, W, H}, dim[4] = {0.7f, 0.7f, 0.7f, 1};
            e = pass_on(cb, scene, false, black);
            ok = page(e) && mmd_encoder_end(e);
            NmbTexture *a = ok ? blurred(cb, scene, 0, 0, W, H, 4) : NULL;
            e = a ? pass_on(cb, screen, false, black) : NULL;
            ok = with(e, sp.paint, a, dim) && sheet(e, W, H, 0, 0, W, H, NULL);
            for (unsigned i = 0; ok && i < 24; i++)
               ok = pane(e, a, scene, all, (100 + 320 * (i % 4)) * u, (500 + 340 * (i / 4)) * u, 280 * u, 280 * u, (i % 3 ? 140 : 80) * u);
            ok = ok && mmd_encoder_end(e);
         }
         if (run(cb, ok, names[n])) {
            report(true, "%ux%u %s", W, H, names[n]);
            if (n > 1)
               dump(screen, n == 2 ? "page" : n == 3 ? "bars" : "centre");
         }
      }
   }
}

int
mmtest_pictures(NmbDevice *d, NmbQueue *queue, char **names, int count, bool f)
{
   static const struct {
      const char *name;
      void (*run)(void);
   } groups[] = {{"sample", t_sample}, {"target", t_target}, {"blend", t_blend}, {"shapes", t_shapes}, {"sampler", t_sampler},
                 {"types", t_types},   {"compute", t_compute}, {"msaa", t_msaa}, {"afbc", t_afbc},     {"clip", t_clip},
                 {"heavy", t_heavy}, {"order", t_order}, {"speed", t_speed}};
   dev = d, q = queue, fake = f, group = "setup";
   only = getenv("MM_PICTURES_FORMAT") ? (unsigned)atoi(getenv("MM_PICTURES_FORMAT")) : 0;
   setvbuf(stdout, NULL, _IOLBF, 0);
   if (!setup())
      return 1;
   for (unsigned i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
      bool on = count == 0 && groups[i].run != t_speed;
      for (int n = 0; n < count; n++)
         on |= strcmp(names[n], groups[i].name) == 0;
      if (!on)
         continue;
      const unsigned t0 = tests, b0 = bad_tests;
      group = groups[i].name;
      groups[i].run();
      printf("mali-metal: pictures: %s: %u of %u right\n", group, tests - t0 - (bad_tests - b0), tests - t0);
      fflush(stdout);
   }
   printf("mali-metal: mmtest pictures: %u of %u right: %s%s\n", tests - bad_tests, tests, bad_tests ? "FAIL" : "PASS",
          fake ? " (fake GPU: nothing executes)" : "");
   return bad_tests ? 1 : 0;
}
