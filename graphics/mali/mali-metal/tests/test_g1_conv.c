/* SPDX-License-Identifier: MIT */
/*
 * G1: the held formats' conversions as GPU passes (src/conv.h).
 *
 *   math:     the conversion functions' arithmetic (mm_conv_emulate, the same lines as the NIR) against the CPU path,
 *             run by the driver with MM_CPU_SHADOWS=1 on the same bytes, for every held format, matrix, range and
 *             direction, odd sizes, 207x426 and 828x1702: equal bit for bit, and the bytes around the planes (row
 *             padding, the gap between planes) as the CPU path leaves them;
 *   encode:   in a command buffer, a load pass before a pass that reads a held texture, none where the shadow is
 *             current, the stores at its end; one segment (not synced), every chain clean under pandecode, nothing
 *             converted on the CPU;
 *   replay:   an app-close frame (the closing app's 'w30r' layer, a 'b3a8' search bar, a '420v' snapshot, the display)
 *             five times: no CPU conversion, no synced command buffer;
 *   mutation: each mutation of mm_conv_mutation caught by the test that should catch it.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "conv.h"
#include "mm_test.h"
#include "mmd_abi.h"
#include "mm_tri_air.h"

struct g1_frame {
   NmbDevice *dev;
   struct mm_fake_gpu *f;
   NmbQueue *q;
   NmbLibrary *vl, *fl;
   NmbFunction *vs, *fs;
   NmbBuffer *vbo;
   NmbSampler *smp;
   NmbTexture *target;
   NmbRenderPipeline *rp, *rp_xr; /* drawing into format 80, into BGR10_XR (554) */
};

static bool
g1_open(struct g1_frame *fr)
{
   memset(fr, 0, sizeof(*fr));
   fr->dev = mmd_device_open("fake", NULL);
   if (!fr->dev)
      return false;
   fr->f = mm_objects_fake_gpu(fr->dev);
   fr->q = mmd_queue_new(fr->dev);
   fr->vl = mmd_library_new(fr->dev, mm_tri_vs_bc, mm_tri_vs_bc_size, true);
   fr->fl = mmd_library_new(fr->dev, mm_tri_fs_bc, mm_tri_fs_bc_size, true);
   fr->vs = fr->vl ? mmd_function_new(fr->vl, "mm_tri_vs") : NULL;
   fr->fs = fr->fl ? mmd_function_new(fr->fl, "mm_tri_fs") : NULL;
   const float v[] = {-1, -1, 0, 1, 1, -1, 1, 1, -1, 1, 0, 0, 1, 1, 1, 0};
   fr->vbo = mmd_buffer_new(fr->dev, sizeof(v), 0, v);
   struct NmbSamplerDescriptor sd = {.min_filter = 0, .mag_filter = 0, .normalized = 1, .lod_max = 1000};
   fr->smp = mmd_sampler_new(fr->dev, &sd);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1,
                                     .usage = 5};
   fr->target = mmd_texture_new(fr->dev, &td);
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   if (rpd && fr->vs && fr->fs) {
      rpd->vertex = fr->vs;
      rpd->fragment = fr->fs;
      rpd->colors[0] = (struct NmbColorAttachment){.format = 80, .write_mask = 0xf};
      rpd->vertex_inputs = 1;
      rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
      rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
      rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
      fr->rp = mmd_render_pipeline_new(fr->dev, rpd);
      rpd->colors[0].format = 554;
      fr->rp_xr = mmd_render_pipeline_new(fr->dev, rpd);
   }
   free(rpd);
   return fr->vbo && fr->smp && fr->target && fr->rp && fr->rp_xr;
}

static void
g1_close(struct g1_frame *fr)
{
   mmd_render_pipeline_release(fr->rp);
   mmd_render_pipeline_release(fr->rp_xr);
   mmd_texture_release(fr->target);
   mmd_sampler_release(fr->smp);
   mmd_buffer_release(fr->vbo);
   mmd_function_release(fr->vs);
   mmd_function_release(fr->fs);
   mmd_library_release(fr->vl);
   mmd_library_release(fr->fl);
   mmd_queue_release(fr->q);
   mmd_device_release(fr->dev);
}

/* One pass into TARGET (load, store), drawing a quad that samples SAMPLED when given, encoded in cb */
static bool
g1_encode(struct g1_frame *fr, NmbCommandBuffer *cb, NmbTexture *target, uint64_t load, uint64_t store,
          NmbTexture *sampled)
{
   struct NmbTextureDescriptor td;
   mmd_texture_describe(target, &td);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = load, .store = store};
   pass->width = td.width;
   pass->height = td.height;
   NmbEncoder *e = mmd_render_encoder_new(cb, pass);
   free(pass);
   bool ok = e != NULL;
   if (ok && sampled)
      ok = mmd_render_set_pipeline(e, td.format == 554 ? fr->rp_xr : fr->rp) && mmd_encoder_set_buffer(e, 1, fr->vbo, 0, 30) &&
           mmd_encoder_set_texture(e, 2, sampled, 0) && mmd_encoder_set_sampler(e, 2, fr->smp, 0) &&
           mmd_render_draw(e, 4, 0, 4, 1, 0);
   if (ok)
      return mmd_encoder_end(e);
   if (e)
      mmd_encoder_discard(e);
   return false;
}

static bool
g1_run(NmbCommandBuffer *cb)
{
   return mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 2000) == 0 &&
          mmd_command_buffer_status(cb) == 4;
}

/* One pass, committed and waited for */
static bool
g1_pass(struct g1_frame *fr, NmbTexture *target, uint64_t load, uint64_t store, NmbTexture *sampled)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(fr->q);
   const bool ok = cb && g1_encode(fr, cb, target, load, store, sampled) && g1_run(cb);
   mmd_command_buffer_release(cb);
   return ok;
}

static uint32_t g1_seed = 0x6a09e667;

static uint32_t
g1_rand(void)
{
   g1_seed ^= g1_seed << 13;
   g1_seed ^= g1_seed >> 17;
   g1_seed ^= g1_seed << 5;
   return g1_seed;
}

static void
g1_fill(uint8_t *m, size_t n)
{
   for (size_t i = 0; i < n; i++)
      m[i] = (uint8_t)g1_rand();
}

/* A half: half of them any bits (NaN, infinities, negatives, huge), the rest in [0, 2) */
static uint16_t
g1_half(void)
{
   const uint32_t r = g1_rand();
   return (r & 0x10000) ? (uint16_t)r : (uint16_t)(r & 0x3fff);
}

static uint16_t *g1_lut;

static struct mm_conv_plane
g1_view(uint8_t *cpu, const struct mm_conv_view *v)
{
   struct mm_conv_plane p = {.bytes = cpu, .pitch = v->pitch, .w = (uint32_t)v->w, .h = (uint32_t)v->h};
   switch (v->format) {
   case 13: p.channels = 1, p.size = 1; break;
   case 23: p.channels = 1, p.size = 2; break;
   case 33: p.channels = 2, p.size = 1; break;
   case 53: p.channels = 1, p.size = 4; break;
   case 63: p.channels = 2, p.size = 2; break;
   case 113: p.channels = 4, p.size = 2; break;
   default: p.bytes = NULL; break;
   }
   if (!v->gpu)
      p.bytes = NULL;
   return p;
}

/* A surface: the pages, their import, its GPU address */
struct g1_surf {
   uint8_t *mem;
   size_t size;
   NmbBuffer *buf;
   uint64_t gpu0;
};

static uint8_t *
g1_cpu(const struct g1_surf *s, uint8_t *mem, const struct mm_conv_view *v)
{
   return v->gpu ? mem + (v->gpu - s->gpu0) : NULL;
}

/* What a held texture is over: the format, the surface's OSType ('w30r' formats: 0), the planes' layout */
struct g1_case {
   uint64_t format;
   uint32_t ostype;
   unsigned w, h, plane;
   int matrix; /* 0 601, 1 709, 2 2020 */
};

static const char *const g1_matrix_name[3] = {NULL, "ITU_R_709_2", "ITU_R_2020"};

static uint32_t
g1_cc(const char *s)
{
   return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 | (uint32_t)(uint8_t)s[2] << 8 | (uint8_t)s[3];
}

/* The two-plane YCbCr formats' codes and chroma (src/ycbcr.h, mo_ycc_format) */
static const struct g1_ycc {
   uint64_t format;
   unsigned bits, sub; /* sub: 0 4:2:0, 1 4:2:2, 2 4:4:4 */
   bool packed;
} g1_ycc_info[] = {
   {500, 8, 0, 0},  {502, 8, 1, 0},  {503, 8, 2, 0},  {505, 10, 0, 0}, {506, 10, 1, 0}, {507, 10, 2, 0},
   {508, 10, 0, 1}, {509, 10, 1, 1}, {510, 10, 2, 1}, {520, 8, 0, 0},  {522, 8, 1, 0},  {523, 8, 2, 0},
   {525, 10, 0, 0}, {526, 10, 1, 0}, {527, 10, 2, 0}, {528, 10, 0, 1}, {529, 10, 1, 1}, {530, 10, 2, 1},
   {540, 8, 0, 0},  {541, 8, 1, 0},  {542, 8, 2, 0},  {543, 10, 0, 0}, {544, 10, 1, 0}, {545, 10, 2, 0},
};

static const struct g1_ycc *
g1_ycc_of(uint64_t format)
{
   for (unsigned i = 0; i < sizeof(g1_ycc_info) / sizeof(g1_ycc_info[0]); i++)
      if (g1_ycc_info[i].format == format)
         return &g1_ycc_info[i];
   return &g1_ycc_info[0];
}

/* The surface's OSType for a YCbCr format: its codes and chroma, the range */
static uint32_t
g1_ycc_ostype(uint64_t format, bool video)
{
   static const char *const n8[3][2] = {{"420f", "420v"}, {"422f", "422v"}, {"444f", "444v"}};
   static const char *const n10[3][2] = {{"xf20", "x420"}, {"xf22", "x422"}, {"xf44", "x444"}};
   static const char *const np[3][2] = {{"pf20", "p420"}, {"pf22", "p422"}, {"pf44", "p444"}};
   const struct g1_ycc *f = g1_ycc_of(format);
   return g1_cc((f->bits == 8 ? n8 : f->packed ? np : n10)[f->sub][video]);
}

/* The planes' places: plane 0 at 4096, rows a multiple of 64 bytes plus 64 of padding, plane 1 after a gap */
struct g1_layout {
   uint64_t off0, pitch0, off1, pitch1, size;
};

static uint64_t
g1_align(uint64_t v, uint64_t a)
{
   return (v + a - 1) / a * a;
}

static NmbTexture *
g1_texture(NmbDevice *d, const struct g1_case *c, struct g1_surf *s, bool video, struct g1_layout *l)
{
   const uint64_t w = c->w, h = c->h;
   struct NmbTextureDescriptor td = {.type = 2, .format = c->format, .width = w, .height = h, .levels = 1,
                                     .samples = 1, .usage = 5};
   uint64_t row0 = 0, row1 = 0, rows1 = h;
   const bool xr = c->format >= 550 && c->format <= 555, x6 = c->format >= 576 && c->format <= 579;
   if (xr || x6) {
      const unsigned bpp = c->format == 552 || c->format == 553 ? 8 : (c->format == 576 || c->format == 577) ? 2 : 4;
      row0 = w * bpp;
      row1 = c->format <= 551 ? w : 0;
   } else {
      const struct g1_ycc *f = g1_ycc_of(c->format);
      const bool packed = f->packed;
      const unsigned bits = f->bits, sub = f->sub;
      const uint64_t cw = sub < 2 ? (w + 1) / 2 : w;
      rows1 = sub == 0 ? (h + 1) / 2 : h;
      const unsigned unit = packed ? 4 : bits == 8 ? 1 : 2;
      row0 = (packed ? (w + 2) / 3 : w) * unit;
      row1 = (packed ? (2 * cw + 2) / 3 : 2 * cw) * unit;
   }
   l->off0 = 4096;
   l->pitch0 = g1_align(row0, 64) + 64;
   l->off1 = row1 ? g1_align(l->off0 + l->pitch0 * h, 4096) + 4096 : 0;
   l->pitch1 = row1 ? g1_align(row1, 64) + 64 : 0;
   l->size = g1_align((row1 ? l->off1 + l->pitch1 * rows1 : l->off0 + l->pitch0 * h) + 4096, 16384);
   if (c->plane == 1) { /* plane 1 of an unpacked surface read as the format's luma: the codes in plane 1's rows */
      l->pitch1 = l->pitch0 = g1_align(row1 > row0 ? row1 : row0, 64) + 64;
      l->off1 = g1_align(l->off0 + l->pitch0 * h, 4096) + 4096;
      l->size = g1_align(l->off1 + l->pitch1 * h + 4096, 16384);
   }
   s->size = l->size;
   if (posix_memalign((void **)&s->mem, 16384, s->size))
      return NULL;
   g1_fill(s->mem, s->size);
   s->buf = mmd_buffer_new_no_copy(d, s->mem, s->size, 0);
   s->gpu0 = s->buf ? mmd_buffer_gpu_address(s->buf) : 0;
   if (!s->buf)
      return NULL;
   if (xr && c->format <= 551) {
      const struct NmbSurfacePlane sp = {.offset = l->off0, .bytes_per_row = l->pitch0, .planar = true,
                                         .has_ycbcr = true, .pixel_format = g1_cc("b3a8"), .plane = 0, .width = w,
                                         .height = h, .chroma_offset = l->off1, .chroma_bytes_per_row = l->pitch1};
      return mmd_texture_new_iosurface(s->buf, &td, &sp);
   }
   if (xr || x6)
      return mmd_texture_new_on_buffer(s->buf, &td, l->off0, l->pitch0, true);
   const struct NmbSurfacePlane sp = {.offset = c->plane == 1 ? l->off1 : l->off0,
                                      .bytes_per_row = c->plane == 1 ? l->pitch1 : l->pitch0, .planar = true,
                                      .has_ycbcr = true, .pixel_format = c->ostype ? c->ostype : g1_ycc_ostype(c->format, video),
                                      .plane = c->plane, .width = w, .height = h, .chroma_offset = l->off1,
                                      .chroma_bytes_per_row = l->pitch1, .matrix = g1_matrix_name[c->matrix]};
   return mmd_texture_new_iosurface(s->buf, &td, &sp);
}

static void
g1_surf_free(struct g1_surf *s)
{
   mmd_buffer_release(s->buf);
   free(s->mem);
   memset(s, 0, sizeof(*s));
}

/* One case, both directions: the CPU path's result against the emulation's, bit for bit; *mismatch: the bytes that
 * differ (loads: of the shadow; stores: of the whole surface, padding and gaps included) */
static bool
g1_case_run(struct g1_frame *fr, const struct g1_case *c, bool video, uint64_t mismatch[2], uint64_t *outside,
            bool *stored)
{
   mismatch[0] = mismatch[1] = 0;
   *outside = 0;
   *stored = false;
   struct g1_surf s = {0};
   struct g1_layout l;
   NmbTexture *t = g1_texture(fr->dev, c, &s, video, &l);
   struct mm_conv_info ci;
   void *shadow = NULL;
   uint64_t sgpu = 0, spitch = 0;
   struct mm_xr_stats st;
   bool ok = t && mm_objects_texture_conv(t, &ci) && mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st) &&
             ci.shadow.gpu == sgpu && ci.shadow.pitch == spitch;
   const uint32_t w = c->w, h = c->h;
   /* load: the CPU path at the pass's submit */
   ok = ok && g1_pass(fr, fr->target, 2, 1, t);
   uint8_t *emu = ok ? calloc((size_t)w * h, 8) : NULL;
   if (emu) {
      struct mm_conv_key k;
      memcpy(&k, ci.load, sizeof(k));
      const struct mm_conv_plane tex[3] = {
         {.bytes = (uint8_t *)g1_lut, .pitch = MM_CONV_LUT_W * 2, .w = MM_CONV_LUT_W, .h = MM_CONV_LUT_H,
          .channels = 1, .size = 2},
         g1_view(g1_cpu(&s, s.mem, &ci.a), &ci.a), g1_view(g1_cpu(&s, s.mem, &ci.b), &ci.b)};
      const struct mm_conv_plane rt[2] = {{.bytes = emu, .pitch = (uint64_t)w * 8, .w = w, .h = h, .channels = 4,
                                           .size = 2}};
      *outside += mm_conv_emulate(&k, tex, rt, ci.push);
      for (uint32_t y = 0; y < h; y++) {
         const uint8_t *a = (const uint8_t *)shadow + y * spitch, *b = emu + (size_t)y * w * 8;
         for (uint32_t i = 0; i < w * 8; i++)
            mismatch[0] += a[i] != b[i];
      }
   } else
      ok = false;
   free(emu);
   mmd_texture_release(t);
   t = NULL;
   /* store: a fresh texture (every row written), random halves in its shadow, a pass that stores and draws nothing */
   if (ok) {
      g1_fill(s.mem, s.size);
      struct g1_surf s2 = s;
      mmd_buffer_release(s.buf);
      s2.buf = mmd_buffer_new_no_copy(fr->dev, s.mem, s.size, 0);
      s2.gpu0 = s2.buf ? mmd_buffer_gpu_address(s2.buf) : 0;
      s = s2;
      /* the same texture again over the re-imported pages */
      struct NmbTextureDescriptor td = {.type = 2, .format = c->format, .width = w, .height = h, .levels = 1,
                                        .samples = 1, .usage = 5};
      if (c->format >= 550 && c->format <= 551) {
         const struct NmbSurfacePlane sp = {.offset = l.off0, .bytes_per_row = l.pitch0, .planar = true,
                                            .has_ycbcr = true, .pixel_format = g1_cc("b3a8"), .plane = 0, .width = w,
                                            .height = h, .chroma_offset = l.off1, .chroma_bytes_per_row = l.pitch1};
         t = s.buf ? mmd_texture_new_iosurface(s.buf, &td, &sp) : NULL;
      } else if ((c->format >= 552 && c->format <= 555) || (c->format >= 576 && c->format <= 579)) {
         t = s.buf ? mmd_texture_new_on_buffer(s.buf, &td, l.off0, l.pitch0, true) : NULL;
      } else {
         const struct NmbSurfacePlane sp = {.offset = c->plane == 1 ? l.off1 : l.off0,
                                            .bytes_per_row = c->plane == 1 ? l.pitch1 : l.pitch0, .planar = true,
                                            .has_ycbcr = true,
                                            .pixel_format = c->ostype ? c->ostype : g1_ycc_ostype(c->format, video),
                                            .plane = c->plane, .width = w, .height = h, .chroma_offset = l.off1,
                                            .chroma_bytes_per_row = l.pitch1, .matrix = g1_matrix_name[c->matrix]};
         t = s.buf ? mmd_texture_new_iosurface(s.buf, &td, &sp) : NULL;
      }
      ok = t && mm_objects_texture_conv(t, &ci) && mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st);
      if (ok && ci.nr_store) {
         uint16_t *in = malloc((size_t)spitch * h);
         uint8_t *before = malloc(s.size);
         ok = in && before;
         for (uint32_t y = 0; ok && y < h; y++)
            for (uint32_t x = 0; x < w * 4; x++)
               ((uint16_t *)((uint8_t *)shadow + y * spitch))[x] = g1_half();
         if (ok) {
            memcpy(in, shadow, (size_t)spitch * h);
            memcpy(before, s.mem, s.size);
            ok = g1_pass(fr, t, 0, 1, NULL);
         }
         if (ok) {
            const struct mm_conv_view sv = {.gpu = 1, .pitch = spitch, .w = w, .h = h, .format = 113};
            for (unsigned i = 0; i < ci.nr_store; i++) {
               struct mm_conv_key k;
               memcpy(&k, ci.store[i], sizeof(k));
               const bool mrt = k.kind == MM_CONV_YCC_STORE_444 || (k.kind == MM_CONV_XR_STORE && k.alpha);
               const struct mm_conv_view *v0 = k.kind == MM_CONV_YCC_STORE_CHROMA ? &ci.b : &ci.a;
               const struct mm_conv_plane tex[3] = {
                  {.bytes = (uint8_t *)g1_lut, .pitch = MM_CONV_LUT_W * 2, .w = MM_CONV_LUT_W, .h = MM_CONV_LUT_H,
                   .channels = 1, .size = 2},
                  g1_view((uint8_t *)in, &sv)};
               const struct mm_conv_plane rt[2] = {g1_view(g1_cpu(&s, before, v0), v0),
                                                   mrt ? g1_view(g1_cpu(&s, before, &ci.b), &ci.b)
                                                       : (struct mm_conv_plane){0}};
               ok = ok && rt[0].w == ci.store_w[i] && rt[0].h == ci.store_h[i];
               *outside += mm_conv_emulate(&k, tex, rt, ci.push);
            }
            for (size_t i = 0; i < s.size; i++)
               mismatch[1] += before[i] != s.mem[i];
            *stored = true;
         }
         free(in);
         free(before);
      }
      mmd_texture_release(t);
   }
   g1_surf_free(&s);
   return ok;
}

static const uint64_t g1_xr_formats[] = {550, 551, 552, 553, 554, 555, 576, 577, 578, 579};
static const uint64_t g1_ycc_formats[] = {500, 502, 503, 505, 506, 507, 508, 509, 510, 520, 522, 523,
                                          525, 526, 527, 528, 529, 530, 540, 541, 542, 543, 544, 545};

static void
test_g1_math(struct g1_frame *fr)
{
   static const unsigned sizes[][2] = {{1, 1}, {13, 7}, {14, 8}, {207, 426}};
   uint64_t cases = 0, loads = 0, stores = 0, bad[2] = {0, 0}, outside = 0;
   for (unsigned si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
      for (unsigned fi = 0; fi < sizeof(g1_xr_formats) / sizeof(g1_xr_formats[0]); fi++) {
         const struct g1_case c = {.format = g1_xr_formats[fi], .w = sizes[si][0], .h = sizes[si][1]};
         uint64_t mm[2], out;
         bool stored;
         const bool ok = g1_case_run(fr, &c, false, mm, &out, &stored);
         CHECK(ok && !mm[0] && !mm[1] && !out && stored, "XR format %llu %ux%u: the GPU arithmetic is the CPU path's "
               "(%llu shadow bytes differ after a load, %llu surface bytes after a store, %llu reads outside): %s",
               (unsigned long long)c.format, c.w, c.h, (unsigned long long)mm[0], (unsigned long long)mm[1],
               (unsigned long long)out, mmd_last_error());
         cases++, loads++, stores += stored;
      }
      for (unsigned fi = 0; fi < sizeof(g1_ycc_formats) / sizeof(g1_ycc_formats[0]); fi++)
         for (unsigned video = 0; video < 2; video++)
            for (int m = 0; m < 3; m++) {
               const struct g1_case c = {.format = g1_ycc_formats[fi], .w = sizes[si][0], .h = sizes[si][1],
                                         .matrix = m};
               uint64_t mm[2], out;
               bool stored;
               const bool ok = g1_case_run(fr, &c, video, mm, &out, &stored);
               bad[0] += mm[0], bad[1] += mm[1], outside += out;
               cases++, loads++, stores += stored;
               CHECK(ok && !mm[0] && !mm[1] && !out, "YCbCr format %llu %ux%u %s range matrix %d: the GPU arithmetic "
                     "is the CPU path's (%llu shadow bytes differ after a load, %llu surface bytes after a store, %llu "
                     "reads outside): %s", (unsigned long long)c.format, c.w, c.h, video ? "video" : "full", m,
                     (unsigned long long)mm[0], (unsigned long long)mm[1], (unsigned long long)out, mmd_last_error());
            }
   }
   /* '_RB4' (8-bit, full range, 4:4:4) under the 8-bit 4:4:4 formats; plane 1 of unpacked surfaces */
   static const struct g1_case extra[] = {
      {.format = 542, .ostype = 0x5f524234, .w = 207, .h = 426}, {.format = 503, .ostype = 0x5f524234, .w = 13, .h = 7},
      {.format = 523, .ostype = 0x5f524234, .w = 13, .h = 7},    {.format = 542, .ostype = 0x5f524234, .w = 1, .h = 1},
      {.format = 503, .ostype = 0x34343466, .w = 13, .h = 7, .plane = 1},
      {.format = 502, .ostype = 0x34323276, .w = 14, .h = 8, .plane = 1},
      {.format = 507, .ostype = 0x78663434, .w = 13, .h = 7, .plane = 1},
   };
   for (unsigned i = 0; i < sizeof(extra) / sizeof(extra[0]); i++) {
      uint64_t mm[2], out;
      bool stored;
      const bool ok = g1_case_run(fr, &extra[i], extra[i].ostype == 0x34323276, mm, &out, &stored);
      cases++, loads++, stores += stored;
      CHECK(ok && !mm[0] && !mm[1] && !out, "format %llu over '%c%c%c%c' plane %u %ux%u: the GPU arithmetic is the "
            "CPU path's (%llu, %llu bytes differ, %llu reads outside): %s", (unsigned long long)extra[i].format,
            (char)(extra[i].ostype >> 24), (char)(extra[i].ostype >> 16), (char)(extra[i].ostype >> 8),
            (char)extra[i].ostype, extra[i].plane, extra[i].w, extra[i].h, (unsigned long long)mm[0],
            (unsigned long long)mm[1], (unsigned long long)out, mmd_last_error());
   }
   /* the phone's sizes: 828x1702 (the screen) for one format of each layout, 1440x2960 skipped (time) */
   static const uint64_t big[] = {550, 552, 554, 578, 500, 505, 508, 520, 542, 545};
   for (unsigned i = 0; i < sizeof(big) / sizeof(big[0]); i++) {
      const struct g1_case c = {.format = big[i], .w = 828, .h = 1702, .matrix = 1};
      uint64_t mm[2], out;
      bool stored;
      const bool ok = g1_case_run(fr, &c, big[i] == 500, mm, &out, &stored);
      cases++, loads++, stores += stored;
      CHECK(ok && !mm[0] && !mm[1] && !out, "format %llu 828x1702: the GPU arithmetic is the CPU path's (%llu, %llu "
            "bytes differ, %llu reads outside): %s", (unsigned long long)c.format, (unsigned long long)mm[0],
            (unsigned long long)mm[1], (unsigned long long)out, mmd_last_error());
   }
   printf("mali-metal: G1 math: %llu cases (%llu loads, %llu stores) equal to the CPU path bit for bit\n",
          (unsigned long long)cases, (unsigned long long)loads, (unsigned long long)stores);
}

/* The mutations of the arithmetic, each caught where it should be */
static void
test_g1_mutations(struct g1_frame *fr)
{
   static const struct {
      unsigned mutation;
      struct g1_case c;
      bool video;
      unsigned direction; /* 0 load, 1 store */
   } twins[] = {
      {1, {.format = 500, .w = 14, .h = 8}, true, 1},
      {2, {.format = 554, .w = 13, .h = 7}, false, 1},
      {2, {.format = 552, .w = 13, .h = 7}, false, 1},
      {3, {.format = 500, .w = 13, .h = 7}, false, 0},
   };
   for (unsigned i = 0; i < sizeof(twins) / sizeof(twins[0]); i++) {
      uint64_t mm[2], out;
      bool stored;
      mm_conv_mutation = twins[i].mutation;
      const bool ok = g1_case_run(fr, &twins[i].c, twins[i].video, mm, &out, &stored);
      mm_conv_mutation = 0;
      CHECK(ok && mm[twins[i].direction] > 0, "mutation %u (format %llu): the %s comparison catches it (%llu bytes)",
            twins[i].mutation, (unsigned long long)twins[i].c.format, twins[i].direction ? "store" : "load",
            (unsigned long long)mm[twins[i].direction]);
   }
}

/* Every chain of the submits from `from` on clean under pandecode */
static unsigned
g1_decode(struct g1_frame *fr, unsigned from, unsigned *chains)
{
   unsigned bad = 0;
   *chains = 0;
   for (unsigned i = from; i < fr->f->nr_submits && fr->f->nr_submits - i <= MM_FAKE_MAX_SUBMITS; i++) {
      const struct mm_fake_submit *sub = &fr->f->submits[i % MM_FAKE_MAX_SUBMITS];
      const uint64_t jc[2] = {sub->vtc_jc, sub->frag_jc};
      for (unsigned k = 0; k < 2; k++) {
         if (!jc[k])
            continue;
         char *text = NULL;
         (*chains)++;
         if (!mm_test_decode(fr->f, jc[k], &text)) {
            if (bad++ == 0)
               mm_test_dump("G1 chain", text ? text : "");
         }
         free(text);
      }
   }
   return bad;
}

/* An app-close frame: the closing app's 'w30r' layer (BGR10_XR, loaded, drawn, stored), the search bar's 'b3a8'
 * (RGB10A8_2P_XR10, cleared and stored), the app's '420v' snapshot (sampled) and the display (drawn from both). */
struct g1_scene {
   struct g1_surf s[3];
   struct g1_layout l[3];
   NmbTexture *layer, *bar, *snap, *display;
};

static bool
g1_scene_open(struct g1_frame *fr, struct g1_scene *sc, unsigned w, unsigned h)
{
   memset(sc, 0, sizeof(*sc));
   const struct g1_case cl = {.format = 554, .w = w, .h = h}, cb = {.format = 550, .w = w, .h = 64},
                        cs = {.format = 500, .w = w, .h = h, .matrix = 1};
   sc->layer = g1_texture(fr->dev, &cl, &sc->s[0], false, &sc->l[0]);
   sc->bar = g1_texture(fr->dev, &cb, &sc->s[1], false, &sc->l[1]);
   sc->snap = g1_texture(fr->dev, &cs, &sc->s[2], true, &sc->l[2]);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = w, .height = h, .levels = 1, .samples = 1,
                                     .usage = 5};
   sc->display = mmd_texture_new(fr->dev, &td);
   return sc->layer && sc->bar && sc->snap && sc->display;
}

static void
g1_scene_close(struct g1_scene *sc)
{
   mmd_texture_release(sc->layer);
   mmd_texture_release(sc->bar);
   mmd_texture_release(sc->snap);
   mmd_texture_release(sc->display);
   for (unsigned i = 0; i < 3; i++)
      g1_surf_free(&sc->s[i]);
}

/* One frame: (layer: load, draw the snapshot, store) (bar: clear, store) (display: clear, draw the layer) */
static bool
g1_scene_frame_keep(struct g1_frame *fr, struct g1_scene *sc, unsigned *passes, bool *synced, NmbCommandBuffer **keep)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(fr->q);
   bool ok = cb && g1_encode(fr, cb, sc->layer, 1, 1, sc->snap) && g1_encode(fr, cb, sc->bar, 2, 1, NULL) &&
             g1_encode(fr, cb, sc->display, 2, 1, sc->layer) && g1_run(cb);
   if (cb)
      *passes = mm_objects_command_buffer_passes(cb, synced);
   if (keep)
      *keep = cb;
   else
      mmd_command_buffer_release(cb);
   return ok;
}

static bool
g1_scene_frame(struct g1_frame *fr, struct g1_scene *sc, unsigned *passes, bool *synced)
{
   return g1_scene_frame_keep(fr, sc, passes, synced, NULL);
}

static void
test_g1_encode(struct g1_frame *fr)
{
   struct g1_scene sc;
   const bool made = g1_scene_open(fr, &sc, 207, 426);
   CHECK(made, "the scene: %s", mmd_last_error());
   if (!made) {
      g1_scene_close(&sc);
      return;
   }
   uint64_t l0, s0, c0, l1, s1, c1;
   mm_conv_counts(&l0, &s0, &c0);
   const unsigned sub0 = fr->f->nr_submits;
   unsigned passes = 0;
   bool synced = true;
   NmbCommandBuffer *kept = NULL;
   const bool ok = g1_scene_frame_keep(fr, &sc, &passes, &synced, &kept);
   mm_conv_counts(&l1, &s1, &c1);
   /* passes: load layer, layer, bar, load snapshot, display, store layer, store bar = 7 */
   CHECK(ok && passes == 7 && !synced, "one frame: 3 passes and 4 conversion passes in one segment (%u passes, %s): %s",
         passes, synced ? "synced" : "not synced", ok ? "" : mmd_last_error());
   CHECK(l1 - l0 == 2 && s1 - s0 == 2 && c1 == c0, "conversions: 2 load passes (the layer, the snapshot; the display "
         "reads the layer as rendered), 2 stores (the layer, the bar), none on the CPU (%llu, %llu, %llu)",
         (unsigned long long)(l1 - l0), (unsigned long long)(s1 - s0), (unsigned long long)(c1 - c0));
   struct mm_xr_stats st[3];
   void *sh;
   uint64_t g, p;
   NmbTexture *held[3] = {sc.layer, sc.bar, sc.snap};
   unsigned cpu = 0;
   for (unsigned i = 0; i < 3; i++) {
      mm_objects_texture_xr(held[i], &sh, &g, &p, &st[i]);
      cpu += (unsigned)(st[i].loads + st[i].stores);
   }
   CHECK(cpu == 0 && st[0].gpu_loads == 1 && st[0].gpu_stores == 1 && st[1].gpu_loads == 0 &&
            st[1].gpu_stores == 1 && st[2].gpu_loads == 1 && st[2].gpu_stores == 0,
         "per texture: no CPU conversion (%u); layer %llu/%llu, bar %llu/%llu, snapshot %llu/%llu GPU loads/stores",
         cpu, (unsigned long long)st[0].gpu_loads, (unsigned long long)st[0].gpu_stores,
         (unsigned long long)st[1].gpu_loads, (unsigned long long)st[1].gpu_stores,
         (unsigned long long)st[2].gpu_loads, (unsigned long long)st[2].gpu_stores);
   /* the shadows only the GPU touches: the driver's memory, no cache maintenance (P7's cached import is the CPU
    * path's, MM_CPU_SHADOWS=1: its twin below) */
   CHECK(!st[0].shadow_cached && !st[1].shadow_cached && !st[2].shadow_cached,
         "GPU-converted shadows are not cached imports (%d %d %d)", st[0].shadow_cached, st[1].shadow_cached,
         st[2].shadow_cached);
   {
      const int was = mm_cpu_shadows;
      mm_cpu_shadows = 1;
      struct g1_surf s;
      struct g1_layout l;
      const struct g1_case c = {.format = 554, .w = 207, .h = 426};
      NmbTexture *t = g1_texture(fr->dev, &c, &s, false, &l);
      struct mm_xr_stats a = {0};
      CHECK(t && mm_objects_texture_xr(t, &sh, &g, &p, &a) && a.shadow_cached,
            "MM_CPU_SHADOWS=1: the shadow is P7's cached import (%d)", a.shadow_cached);
      mmd_texture_release(t);
      g1_surf_free(&s);
      mm_cpu_shadows = was;
   }
   unsigned chains = 0;
   const unsigned bad = g1_decode(fr, sub0, &chains);
   mmd_command_buffer_release(kept);
   CHECK(chains == 13 && bad == 0, "pandecode: %u chains of the frame (7 fragment, 6 vertex: the bar draws nothing), %u with complaints", chains, bad);
   /* the store pass's targets are the surface's planes (the colour words, the alpha bytes), the shadow its texture */
   struct mm_conv_info ci;
   CHECK(mm_objects_texture_conv(sc.bar, &ci) && ci.a.format == 53 && ci.b.format == 13 &&
            ci.a.gpu == sc.s[1].gpu0 + sc.l[1].off0 && ci.b.gpu == sc.s[1].gpu0 + sc.l[1].off1 &&
            ci.a.pitch == sc.l[1].pitch0 && ci.b.pitch == sc.l[1].pitch1 && ci.shadow.format == 113,
         "'b3a8': R32Uint over plane 0's words, R8Uint over plane 1's bytes, at their pitches");

   /* mutation 4: the uses' flags kept -- the CPU converts as well and the command buffer runs synced */
   mm_conv_mutation = 4;
   const bool ok4 = g1_scene_frame(fr, &sc, &passes, &synced);
   mm_conv_mutation = 0;
   mm_objects_texture_xr(held[0], &sh, &g, &p, &st[0]);
   CHECK(ok4 && synced && st[0].loads > 0, "mutation 4 caught: synced %d, CPU loads %llu", synced,
         (unsigned long long)st[0].loads);
   /* mutation 5: no shadow current -- a load before the display's pass too */
   mm_conv_mutation = 5;
   const bool ok5 = g1_scene_frame(fr, &sc, &passes, &synced);
   mm_conv_mutation = 0;
   CHECK(ok5 && passes == 8, "mutation 5 caught: %u passes", passes);
   g1_scene_close(&sc);
}

/* The app-close frame at the phone's size, five times */
/* A texture written, then its _sRGB twin (the same planes) read, twice, in one command buffer: the written one's
 * store is made before the twin's load each time (8 passes, none synced); without (mutation 6) the twin reads the
 * planes as they were and the store waits for the commit (6 passes) */
static unsigned
g1_sibling_frame(struct g1_frame *fr, NmbTexture *a, NmbTexture *twin, NmbTexture *display, bool *ok)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(fr->q);
   bool synced = true;
   *ok = cb && g1_encode(fr, cb, a, 2, 1, NULL) && g1_encode(fr, cb, display, 2, 1, twin) &&
         g1_encode(fr, cb, a, 1, 1, NULL) && g1_encode(fr, cb, display, 1, 1, twin) && g1_run(cb);
   const unsigned n = cb ? mm_objects_command_buffer_passes(cb, &synced) : 0;
   *ok = *ok && !synced;
   mmd_command_buffer_release(cb);
   return n;
}

static void
test_g1_siblings(struct g1_frame *fr)
{
   struct g1_surf s;
   struct g1_layout l;
   const struct g1_case c = {.format = 554, .w = 207, .h = 426};
   NmbTexture *a = g1_texture(fr->dev, &c, &s, false, &l);
   struct NmbTextureDescriptor td = {.type = 2, .format = 555, .width = c.w, .height = c.h, .levels = 1,
                                     .samples = 1, .usage = 5};
   NmbTexture *twin = a ? mmd_texture_new_on_buffer(s.buf, &td, l.off0, l.pitch0, true) : NULL;
   td.format = 80;
   NmbTexture *display = mmd_texture_new(fr->dev, &td);
   CHECK(a && twin && display, "the twins: %s", mmd_last_error());
   if (a && twin && display) {
      uint64_t l0, s0, c0, l1, s1, c1;
      bool ok;
      mm_conv_counts(&l0, &s0, &c0);
      const unsigned n = g1_sibling_frame(fr, a, twin, display, &ok);
      mm_conv_counts(&l1, &s1, &c1);
      CHECK(ok && n == 8 && l1 - l0 == 2 && s1 - s0 == 2 && c1 == c0,
            "a write then its _sRGB twin read, twice: the store before each twin load (%u passes, %llu loads, %llu "
            "stores, %llu on the CPU): %s", n, (unsigned long long)(l1 - l0), (unsigned long long)(s1 - s0),
            (unsigned long long)(c1 - c0), ok ? "" : mmd_last_error());
      mm_conv_mutation = 6;
      const unsigned m = g1_sibling_frame(fr, a, twin, display, &ok);
      mm_conv_mutation = 0;
      CHECK(m == 6, "mutation 6 (the twins' planes not seen as shared) caught: %u passes", m);
   }
   mmd_texture_release(display);
   mmd_texture_release(twin);
   mmd_texture_release(a);
   g1_surf_free(&s);
}

static void
test_g1_replay(struct g1_frame *fr)
{
   struct g1_scene sc;
   const bool made = g1_scene_open(fr, &sc, 828, 1702);
   CHECK(made, "the 828x1702 scene: %s", mmd_last_error());
   unsigned synced_n = 0, passes_n = 0, ok_n = 0;
   uint64_t l0, s0, c0, l1, s1, c1;
   mm_conv_counts(&l0, &s0, &c0);
   for (unsigned i = 0; made && i < 5; i++) {
      unsigned passes = 0;
      bool synced = false;
      ok_n += g1_scene_frame(fr, &sc, &passes, &synced);
      synced_n += synced;
      passes_n += passes;
   }
   mm_conv_counts(&l1, &s1, &c1);
   struct mm_xr_stats st;
   void *sh;
   uint64_t g, p;
   unsigned cpu = 0;
   NmbTexture *held[3] = {sc.layer, sc.bar, sc.snap};
   for (unsigned i = 0; made && i < 3; i++) {
      mm_objects_texture_xr(held[i], &sh, &g, &p, &st);
      cpu += (unsigned)(st.loads + st.stores);
   }
   CHECK(ok_n == 5 && synced_n == 0 && cpu == 0 && c1 == c0 && passes_n == 35,
         "app-close replay, 828x1702, 5 frames: %u ran, %u synced (extra waits), %u CPU conversions, %llu left on the "
         "CPU, %u passes (%llu load and %llu store passes)", ok_n, synced_n, cpu, (unsigned long long)(c1 - c0),
         passes_n, (unsigned long long)(l1 - l0), (unsigned long long)(s1 - s0));
   printf("mali-metal: G1 replay: 5 app-close frames at 828x1702: %u passes, %u synced, %u CPU conversions\n", passes_n,
          synced_n, cpu);
   g1_scene_close(&sc);
}

void
mm_test_g1_conv(void)
{
   struct g1_frame fr;
   const int was = mm_cpu_shadows;
   g1_lut = malloc((size_t)MM_CONV_LUT_W * MM_CONV_LUT_H * sizeof(uint16_t));
   if (!g1_open(&fr) || !g1_lut) {
      CHECK(false, "the G1 frame: %s", mmd_last_error());
      g1_close(&fr);
      free(g1_lut);
      return;
   }
   mm_conv_lut_fill(g1_lut);
   mm_cpu_shadows = 1; /* the CPU path's results, the reference */
   test_g1_math(&fr);
   test_g1_mutations(&fr);
   mm_cpu_shadows = 0;
   test_g1_encode(&fr);
   test_g1_siblings(&fr);
   test_g1_replay(&fr);
   mm_cpu_shadows = was;
   g1_close(&fr);
   free(g1_lut);
   g1_lut = NULL;
}
