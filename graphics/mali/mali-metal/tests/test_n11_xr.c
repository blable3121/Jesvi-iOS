/* SPDX-License-Identifier: MIT */
/*
 * N11: textures over extended-range IOSurfaces. backboardd's wide-colour layers are IOSurfaces of pixel format 'w30r'
 * (32 bits a pixel, 10-bit extended-range blue, green, red), drawn and sampled as MTLPixelFormatBGR10_XR (554); every
 * one was refused ("texture over iosurface ... fmt 554 ... refused"). Such a texture is held in an RGBA16Float shadow
 * now: the surface's codes are converted into it before a pass that reads it, and back after a pass that writes it
 * (src/objects.c, mo_texture_new_xr). The surfaces here are page-aligned memory imported as no-copy buffers, as the
 * frontend imports an IOSurface's pages.
 */
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "mm_test.h"
#include "mmd_abi.h"
#include "mm_tri_air.h"

/* the test's own half decoder (not the driver's) */
static float
n11_half(uint16_t h)
{
   const int exp = (h >> 10) & 31, mant = h & 1023;
   const float v = exp ? ldexpf((float)(mant | 1024), exp - 25) : ldexpf((float)mant, -24);
   return (h & 0x8000) ? -v : v;
}

/* a half within half a unit of its last place of v (|v| in the half's normal range or 0) */
static bool
n11_half_is(uint16_t h, float v)
{
   if (v == 0.0f)
      return (h & 0x7fff) == 0;
   int e;
   frexpf(fabsf(v), &e);
   return fabsf(n11_half(h) - v) <= ldexpf(1.0f, e - 12) * 1.0001f;
}

static uint32_t
n11_w30r(unsigned r, unsigned g, unsigned b)
{
   return (uint32_t)b | (uint32_t)g << 10 | (uint32_t)r << 20;
}

/* the codes of pixel i of the test surface: every corner of the range, below 0 and above 1 among them */
static void
n11_codes(unsigned i, unsigned salt, unsigned c[3])
{
   static const unsigned some[] = {0, 1, 100, 383, 384, 385, 639, 893, 894, 895, 1000, 1022, 1023};
   const unsigned n = sizeof(some) / sizeof(some[0]);
   c[0] = some[(i + salt) % n];
   c[1] = some[(i * 3 + 1 + salt) % n];
   c[2] = some[(i * 7 + 2 + salt) % n];
}

struct n11_frame {
   NmbDevice *dev;
   struct mm_fake_gpu *f;
   NmbQueue *q;
   NmbLibrary *vl, *fl;
   NmbFunction *vs, *fs;
   NmbBuffer *vbo;
   NmbSampler *smp;
};

static bool
n11_open(struct n11_frame *fr)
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
   return fr->vs && fr->fs && fr->vbo && fr->smp;
}

static void
n11_close(struct n11_frame *fr)
{
   mmd_sampler_release(fr->smp);
   mmd_buffer_release(fr->vbo);
   mmd_function_release(fr->vs);
   mmd_function_release(fr->fs);
   mmd_library_release(fr->vl);
   mmd_library_release(fr->fl);
   mmd_queue_release(fr->q);
   mmd_device_release(fr->dev);
}

static NmbRenderPipeline *
n11_pipeline(struct n11_frame *fr, uint64_t format)
{
   struct NmbRenderPipelineDescriptor *rpd = calloc(1, sizeof(*rpd));
   rpd->vertex = fr->vs;
   rpd->fragment = fr->fs;
   rpd->colors[0] = (struct NmbColorAttachment){.format = format, .write_mask = 0xf};
   rpd->vertex_inputs = 1;
   rpd->attributes[0] = (struct NmbVertexAttribute){29, 0, 30};
   rpd->attributes[1] = (struct NmbVertexAttribute){29, 8, 30};
   rpd->layouts[30] = (struct NmbVertexLayout){16, 1, 1};
   NmbRenderPipeline *rp = mmd_render_pipeline_new(fr->dev, rpd);
   free(rpd);
   return rp;
}

/* One pass into TARGET (load, store) drawing a quad that samples SAMPLED (or no draw, no texture); committed and waited
 * for. The chains' first submission index in *sub; the command buffer (its passes' descriptors) in *keep, when asked,
 * for the caller to decode and release. */
static bool
n11_pass_keep(struct n11_frame *fr, NmbRenderPipeline *rp, NmbTexture *target, uint64_t load, uint64_t store,
              NmbTexture *sampled, unsigned *sub, NmbCommandBuffer **keep)
{
   struct NmbTextureDescriptor td;
   mmd_texture_describe(target, &td);
   struct NmbRenderPassDescriptor *pass = calloc(1, sizeof(*pass));
   pass->colors[0] = (struct NmbPassAttachment){.texture = target, .load = load, .store = store};
   pass->width = td.width;
   pass->height = td.height;
   NmbCommandBuffer *cb = mmd_command_buffer_new(fr->q);
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pass) : NULL;
   *sub = fr->f->nr_submits;
   bool ok = e != NULL;
   if (ok && sampled)
      ok = mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, fr->vbo, 0, 30) &&
           mmd_encoder_set_texture(e, 2, sampled, 0) && mmd_encoder_set_sampler(e, 2, fr->smp, 0) &&
           mmd_render_draw(e, 4, 0, 4, 1, 0);
   if (ok)
      ok = mmd_encoder_end(e);
   else if (e)
      mmd_encoder_discard(e);
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 &&
        mmd_command_buffer_status(cb) == 4;
   if (keep)
      *keep = cb;
   else
      mmd_command_buffer_release(cb);
   free(pass);
   return ok;
}

static bool
n11_pass(struct n11_frame *fr, NmbRenderPipeline *rp, NmbTexture *target, uint64_t load, uint64_t store,
         NmbTexture *sampled, unsigned *sub)
{
   return n11_pass_keep(fr, rp, target, load, store, sampled, sub, NULL);
}

static bool
n11_text_has_address(const char *text, uint64_t gpu)
{
   char a[32];
   snprintf(a, sizeof(a), "0x%llx", (unsigned long long)gpu);
   return text && strstr(text, a);
}

enum { W = 13, H = 5, PITCH = 64 }; /* 13 * 4 = 52 bytes a row, 12 of padding */

/* A BGR10_XR surface, sampled: its texture builds, the draw's texture descriptor is the shadow's (RGBA16Float), and the
 * shadow holds (code - 384) / 510 of each channel; a change of the surface reaches the shadow before the next pass, an
 * unchanged surface is not converted again. */
static void
test_xr_sample(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, 16384) == 0, "surface memory");
   memset(mem, 0xa5, 16384);
   const uint64_t base = 4096; /* the plane's place in the imported pages */
   for (unsigned y = 0; y < H; y++)
      for (unsigned x = 0; x < W; x++) {
         unsigned c[3];
         n11_codes(y * W + x, 0, c);
         const uint32_t w = n11_w30r(c[0], c[1], c[2]);
         memcpy(mem + base + y * PITCH + x * 4, &w, 4);
      }
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, 16384, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = 554, .width = W, .height = H, .levels = 1, .samples = 1,
                                     .usage = 1};
   const struct NmbSurfacePlane sp = {.offset = base, .bytes_per_row = PITCH, .pixel_format = 0x77333072 /* w30r */};
   NmbTexture *xr = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
   CHECK(xr, "a BGR10_XR texture over a 'w30r' IOSurface builds: %s", mmd_last_error());
   void *shadow = NULL;
   uint64_t sgpu = 0, spitch = 0;
   struct mm_xr_stats st0 = {0}, st = {0};
   CHECK(xr && mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st0) && shadow && spitch >= W * 8 &&
            st0.loads == 0,
         "it is held in a shadow of RGBA16Float (pitch %llu), nothing converted before a pass",
         (unsigned long long)spitch);
   struct NmbTextureDescriptor got = {0};
   if (xr)
      mmd_texture_describe(xr, &got);
   CHECK(got.format == 554, "it keeps its Metal format (%llu)", (unsigned long long)got.format);
   /* narrower rows than 13 pixels of 4 bytes: refused */
   const struct NmbSurfacePlane narrow = {.offset = base, .bytes_per_row = 48};
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &narrow), "rows narrower than the texture refused");

   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(fr.dev, &ttd);
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   unsigned sub = 0;
   NmbCommandBuffer *kept = NULL;
   CHECK(xr && target && rp && n11_pass_keep(&fr, rp, target, 2, 1, xr, &sub, &kept), "a pass sampling it: %s",
         mmd_last_error());
   if (xr)
      mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st);
   CHECK(st.loads == 1 && st.rows_converted == H, "converted before the pass: %llu loads, %llu rows",
         (unsigned long long)st.loads, (unsigned long long)st.rows_converted);

   /* the shadow's bytes: R, G, B as (code - 384) / 510, A 1.0 */
   unsigned good = 0, bias_twin = 0, exact = 0;
   for (unsigned y = 0; shadow && y < H; y++)
      for (unsigned x = 0; x < W; x++) {
         unsigned c[3];
         n11_codes(y * W + x, 0, c);
         const uint16_t *px = (const uint16_t *)((const uint8_t *)shadow + y * spitch) + x * 4;
         bool ok = px[3] == 0x3c00, twin = true;
         for (unsigned k = 0; k < 3; k++) {
            ok &= n11_half_is(px[k], ((float)c[k] - 384.0f) / 510.0f);
            /* twin: the bias of a 10-bit UNORM-like reading, 383 / 512 -- the shadow is not that */
            twin &= n11_half_is(px[k], ((float)c[k] - 383.0f) / 512.0f);
         }
         good += ok;
         bias_twin += twin;
      }
   /* a few by their bits: 384 -> 0, 894 -> 1.0, 0 -> -0.75294 (0xba06), 1023 -> 1.25294 (0x3d03) */
   const uint16_t *row0 = shadow ? (const uint16_t *)shadow : NULL;
   for (unsigned x = 0; row0 && x < W; x++) {
      unsigned c[3];
      n11_codes(x, 0, c);
      for (unsigned k = 0; k < 3; k++) {
         const uint16_t want = c[k] == 384 ? 0x0000 : c[k] == 894 ? 0x3c00 : c[k] == 0 ? 0xba06 : c[k] == 1023 ? 0x3d03 : 1;
         exact += want != 1 && row0[x * 4 + k] == want;
         exact += want != 1 && row0[x * 4 + k] != want ? 1000 : 0;
      }
   }
   CHECK(good == W * H, "the shadow holds (code - 384) / 510, alpha 1: %u of %u pixels", good, W * H);
   CHECK(exact > 0 && exact < 1000, "384, 894, 0 and 1023 as 0x0000, 0x3c00, 0xba06 and 0x3d03 (%u)", exact);
   CHECK(bias_twin == 0, "twin: no pixel reads as a 383 / 512 bias (%u)", bias_twin);

   /* the draw's texture descriptor is the shadow's: its address and RGBA16F; the surface's address in none */
   char *text = NULL;
   const bool dec = sub < fr.f->nr_submits && mm_test_decode(fr.f, fr.f->submits[sub % MM_FAKE_MAX_SUBMITS].vtc_jc, &text);
   CHECK(dec, "pandecode accepts the sampling pass:\n%s", text ? text : "");
   CHECK(n11_text_has_address(text, sgpu) && text && strstr(text, "RGBA16F"),
         "its texture descriptor is the shadow's, at 0x%llx, of RGBA16F", (unsigned long long)sgpu);
   CHECK(sbuf && !n11_text_has_address(text, mmd_buffer_gpu_address(sbuf) + base),
         "twin: no descriptor names the packed surface itself");
   if (getenv("MM_TEST_DUMP"))
      mm_test_dump("N11 sampling pass", text);
   free(text);
   mmd_command_buffer_release(kept);

   /* unchanged: the next pass compares and converts nothing */
   CHECK(xr && n11_pass(&fr, rp, target, 2, 1, xr, &sub), "a second pass: %s", mmd_last_error());
   if (xr)
      mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st);
   CHECK(st.loads == 2 && st.rows_converted == H, "an unchanged surface is not converted again (%llu rows)",
         (unsigned long long)st.rows_converted);

   /* another process writes row 3: before the next pass it reaches the shadow, and only it is converted */
   const uint32_t neww = n11_w30r(1023, 0, 639);
   memcpy(mem + base + 3 * PITCH + 5 * 4, &neww, 4);
   const uint16_t *p35 = shadow ? (const uint16_t *)((const uint8_t *)shadow + 3 * spitch) + 5 * 4 : NULL;
   const bool stale = p35 && !(p35[0] == 0x3d03 && p35[1] == 0xba06 && n11_half_is(p35[2], 0.5f));
   CHECK(stale, "twin: before a pass, the shadow is the old surface (the change is not converted yet)");
   CHECK(xr && n11_pass(&fr, rp, target, 2, 1, xr, &sub), "a third pass: %s", mmd_last_error());
   if (xr)
      mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st);
   CHECK(p35 && p35[0] == 0x3d03 && p35[1] == 0xba06 && n11_half_is(p35[2], 0.5f) && st.rows_converted == H + 1,
         "the changed pixel reaches the shadow before the pass (%04x %04x %04x), one row converted (%llu)",
         p35 ? p35[0] : 0, p35 ? p35[1] : 0, p35 ? p35[2] : 0, (unsigned long long)st.rows_converted);

   /* a view of it (the frontend's newTextureViewWithPixelFormat:) reads through the same shadow */
   NmbTexture *view = xr ? mmd_texture_new_view(xr, 554, 0, NULL, NULL, true) : NULL;
   const uint32_t neww2 = n11_w30r(384, 894, 384);
   memcpy(mem + base + 0 * PITCH + 0 * 4, &neww2, 4);
   CHECK(view && n11_pass(&fr, rp, target, 2, 1, view, &sub) && row0 && row0[0] == 0 && row0[1] == 0x3c00,
         "a view of it: the root's shadow is filled before the pass: %s", mmd_last_error());
   mmd_texture_release(view);

   /* what the CPU and blits cannot do to it, by name */
   uint8_t px[8];
   const uint64_t one[6] = {0, 0, 0, 1, 1, 1};
   CHECK(xr && !mmd_texture_get_bytes(xr, px, 8, 0, 8, one, 0, 0) && strstr(mmd_last_error(), "not supported"),
         "getBytes refused by name: %s", mmd_last_error());
   NmbCommandBuffer *cb = mmd_command_buffer_new(fr.q);
   NmbEncoder *be = cb ? mmd_blit_encoder_new(cb) : NULL;
   const uint64_t o[3] = {0, 0, 0}, sz[3] = {1, 1, 1};
   CHECK(be && xr && !mmd_blit_copy_texture(be, xr, 0, 0, o, sz, target, 0, 0, o) &&
            strstr(mmd_last_error(), "extended-range"),
         "a blit from it refused by name: %s", mmd_last_error());
   if (be)
      mmd_encoder_end(be);
   mmd_command_buffer_release(cb);
   /* the two-plane XR10 family over a surface: refused by name */
   struct NmbTextureDescriptor tp = td;
   tp.format = 550;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &tp, &sp) && strstr(mmd_last_error(), "two-plane extended-range"),
         "RGB10A8_2P_XR10 over a surface refused by name: %s", mmd_last_error());

   mmd_render_pipeline_release(rp);
   mmd_texture_release(target);
   mmd_texture_release(xr);
   mmd_buffer_release(sbuf);
   free(mem);
   n11_close(&fr);
}

/* A BGR10_XR surface rendered into: after the pass, the shadow's values are the surface's codes -- rounded, clamped
 * to 0..1023, bits 30-31 zero, the row padding untouched; a pass that does not store leaves the surface alone. */
static void
test_xr_store(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, 16384) == 0, "surface memory");
   memset(mem, 0xa5, 16384);
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, 16384, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = 554, .width = W, .height = H, .levels = 1, .samples = 1,
                                     .usage = 5};
   const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = PITCH, .pixel_format = 0x77333072};
   NmbTexture *xr = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
   NmbRenderPipeline *rp = n11_pipeline(&fr, 554); /* a pipeline for the XR format renders RGBA16Float */
   CHECK(xr && rp, "an XR surface texture and a pipeline for BGR10_XR: %s", mmd_last_error());
   void *shadow = NULL;
   uint64_t sgpu = 0, spitch = 0;
   struct mm_xr_stats st = {0};
   if (xr)
      mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st);
   /* what the GPU would write (the fake GPU runs nothing): values in and past [0, 1] */
   static const float vals[] = {0.0f, 1.0f, 0.5f, -0.5f, 1.2f, 2.0f, -1.0f, 0.25f, 1.25294f, -0.752941f, 0.001f};
   const unsigned nv = sizeof(vals) / sizeof(vals[0]);
   for (unsigned y = 0; shadow && y < H; y++)
      for (unsigned x = 0; x < W; x++) {
         uint16_t *px = (uint16_t *)((uint8_t *)shadow + y * spitch) + x * 4;
         for (unsigned k = 0; k < 4; k++) {
            /* the test's own float -> half for these values: exact or nearly (the check below allows rounding) */
            const float v = vals[(y * W + x + k * 3) % nv];
            const float a = fabsf(v);
            int e;
            const float m = frexpf(a, &e);
            uint16_t h = a == 0.0f ? 0 : (uint16_t)(((e + 14) << 10) | (unsigned)lrintf((m * 2 - 1) * 1024));
            px[k] = v < 0 ? (uint16_t)(h | 0x8000) : h;
         }
      }
   /* the pass: decoded, its render target is the shadow */
   unsigned sub = 0;
   NmbCommandBuffer *kept = NULL;
   CHECK(xr && n11_pass_keep(&fr, rp, xr, 0 /* don't care */, 1, NULL, &sub, &kept), "a pass storing it: %s",
         mmd_last_error());
   char *text = NULL;
   const bool dec = sub < fr.f->nr_submits && mm_test_decode(fr.f, fr.f->submits[sub % MM_FAKE_MAX_SUBMITS].frag_jc, &text);
   CHECK(dec && n11_text_has_address(text, sgpu), "the fragment chain renders into the shadow at 0x%llx:\n%s",
         (unsigned long long)sgpu, text ? text : "");
   CHECK(sbuf && !n11_text_has_address(text, mmd_buffer_gpu_address(sbuf)), "twin: not into the packed surface");
   free(text);
   mmd_command_buffer_release(kept);
   if (xr)
      mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st);
   CHECK(st.stores == 1 && st.loads == 0, "stored once after the pass, nothing loaded (don't care): %llu, %llu",
         (unsigned long long)st.stores, (unsigned long long)st.loads);
   unsigned good = 0, bias_twin = 0, pad = 0;
   for (unsigned y = 0; shadow && y < H; y++) {
      for (unsigned x = 0; x < W; x++) {
         const uint16_t *px = (const uint16_t *)((const uint8_t *)shadow + y * spitch) + x * 4;
         uint32_t w;
         memcpy(&w, mem + y * PITCH + x * 4, 4);
         const unsigned got[3] = {(w >> 20) & 1023, (w >> 10) & 1023, w & 1023};
         bool ok = (w >> 30) == 0, twin = true;
         for (unsigned k = 0; k < 3; k++) {
            const float v = n11_half(px[k]) * 510.0f + 384.0f;
            const unsigned want = v <= 0 ? 0 : v >= 1023 ? 1023 : (unsigned)lrintf(v);
            ok &= got[k] == want;
            const float t = n11_half(px[k]) * 512.0f + 383.0f; /* twin: a wrong bias */
            twin &= got[k] == (t <= 0 ? 0u : t >= 1023 ? 1023u : (unsigned)lrintf(t));
         }
         good += ok;
         bias_twin += twin;
      }
      for (unsigned b = W * 4; b < PITCH; b++)
         pad += mem[y * PITCH + b] == 0xa5;
   }
   CHECK(good == W * H, "the surface holds round(v * 510 + 384) clamped to 0..1023, bits 30-31 zero: %u of %u", good,
         W * H);
   CHECK(bias_twin < W * H / 4, "twin: not round(v * 512 + 383) (%u of %u match it)", bias_twin, W * H);
   CHECK(pad == (PITCH - W * 4) * H, "the rows' padding is untouched (%u)", pad);
   /* by value: pixel 0 is R 0.0, G 0.25 (x + k * 3: vals[3] -0.5? see below) -- spot-check the ends of the range */
   uint32_t w0;
   memcpy(&w0, mem, 4);
   /* pixel 0: R vals[0] = 0 -> 384, G vals[3] = -0.5 -> 129, B vals[6] = -1 -> 0 (clamped) */
   CHECK(((w0 >> 20) & 1023) == 384 && ((w0 >> 10) & 1023) == 129 && (w0 & 1023) == 0,
         "pixel 0: 0.0, -0.5, -1.0 as 384, 129, 0: %u %u %u", (w0 >> 20) & 1023, (w0 >> 10) & 1023, w0 & 1023);
   uint32_t w2;
   memcpy(&w2, mem + 2 * 4, 4);
   /* pixel 2: R vals[2] 0.5 -> 639, G vals[5] 2.0 -> 1023 (clamped), B vals[8] 1.25294 -> 1023 */
   CHECK(((w2 >> 20) & 1023) == 639 && ((w2 >> 10) & 1023) == 1023 && (w2 & 1023) == 1023,
         "pixel 2: 0.5, 2.0, 1.25294 as 639, 1023, 1023: %u %u %u", (w2 >> 20) & 1023, (w2 >> 10) & 1023, w2 & 1023);

   /* twin: a pass that does not store (MTLStoreActionDontCare) writes nothing back */
   uint8_t before[PITCH * H];
   memcpy(before, mem, sizeof(before));
   if (shadow)
      memset(shadow, 0, spitch * H);
   CHECK(xr && n11_pass(&fr, rp, xr, 0, 0, NULL, &sub) && !memcmp(before, mem, sizeof(before)),
         "twin: a pass of store action don't-care leaves the surface alone");
   /* ... and what it left in the shadow is not the surface: the next pass that loads converts the surface again */
   /* load and store: the surface's codes round-trip through the shadow unchanged */
   CHECK(xr && n11_pass(&fr, rp, xr, 1, 1, NULL, &sub) && !memcmp(before, mem, sizeof(before)),
         "loaded and stored: every code round-trips through RGBA16Float");
   if (xr)
      mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st);
   CHECK(st.loads == 1 && st.rows_converted == H, "after the don't-care pass every row was converted again (%llu loads, "
         "%llu rows)", (unsigned long long)st.loads, (unsigned long long)st.rows_converted);

   mmd_render_pipeline_release(rp);
   mmd_texture_release(xr);
   mmd_buffer_release(sbuf);
   free(mem);
   n11_close(&fr);
}

/* Every code of every channel through a load and a store: BGRA10_XR (codes in bits 6-15 of 16-bit chunks, alpha
 * clamped to [0, 1]) and the sRGB variant of BGR10_XR. */
static void
test_xr_round_trip(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   NmbRenderPipeline *rp = n11_pipeline(&fr, 552);
   static const uint64_t fmts[2] = {552, 555};
   for (unsigned f = 0; f < 2; f++) {
      const unsigned bpp = fmts[f] == 552 ? 8 : 4, w = 1024;
      uint8_t *mem = NULL;
      CHECK(posix_memalign((void **)&mem, 16384, 16384) == 0, "surface memory");
      for (unsigned x = 0; x < w; x++) {
         if (bpp == 8) {
            const uint16_t ch[4] = {(uint16_t)(x << 6), (uint16_t)(((x * 5) & 1023) << 6),
                                    (uint16_t)(((x * 7 + 3) & 1023) << 6), (uint16_t)(((x * 3) & 1023) << 6)};
            memcpy(mem + x * 8, ch, 8);
         } else {
            const uint32_t v = n11_w30r((x * 7 + 3) & 1023, (x * 5) & 1023, x);
            memcpy(mem + x * 4, &v, 4);
         }
      }
      uint8_t *before = malloc(w * bpp);
      memcpy(before, mem, w * bpp);
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, 16384, 0);
      struct NmbTextureDescriptor td = {.type = 2, .format = fmts[f], .width = w, .height = 1, .levels = 1, .samples = 1};
      const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = w * bpp};
      NmbTexture *xr = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      unsigned sub = 0;
      CHECK(xr && rp && n11_pass(&fr, rp, xr, 1, 1, NULL, &sub), "format %llu loaded and stored: %s",
            (unsigned long long)fmts[f], mmd_last_error());
      void *shadow = NULL;
      uint64_t sgpu = 0, spitch = 0;
      struct mm_xr_stats st = {0};
      if (xr)
         mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &st);
      unsigned colour = 0, alpha = 0, srgb = 0;
      for (unsigned x = 0; x < w; x++) {
         if (bpp == 8) {
            uint16_t a[4], b[4];
            memcpy(a, before + x * 8, 8);
            memcpy(b, mem + x * 8, 8);
            colour += a[0] == b[0] && a[1] == b[1] && a[2] == b[2];
            const unsigned ac = a[3] >> 6, want = ac < 384 ? 384 : ac > 894 ? 894 : ac;
            alpha += (b[3] >> 6) == want && (b[3] & 63) == 0;
         } else {
            colour += !memcmp(before + x * 4, mem + x * 4, 4);
         }
      }
      if (fmts[f] == 555 && shadow) {
         /* blue is code x: 894 is 1.0, 639 (sRGB 0.5) is linear 0.21404, 384 is 0 */
         const uint16_t *px = shadow;
         srgb = px[894 * 4 + 2] == 0x3c00 && n11_half_is(px[639 * 4 + 2], 0.21404114f) && px[384 * 4 + 2] == 0 &&
                n11_half_is(px[129 * 4 + 2], -0.21404114f);
         /* twin: not the linear reading */
         srgb &= !n11_half_is(px[639 * 4 + 2], 0.5f);
      }
      CHECK(colour == w, "format %llu: all %u codes of each colour channel round-trip (%u)",
            (unsigned long long)fmts[f], w, colour);
      if (bpp == 8)
         CHECK(alpha == w, "BGRA10_XR: alpha clamped to [384, 894] both ways, padding bits zero (%u of %u)", alpha, w);
      if (fmts[f] == 555)
         CHECK(srgb, "BGR10_XR_sRGB: the shadow is linear (sRGB 0.5 -> 0.21404, -0.5 -> -0.21404), not the codes'"
                     " own reading");
      mmd_texture_release(xr);
      mmd_buffer_release(sbuf);
      free(before);
      free(mem);
   }
   mmd_render_pipeline_release(rp);
   n11_close(&fr);
}

/* The conversion's cost (printed, not checked): the phone's surface (207x426) and a full screen (1440x2960). */
static void
test_xr_cost(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      n11_close(&fr);
      return;
   }
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(fr.dev, &ttd);
   static const unsigned sizes[2][2] = {{207, 426}, {1440, 2960}};
   for (unsigned s = 0; s < 2; s++) {
      const unsigned w = sizes[s][0], h = sizes[s][1];
      const uint64_t pitch = (w * 4 + 63) & ~63u, size = (pitch * h + 16383) & ~16383ull;
      uint8_t *mem = NULL;
      if (posix_memalign((void **)&mem, 16384, size))
         continue;
      for (uint64_t i = 0; i < size / 4; i++)
         ((uint32_t *)mem)[i] = (uint32_t)(i * 2654435761u) & 0x3fffffff;
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, size, 0);
      struct NmbTextureDescriptor td = {.type = 2, .format = 554, .width = w, .height = h, .levels = 1, .samples = 1};
      const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = pitch};
      NmbTexture *xr = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      struct mm_xr_stats a = {0}, b = {0}, c = {0};
      void *shadow;
      uint64_t sgpu, spitch;
      unsigned sub;
      /* sampled twice (converted, then compared), then rendered into and stored */
      bool ok = xr && target && n11_pass(&fr, rp, target, 2, 1, xr, &sub) &&
                mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &a);
      ok = ok && n11_pass(&fr, rp, target, 2, 1, xr, &sub) && mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &b);
      ok = ok && n11_pass(&fr, rp, xr, 0, 1, NULL, &sub) && mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &c);
      CHECK(ok && b.rows_converted == h, "%ux%u: converted once, compared the second time (%llu rows)", w, h,
            (unsigned long long)b.rows_converted);
      printf("mali-metal: N11 XR %ux%u on this host: load %llu us, unchanged load %llu us, store %llu us\n", w, h,
             (unsigned long long)a.load_us, (unsigned long long)(b.load_us - a.load_us),
             (unsigned long long)c.store_us);
      mmd_texture_release(xr);
      mmd_buffer_release(sbuf);
      free(mem);
   }
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   n11_close(&fr);
}


/* ---- P7: the shadow in cached memory ---------------------------------------------------------------------------
 *
 * A store reads its texture's whole shadow (RGBA16Float). Before P7 that was the driver's write-combined memory, read
 * back at about 25 MB/s on the phone: an 828x1702 surface's 11 MiB, near half a second a store, on the completion
 * thread. The shadow is now cached memory imported as a no-copy buffer, and so must be kept coherent by hand: a load
 * cleans the rows it converted, and after a pass that writes the texture, the shadow's rows are invalidated before
 * the store reads them. The fake GPU's sync is wrapped to see both. */
static struct {
   const struct mm_gpu_ops *real;
   void *real_impl;
   unsigned submits;
   unsigned n;
   struct {
      struct mm_range r;
      unsigned after_submits; /* submissions made when the range was synced */
   } log[256];
} p7w;

static bool
p7_bo_new(void *impl, uint64_t size, bool exec, const char *name, struct mm_bo *out)
{
   (void)impl;
   return p7w.real->bo_new(p7w.real_impl, size, exec, name, out);
}

static bool
p7_bo_import(void *impl, void *cpu, uint64_t size, const char *name, struct mm_bo *out)
{
   (void)impl;
   return p7w.real->bo_import(p7w.real_impl, cpu, size, name, out);
}

static void
p7_bo_free(void *impl, struct mm_bo *bo)
{
   (void)impl;
   p7w.real->bo_free(p7w.real_impl, bo);
}

static bool
p7_submit(void *impl, uint64_t vtc, uint64_t frag, uint64_t *seqno)
{
   (void)impl;
   __atomic_fetch_add(&p7w.submits, 1, __ATOMIC_SEQ_CST);
   return p7w.real->submit(p7w.real_impl, vtc, frag, seqno);
}

static int
p7_wait(void *impl, uint64_t seqno, uint64_t timeout_ns)
{
   (void)impl;
   return p7w.real->wait(p7w.real_impl, seqno, timeout_ns);
}

static void
p7_sync(void *impl, const struct mm_range *ranges, unsigned n)
{
   (void)impl;
   for (unsigned i = 0; ranges && i < n && p7w.n < 256; i++) {
      p7w.log[p7w.n].r = ranges[i];
      p7w.log[p7w.n++].after_submits = __atomic_load_n(&p7w.submits, __ATOMIC_SEQ_CST);
   }
   if (!ranges && p7w.n < 256) {
      p7w.log[p7w.n].r = (struct mm_range){.gpu = 0, .size = UINT64_MAX};
      p7w.log[p7w.n++].after_submits = __atomic_load_n(&p7w.submits, __ATOMIC_SEQ_CST);
   }
   if (p7w.real->sync)
      p7w.real->sync(p7w.real_impl, ranges, n);
}

static const struct mm_gpu_ops p7_ops = {
   .bo_new = p7_bo_new,
   .bo_import = p7_bo_import,
   .bo_free = p7_bo_free,
   .submit = p7_submit,
   .wait = p7_wait,
   .sync = p7_sync,
};

/* whether [gpu, gpu + size) is covered by one range synced with the submission count `when` (0: before the first
 * submission of the pass, 1: after it) relative to `base` submissions */
static bool
p7_synced(uint64_t gpu, uint64_t size, unsigned base, bool after)
{
   for (unsigned i = 0; i < p7w.n; i++) {
      const bool is_after = p7w.log[i].after_submits > base;
      if (is_after == after && p7w.log[i].r.gpu <= gpu && gpu + size - p7w.log[i].r.gpu <= p7w.log[i].r.size)
         return true;
   }
   return false;
}

struct p7_run {
   bool built, cached, load_clean, store_inval;
   uint64_t cleaned, store_us, shadow_bytes;
};

static void
p7_shadow_run(struct n11_frame *fr, unsigned w, unsigned h, struct p7_run *out)
{
   memset(out, 0, sizeof(*out));
   NmbRenderPipeline *rp = n11_pipeline(fr, 80), *rpx = n11_pipeline(fr, 554);
   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(fr->dev, &ttd);
   const uint64_t pitch = (w * 4 + 63) & ~63u, size = (pitch * h + 16383) & ~16383ull;
   uint8_t *mem = NULL;
   if (posix_memalign((void **)&mem, 16384, size)) {
      mmd_texture_release(target);
      mmd_render_pipeline_release(rp);
      mmd_render_pipeline_release(rpx);
      return;
   }
   for (uint64_t i = 0; i < size / 4; i++)
      ((uint32_t *)mem)[i] = (uint32_t)(i * 2654435761u) & 0x3fffffff;
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr->dev, mem, size, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = 554, .width = w, .height = h, .levels = 1, .samples = 1};
   const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = pitch};
   NmbTexture *xr = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
   void *shadow = NULL;
   uint64_t sgpu = 0, spitch = 0;
   struct mm_xr_stats a = {0}, b = {0};
   unsigned sub;
   out->built = xr && target && rp && rpx && mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &a);
   if (out->built) {
      out->cached = a.shadow_cached;
      out->shadow_bytes = spitch * h;
      /* sampled: converted into the shadow, the rows cleaned before the GPU reads them */
      p7w.n = 0;
      unsigned base = p7w.submits;
      bool ok = n11_pass(fr, rp, target, 2, 1, xr, &sub) && mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &a);
      out->load_clean = ok && a.rows_converted == h && p7_synced(sgpu, spitch * h, base, false);
      out->cleaned = a.shadow_cleaned;
      /* rendered into and stored: the shadow's rows invalidated after the pass, before the store reads them */
      p7w.n = 0;
      base = p7w.submits;
      ok = n11_pass(fr, rpx, xr, 0, 1, NULL, &sub) && mm_objects_texture_xr(xr, &shadow, &sgpu, &spitch, &b);
      out->store_inval = ok && b.stores == 1 && p7_synced(sgpu, spitch * h, base, true);
      out->store_us = b.store_us;
   }
   mmd_texture_release(xr);
   mmd_buffer_release(sbuf);
   free(mem);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   mmd_render_pipeline_release(rpx);
}

static void
test_p7_shadow(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      n11_close(&fr);
      return;
   }
   struct mm_gpu *gpu = mm_objects_gpu(fr.dev);
   p7w.real = gpu->ops;
   p7w.real_impl = gpu->impl;
   p7w.submits = 0;
   gpu->ops = &p7_ops;
   const bool by_caller = gpu->sync_by_caller;
   gpu->sync_by_caller = true; /* the DRM backend's way */

   struct p7_run fixed, wc, unsynced, big;
   p7_shadow_run(&fr, 207, 426, &fixed);
   CHECK(fixed.built, "P7: an XR texture sampled and stored: %s", mmd_last_error());
   CHECK(fixed.cached, "P7: its shadow is cached memory (the process's pages, imported), not the driver's "
         "write-combined memory");
   CHECK(fixed.load_clean && fixed.cleaned == fixed.shadow_bytes,
         "P7: a load cleans the rows it converted before the pass reads them (%llu of %llu bytes)",
         (unsigned long long)fixed.cleaned, (unsigned long long)fixed.shadow_bytes);
   CHECK(fixed.store_inval, "P7: after a pass that renders into it, the shadow's rows are invalidated before the "
         "store reads them");
   mm_shadow_mutation = 1;
   p7_shadow_run(&fr, 207, 426, &wc);
   mm_shadow_mutation = 0;
   CHECK(wc.built && !wc.cached, "P7 twin 1: the shadow in the driver's memory, as before, is seen");
   mm_shadow_mutation = 2;
   p7_shadow_run(&fr, 207, 426, &unsynced);
   mm_shadow_mutation = 0;
   CHECK(unsynced.built && unsynced.cached && !unsynced.load_clean && !unsynced.store_inval,
         "P7 twin 2: a cached shadow neither cleaned nor invalidated is seen (load %d, store %d)",
         unsynced.load_clean, unsynced.store_inval);
   /* the phone's surface: an 828x1702 snapshot */
   p7_shadow_run(&fr, 828, 1702, &big);
   CHECK(big.built && big.cached && big.load_clean && big.store_inval, "P7: 828x1702 as 207x426");
   printf("mali-metal: P7 XR 828x1702: shadow %.1f MiB, store %llu us on this host (cached); the same read from "
          "write-combined memory at 25 MB/s: %.0f ms\n", big.shadow_bytes / 1048576.0,
          (unsigned long long)big.store_us, big.shadow_bytes / 25e6 * 1e3);
   gpu->sync_by_caller = by_caller;
   gpu->ops = p7w.real;
   n11_close(&fr);
}


/* ---- P7: blits as GPU passes ------------------------------------------------------------------------------------
 *
 * One command buffer of Core Animation's close-path shape: a pass renders T, a blit encoder copies T into U whole and
 * a corner of T into U, and makes a mipmap chain of M (64x64, 7 levels, sRGB), and a pass samples U. Before P7 the
 * blits ran on the CPU: the command buffer ran synced (a wait for every earlier one and for its first pass) and the
 * copies read T through the driver's write-combined mapping. Now the copies and the chain are passes: no synced
 * command buffer, no blit on the CPU, one pass a copy and one a level, every chain clean through pandecode, the copy
 * pass rendering into U and sampling T. An sRGB copy stays on the CPU (bytes, not filtered values). */
struct p7b_run {
   bool ok, decoded, copy_names;
   unsigned passes;
   struct mm_cpu_stats d;
};

static void
p7b_frame(struct n11_frame *fr, NmbRenderPipeline *rp, NmbTexture *t, NmbTexture *u, NmbTexture *m, NmbTexture *out,
          NmbTexture *srgb_a, NmbTexture *srgb_b, struct p7b_run *r)
{
   memset(r, 0, sizeof(*r));
   struct mm_cpu_stats s0, s1;
   mm_objects_cpu_stats(&s0);
   const unsigned sub0 = fr->f->nr_submits;
   NmbCommandBuffer *cb = mmd_command_buffer_new(fr->q);
   struct NmbRenderPassDescriptor *pd = calloc(1, sizeof(*pd));
   pd->colors[0] = (struct NmbPassAttachment){.texture = t, .load = 2, .store = 1, .clear = {0.25, 0.5, 0.75, 1}};
   pd->width = 64;
   pd->height = 48;
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, pd) : NULL;
   bool ok = e && mmd_encoder_end(e);
   NmbEncoder *b = ok ? mmd_blit_encoder_new(cb) : NULL;
   const uint64_t o0[3] = {0, 0, 0}, whole[3] = {64, 48, 1}, o8[3] = {8, 8, 0}, corner[3] = {16, 16, 1},
                  o32[3] = {32, 16, 0};
   ok = b && mmd_blit_copy_texture(b, t, 0, 0, o0, whole, u, 0, 0, o0) &&
        mmd_blit_copy_texture(b, t, 0, 0, o8, corner, u, 0, 0, o32) && mmd_blit_generate_mipmaps(b, m) &&
        (!srgb_a || mmd_blit_copy_texture(b, srgb_a, 0, 0, o0, corner, srgb_b, 0, 0, o0)) && mmd_encoder_end(b);
   pd->colors[0] = (struct NmbPassAttachment){.texture = out, .load = 0, .store = 1};
   pd->width = pd->height = 32;
   e = ok ? mmd_render_encoder_new(cb, pd) : NULL;
   ok = e && mmd_render_set_pipeline(e, rp) && mmd_encoder_set_buffer(e, 1, fr->vbo, 0, 30) &&
        mmd_encoder_set_texture(e, 2, u, 0) && mmd_encoder_set_sampler(e, 2, fr->smp, 0) &&
        mmd_render_draw(e, 4, 0, 4, 1, 0) && mmd_encoder_end(e);
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 1000) == 0 &&
        mmd_command_buffer_status(cb) == 4;
   mmd_command_buffer_release(cb);
   free(pd);
   mm_objects_cpu_stats(&s1);
   r->ok = ok;
   r->passes = fr->f->nr_submits - sub0;
   r->d = (struct mm_cpu_stats){.cpu_blits = s1.cpu_blits - s0.cpu_blits, .gpu_blits = s1.gpu_blits - s0.gpu_blits,
                                .gpu_passes = s1.gpu_passes - s0.gpu_passes, .synced = s1.synced - s0.synced};
   r->decoded = ok && r->passes <= MM_FAKE_MAX_SUBMITS;
   for (unsigned i = 0; r->decoded && i < r->passes; i++) {
      const struct mm_fake_submit *sb = &fr->f->submits[(sub0 + i) % MM_FAKE_MAX_SUBMITS];
      char *text = NULL;
      if (sb->vtc_jc && !mm_test_decode(fr->f, sb->vtc_jc, &text))
         r->decoded = false;
      free(text);
      text = NULL;
      if (sb->frag_jc && !mm_test_decode(fr->f, sb->frag_jc, &text))
         r->decoded = false;
      /* the first copy (the second pass): renders into U, sampling T */
      if (i == 1 && r->passes > 2) {
         char *vt = NULL;
         const bool dv = sb->vtc_jc && mm_test_decode(fr->f, sb->vtc_jc, &vt);
         r->copy_names = dv && n11_text_has_address(text, mm_objects_texture_base(u)) &&
                         (n11_text_has_address(vt, mm_objects_texture_base(t)) ||
                          n11_text_has_address(text, mm_objects_texture_base(t)));
         free(vt);
      }
      free(text);
   }
}

static void
test_p7_gpu_blits(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      n11_close(&fr);
      return;
   }
   mm_gpu_blit_on_fake = 1; /* the passes are what is checked here, not their pixels (the fake GPU runs no shader) */
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 48, .levels = 1, .samples = 1,
                                     .usage = 0x5};
   NmbTexture *t = mmd_texture_new(fr.dev, &td), *u = mmd_texture_new(fr.dev, &td);
   struct NmbTextureDescriptor md = {.type = 2, .format = 81, .width = 64, .height = 64, .levels = 7, .samples = 1,
                                     .usage = 0x5};
   NmbTexture *m = mmd_texture_new(fr.dev, &md);
   struct NmbTextureDescriptor od = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1,
                                     .usage = 0x5};
   NmbTexture *out = mmd_texture_new(fr.dev, &od);
   struct NmbTextureDescriptor sd = {.type = 2, .format = 81, .width = 16, .height = 16, .levels = 1, .samples = 1,
                                     .usage = 0x5};
   NmbTexture *sa = mmd_texture_new(fr.dev, &sd), *sb = mmd_texture_new(fr.dev, &sd);
   CHECK(rp && t && u && m && out && sa && sb, "P7 blits: the textures and pipeline: %s", mmd_last_error());
   if (rp && t && u && m && out && sa && sb) {
      struct p7b_run fixed, twin, srgb;
      p7b_frame(&fr, rp, t, u, m, out, NULL, NULL, &fixed);
      CHECK(fixed.ok, "P7 blits: the frame runs: %s", mmd_last_error());
      CHECK(fixed.passes == 10 && fixed.d.gpu_blits == 3 && fixed.d.gpu_passes == 8,
            "P7 blits: two copies and a 7-level chain are 8 passes between the frame's 2 (%u passes, %llu blits on the "
            "GPU in %llu passes)", fixed.passes, (unsigned long long)fixed.d.gpu_blits,
            (unsigned long long)fixed.d.gpu_passes);
      CHECK(fixed.d.cpu_blits == 0 && fixed.d.synced == 0,
            "P7 blits: no blit on the CPU and the command buffer is not synced (%llu on the CPU, %llu synced)",
            (unsigned long long)fixed.d.cpu_blits, (unsigned long long)fixed.d.synced);
      CHECK(fixed.decoded, "P7 blits: every chain of the frame is clean through pandecode");
      CHECK(fixed.copy_names, "P7 blits: the copy's pass renders into U and samples T");
      mm_gpu_blit_mutation = 1;
      p7b_frame(&fr, rp, t, u, m, out, NULL, NULL, &twin);
      mm_gpu_blit_mutation = 0;
      CHECK(twin.ok && twin.passes == 2 && twin.d.cpu_blits == 3 && twin.d.synced == 1,
            "P7 twin: blits on the CPU, the command buffer synced, are seen (%u passes, %llu on the CPU, %llu synced)",
            twin.passes, (unsigned long long)twin.d.cpu_blits, (unsigned long long)twin.d.synced);
      p7b_frame(&fr, rp, t, u, m, out, sa, sb, &srgb);
      CHECK(srgb.ok && srgb.d.gpu_blits == 3 && srgb.d.cpu_blits == 1 && srgb.d.synced == 1,
            "P7 blits: an sRGB copy stays on the CPU, after the passes made before it (%llu GPU, %llu CPU)",
            (unsigned long long)srgb.d.gpu_blits, (unsigned long long)srgb.d.cpu_blits);
   }
   mmd_texture_release(sa);
   mmd_texture_release(sb);
   mmd_texture_release(out);
   mmd_texture_release(m);
   mmd_texture_release(u);
   mmd_texture_release(t);
   mmd_render_pipeline_release(rp);
   n11_close(&fr);
   mm_gpu_blit_on_fake = 0;
}

void
mm_test_n11_xr(void)
{
   test_xr_sample();
   test_xr_store();
   test_xr_round_trip();
   test_xr_cost();
   test_p7_shadow();
   test_p7_gpu_blits();
}

/* N12: Settings' search bar is a two-plane 'b3a8' IOSurface (CoreVideo's kCVPixelFormatType_30RGBLE_8A_BiPlanar:
 * plane 0 the colour words of 'w30r', plane 1 an 8-bit alpha byte a pixel) that Core Animation draws and samples as
 * RGB10A8_2P_XR10 (550) over plane 0; N11 refused it ("plane 0 of a planar IOSurface"), and the refusal marker sent
 * the next launch to metal2vulkan. Here: a 13x5 surface, plane 0 at 64 bytes a row, plane 1 at 32 bytes a row after
 * a gap; sampled, stored, the planes' bytes between rows and between planes untouched, the cache maintenance of each
 * plane's rows. */
enum { B3A8_CPITCH = 64, B3A8_APITCH = PAN_ARCH >= 9 ? 64 : 32 /* a row of v9's is whole 64 bytes */, B3A8_ALPHA = 4096 + 16 * 64 }; /* plane 1 past a gap after plane 0 */
static const struct NmbSurfacePlane n12_b3a8 = {.offset = 4096, .bytes_per_row = B3A8_CPITCH, .planar = true,
                                                .has_ycbcr = true, .pixel_format = 0x62336138, .plane = 0,
                                                .width = W, .height = H, .chroma_offset = B3A8_ALPHA,
                                                .chroma_bytes_per_row = B3A8_APITCH};

static void
test_b3a8_sample(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, 16384) == 0, "surface memory");
   memset(mem, 0xa5, 16384);
   for (unsigned y = 0; y < H; y++)
      for (unsigned x = 0; x < W; x++) {
         unsigned c[3];
         n11_codes(y * W + x, 1, c);
         const uint32_t w = n11_w30r(c[0], c[1], c[2]);
         memcpy(mem + n12_b3a8.offset + y * B3A8_CPITCH + x * 4, &w, 4);
         mem[B3A8_ALPHA + y * B3A8_APITCH + x] = (uint8_t)(y * 50 + x * 3); /* 0..249 */
      }
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, 16384, 0);
   struct NmbTextureDescriptor td = {.type = 2, .format = 550, .width = W, .height = H, .levels = 1, .samples = 1,
                                     .usage = 5};
   NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &n12_b3a8) : NULL;
   CHECK(t, "RGB10A8_2P_XR10 over plane 0 of a 'b3a8' IOSurface builds: %s", mmd_last_error());
   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(fr.dev, &ttd);
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   unsigned sub = 0;
   CHECK(t && target && rp && n11_pass(&fr, rp, target, 2, 1, t, &sub), "a pass sampling it: %s", mmd_last_error());
   void *shadow = NULL;
   uint64_t sgpu = 0, spitch = 0;
   struct mm_xr_stats st = {0};
   if (t)
      mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st);
   unsigned colour = 0, alpha = 0, alpha_one = 0;
   for (unsigned y = 0; shadow && y < H; y++)
      for (unsigned x = 0; x < W; x++) {
         unsigned c[3];
         n11_codes(y * W + x, 1, c);
         const uint16_t *px = (const uint16_t *)((const uint8_t *)shadow + y * spitch) + x * 4;
         bool ok = true;
         for (unsigned k = 0; k < 3; k++)
            ok &= n11_half_is(px[k], ((float)c[k] - 384.0f) / 510.0f);
         colour += ok;
         alpha += n11_half_is(px[3], (float)(y * 50 + x * 3) / 255.0f);
         alpha_one += px[3] == 0x3c00;
      }
   CHECK(st.loads == 1 && st.rows_converted == H, "both planes converted before the pass (%llu rows)",
         (unsigned long long)st.rows_converted);
   CHECK(colour == W * H, "plane 0: (code - 384) / 510 of each colour channel (%u of %u)", colour, W * H);
   CHECK(alpha == W * H, "plane 1: alpha byte / 255 (%u of %u)", alpha, W * H);
   CHECK(alpha_one <= 1, "twin: alpha is not BGR10_XR's 1.0 (%u pixels read 1.0)", alpha_one);
   /* another process changes only an alpha byte: the next pass converts that row */
   mem[B3A8_ALPHA + 2 * B3A8_APITCH + 4] = 255;
   CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub), "a second pass: %s", mmd_last_error());
   if (t)
      mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st);
   const uint16_t *p24 = shadow ? (const uint16_t *)((const uint8_t *)shadow + 2 * spitch) + 4 * 4 : NULL;
   CHECK(p24 && p24[3] == 0x3c00 && st.rows_converted == H + 1,
         "a changed alpha byte reaches the shadow (%04x), one row converted (%llu)", p24 ? p24[3] : 0,
         (unsigned long long)st.rows_converted);
   /* the cache maintenance: each plane's rows, not the gap between them */
   struct mm_range r[2];
   const unsigned nr = t ? mm_objects_texture_xr_ranges(t, r) : 0;
   const uint64_t base = sbuf ? mmd_buffer_gpu_address(sbuf) : 0;
   CHECK(nr == 2 && r[0].gpu == base + 4096 && r[0].size == B3A8_CPITCH * H && r[1].gpu == base + B3A8_ALPHA &&
            r[1].size == B3A8_APITCH * H,
         "cache maintenance of plane 0's rows and plane 1's rows (%u ranges)", nr);
   CHECK(nr != 2 || !(r[0].gpu <= base + B3A8_ALPHA - 1 && r[0].gpu + r[0].size > base + 4096 + B3A8_CPITCH * H),
         "twin: not one range over both planes and the gap");

   /* plane 1 alone as R8Unorm (Core Animation's own reads of the alpha plane): a plain texture over its bytes */
   struct NmbSurfacePlane p1 = n12_b3a8;
   p1.plane = 1;
   p1.offset = B3A8_ALPHA;
   p1.bytes_per_row = B3A8_APITCH;
   struct NmbTextureDescriptor r8 = td;
   r8.format = 10;
   NmbTexture *a8 = sbuf ? mmd_texture_new_iosurface(sbuf, &r8, &p1) : NULL;
   uint8_t got[W] = {0};
   const uint64_t row1[6] = {0, 1, 0, W, 1, 1};
   CHECK(a8 && mmd_texture_get_bytes(a8, got, W, 0, W, row1, 0, 0) && got[0] == 50 && got[3] == 59,
         "plane 1 as R8Unorm reads the alpha plane's own bytes (%u %u): %s", got[0], got[3], mmd_last_error());
   mmd_texture_release(a8);

   /* refused by name: over plane 1, over another OSType, over a surface without a second plane, an alpha plane that
    * starts inside the colour plane or runs past the surface */
   struct NmbSurfacePlane bad = n12_b3a8;
   bad.plane = 1;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad) && strstr(mmd_last_error(), "plane 1"),
         "550 over plane 1 refused: %s", mmd_last_error());
   bad = n12_b3a8;
   bad.pixel_format = 0x34323076; /* 420v */
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad) && strstr(mmd_last_error(), "'420v'"),
         "550 over a '420v' surface refused naming it: %s", mmd_last_error());
   bad = n12_b3a8;
   bad.has_ycbcr = false;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad), "550 without plane 1's facts refused");
   bad = n12_b3a8;
   bad.chroma_offset = 4096 + 2 * B3A8_CPITCH;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad) && strstr(mmd_last_error(), "overlaps"),
         "an alpha plane inside the colour plane refused: %s", mmd_last_error());
   bad = n12_b3a8;
   bad.chroma_offset = 16384 - 64;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad), "an alpha plane past the surface refused");
   CHECK(sbuf && !mmd_texture_new_on_buffer(sbuf, &td, 0, 64, true) && strstr(mmd_last_error(), "two-plane"),
         "550 over a buffer (no alpha plane) refused by name: %s", mmd_last_error());

   mmd_render_pipeline_release(rp);
   mmd_texture_release(target);
   mmd_texture_release(t);
   mmd_buffer_release(sbuf);
   free(mem);
   n11_close(&fr);
}

/* Rendered into: after a storing pass both planes hold the shadow's values -- colour codes as BGR10_XR's, bits 30-31
 * zero; alpha round(a * 255) of a clamped to [0, 1] -- the bytes past each row and between the planes untouched; a
 * load-and-store round-trips every byte; 551 (sRGB) keeps alpha linear. */
static void
test_b3a8_store(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   static const uint64_t fmts[2] = {550, 551};
   NmbRenderPipeline *rp = n11_pipeline(&fr, 550);
   CHECK(rp, "a pipeline for RGB10A8_2P_XR10: %s", mmd_last_error());
   for (unsigned f = 0; f < 2; f++) {
      uint8_t *mem = NULL;
      CHECK(posix_memalign((void **)&mem, 16384, 16384) == 0, "surface memory");
      memset(mem, 0xa5, 16384);
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, 16384, 0);
      struct NmbTextureDescriptor td = {.type = 2, .format = fmts[f], .width = W, .height = H, .levels = 1,
                                        .samples = 1, .usage = 5};
      NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &n12_b3a8) : NULL;
      void *shadow = NULL;
      uint64_t sgpu = 0, spitch = 0;
      struct mm_xr_stats st = {0};
      if (t)
         mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st);
      static const uint16_t av[] = {0x0000, 0x3c00, 0x3800 /* 0.5 */, 0xbc00 /* -1 */, 0x4000 /* 2 */, 0x2c00 /* 1/16 */};
      for (unsigned y = 0; shadow && y < H; y++)
         for (unsigned x = 0; x < W; x++) {
            uint16_t *px = (uint16_t *)((uint8_t *)shadow + y * spitch) + x * 4;
            px[0] = 0x3800; /* 0.5 */
            px[1] = 0x0000;
            px[2] = 0x3c00;
            px[3] = av[(y * W + x) % 6];
         }
      unsigned sub = 0;
      CHECK(t && rp && n11_pass(&fr, rp, t, 0, 1, NULL, &sub), "format %llu: a pass storing it: %s",
            (unsigned long long)fmts[f], mmd_last_error());
      static const uint8_t want_a[] = {0, 255, 128, 0, 255, 16};
      unsigned colour = 0, alpha = 0, pad = 0, gap = 0;
      for (unsigned y = 0; y < H; y++) {
         for (unsigned x = 0; x < W; x++) {
            uint32_t w;
            memcpy(&w, mem + n12_b3a8.offset + y * B3A8_CPITCH + x * 4, 4);
            const unsigned r = (w >> 20) & 1023, g = (w >> 10) & 1023, b = w & 1023;
            colour += (w >> 30) == 0 && g == 384 && b == 894 && (f ? r > 639 : r == 639); /* sRGB 0.5 encodes higher */
            alpha += mem[B3A8_ALPHA + y * B3A8_APITCH + x] == want_a[(y * W + x) % 6];
         }
         for (unsigned b = W * 4; b < B3A8_CPITCH; b++)
            pad += mem[n12_b3a8.offset + y * B3A8_CPITCH + b] == 0xa5;
         for (unsigned b = W; b < B3A8_APITCH; b++)
            pad += mem[B3A8_ALPHA + y * B3A8_APITCH + b] == 0xa5;
      }
      for (unsigned b = n12_b3a8.offset + H * B3A8_CPITCH; b < B3A8_ALPHA; b++)
         gap += mem[b] == 0xa5;
      CHECK(colour == W * H, "format %llu: plane 0's colour words (%u of %u)", (unsigned long long)fmts[f], colour,
            W * H);
      CHECK(alpha == W * H, "format %llu: plane 1's alpha bytes, round(a * 255) clamped, linear (%u of %u)",
            (unsigned long long)fmts[f], alpha, W * H);
      CHECK(pad == (B3A8_CPITCH - W * 4 + B3A8_APITCH - W) * H && gap == B3A8_ALPHA - 4096 - H * B3A8_CPITCH,
            "the rows' padding and the gap between the planes untouched (%u, %u)", pad, gap);
      CHECK(mem[n12_b3a8.offset + W * 4] == 0xa5 && mem[B3A8_ALPHA + W] == 0xa5,
            "twin: the store wrote no wider than the texture's rows");
      /* load and store: every byte of both planes round-trips */
      for (unsigned i = 0; i < H * B3A8_APITCH; i++)
         if (i % B3A8_APITCH < W)
            mem[B3A8_ALPHA + i] = (uint8_t)(i * 13 + 7);
      uint8_t before[16384];
      memcpy(before, mem, 16384);
      CHECK(t && n11_pass(&fr, rp, t, 1, 1, NULL, &sub) && !memcmp(before, mem, 16384),
            "format %llu: loaded and stored, both planes round-trip byte for byte", (unsigned long long)fmts[f]);
      mmd_texture_release(t);
      mmd_buffer_release(sbuf);
      free(mem);
   }
   mmd_render_pipeline_release(rp);
   n11_close(&fr);
}

void
mm_test_n12_planes(void)
{
   test_b3a8_sample();
   test_b3a8_store();
}

/* ---- N13: two-plane YCbCr textures (500-545) over an IOSurface's two planes ---------------------------------------
 *
 * The references here are the test's own: chroma by bilinear interpolation at the texel's centre (clamped to the
 * plane) rounded to a code, colour by the BT.601/709/2020 equations in floating point (video range: luma (Y - 64) / 876,
 * chroma (C - 512) / 896 in 10-bit units; full range: Y / (2^b - 1), (C - 512) / 1024), the sRGB curve in double; the
 * driver's integer arithmetic (src/ycbcr.h) must land within a few 1/2048 steps of them. Each check has a twin: the
 * same reference under another matrix, another range, or red and blue swapped must NOT fit. */
enum { YW = 13, YH = 7, YLUMA = 4096, YMEM = 65536 };

struct n13_case {
   uint64_t format;
   unsigned bits, sub; /* 0 4:2:0, 1 4:2:2, 2 4:4:4 */
   bool packed;
   int out;            /* 0 converted, 1 sRGB, 2 codes */
};

static const struct n13_case n13_cases[] = {
   {500, 8, 0, false, 0},  {502, 8, 1, false, 0},  {503, 8, 2, false, 0},  {505, 10, 0, false, 0},
   {506, 10, 1, false, 0}, {507, 10, 2, false, 0}, {508, 10, 0, true, 0},  {509, 10, 1, true, 0},
   {510, 10, 2, true, 0},  {520, 8, 0, false, 1},  {522, 8, 1, false, 1},  {523, 8, 2, false, 1},
   {525, 10, 0, false, 1}, {526, 10, 1, false, 1}, {527, 10, 2, false, 1}, {528, 10, 0, true, 1},
   {529, 10, 1, true, 1},  {530, 10, 2, true, 1},  {540, 8, 0, false, 2},  {541, 8, 1, false, 2},
   {542, 8, 2, false, 2},  {543, 10, 0, false, 2}, {544, 10, 1, false, 2}, {545, 10, 2, false, 2},
};

static uint32_t
n13_cc(const char *s)
{
   return (uint32_t)(uint8_t)s[0] << 24 | (uint32_t)(uint8_t)s[1] << 16 | (uint32_t)(uint8_t)s[2] << 8 | (uint8_t)s[3];
}

/* the CoreVideo OSType of a case's codes and subsampling, video or full range */
static uint32_t
n13_ostype(const struct n13_case *c, bool video)
{
   static const char *eight[2][3] = {{"420f", "422f", "444f"}, {"420v", "422v", "444v"}};
   static const char *ten[2][3] = {{"xf20", "xf22", "xf44"}, {"x420", "x422", "x444"}};
   static const char *packed[2][3] = {{"pf20", "pf22", "pf44"}, {"p420", "p422", "p444"}};
   return n13_cc((c->bits == 8 ? eight : c->packed ? packed : ten)[video][c->sub]);
}

static uint32_t n13_seed;
static unsigned
n13_rand(void)
{
   n13_seed = n13_seed * 1664525u + 1013904223u;
   return n13_seed >> 8;
}

/* a surface's planes from code arrays: luma[YH][YW], chroma pairs cb/cr [ch][cw]; the unused bits (10-bit words' low
 * six, packed words' top two) random, so that a reader that keeps them shows */
struct n13_planes {
   unsigned luma[YH][YW], cb[YH][YW], cr[YH][YW];
   unsigned cw, ch;
   uint64_t lpitch, coff, cpitch;
};

static void
n13_put(const struct n13_case *c, uint8_t *row, unsigned i, unsigned code)
{
   if (c->bits == 8)
      row[i] = (uint8_t)code;
   else if (!c->packed) {
      const unsigned v = code << 6 | (n13_rand() & 63);
      row[2 * i] = (uint8_t)v, row[2 * i + 1] = (uint8_t)(v >> 8);
   } else {
      uint32_t w;
      memcpy(&w, row + i / 3 * 4, 4);
      w = (w & ~(1023u << (10 * (i % 3)))) | code << (10 * (i % 3));
      memcpy(row + i / 3 * 4, &w, 4);
   }
}

static void
n13_fill(const struct n13_case *c, struct n13_planes *p, uint8_t *mem, unsigned salt)
{
   const unsigned max = (1u << c->bits) - 1;
   p->cw = c->sub < 2 ? (YW + 1) / 2 : YW;
   p->ch = c->sub == 0 ? (YH + 1) / 2 : YH;
   p->lpitch = 128;
   p->coff = YLUMA + YH * p->lpitch + 256;
   p->cpitch = 256;
   memset(mem, 0xa5, YMEM);
   if (c->packed) /* the packed rows' words start from random top bits */
      for (unsigned i = YLUMA; i < YMEM; i++)
         mem[i] = (uint8_t)n13_rand();
   n13_seed = 12345u + salt;
   for (unsigned y = 0; y < YH; y++)
      for (unsigned x = 0; x < YW; x++) {
         p->luma[y][x] = n13_rand() % (max + 1);
         n13_put(c, mem + YLUMA + y * p->lpitch, x, p->luma[y][x]);
      }
   for (unsigned y = 0; y < p->ch; y++)
      for (unsigned x = 0; x < p->cw; x++) {
         p->cb[y][x] = n13_rand() % (max + 1);
         p->cr[y][x] = n13_rand() % (max + 1);
         n13_put(c, mem + p->coff + y * p->cpitch, 2 * x, p->cb[y][x]);
         n13_put(c, mem + p->coff + y * p->cpitch, 2 * x + 1, p->cr[y][x]);
      }
}

/* bilinear chroma at texel (x, y), the plane clamped, rounded to a code */
static unsigned
n13_chroma(const struct n13_case *c, const struct n13_planes *p, unsigned v[YH][YW], unsigned x, unsigned y)
{
   const bool hx = c->sub < 2, hy = c->sub == 0;
   const double u = hx ? (x + 0.5) / 2.0 - 0.5 : x, w = hy ? (y + 0.5) / 2.0 - 0.5 : y;
   const int u0 = (int)floor(u), w0 = (int)floor(w);
   const double fu = u - u0, fw = w - w0;
   double s = 0;
   for (int j = 0; j < 2; j++)
      for (int i = 0; i < 2; i++) {
         int cx = u0 + i, cy = w0 + j;
         cx = cx < 0 ? 0 : cx >= (int)p->cw ? (int)p->cw - 1 : cx;
         cy = cy < 0 ? 0 : cy >= (int)p->ch ? (int)p->ch - 1 : cy;
         s += (i ? fu : 1 - fu) * (j ? fw : 1 - fw) * v[cy][cx];
      }
   return (unsigned)floor(s + 0.5);
}

static double
n13_srgb_decode(double c)
{
   return c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4);
}

/* the reference colour of codes (Y, Cb, Cr) of b bits; matrix 0 601, 1 709, 2 2020; out as Metal reads */
static void
n13_ref(int out, unsigned b, bool video, int matrix, unsigned Y, unsigned Cb, unsigned Cr, double rgb[3])
{
   const double max = (double)((1u << b) - 1);
   if (out == 2) {
      rgb[0] = Cr / max, rgb[1] = Y / max, rgb[2] = Cb / max;
      return;
   }
   static const double K[3][2] = {{0.299, 0.114}, {0.2126, 0.0722}, {0.2627, 0.0593}};
   const double kr = K[matrix][0], kb = K[matrix][1], kg = 1 - kr - kb;
   const double s = (double)(1u << (10 - b));
   double yn, cbn, crn;
   if (video)
      yn = (Y * s - 64) / 876, cbn = (Cb * s - 512) / 896, crn = (Cr * s - 512) / 896;
   else
      yn = Y / max, cbn = (Cb * s - 512) / 1024, crn = (Cr * s - 512) / 1024;
   const double r = yn + 2 * (1 - kr) * crn, bl = yn + 2 * (1 - kb) * cbn, g = (yn - kr * r - kb * bl) / kg;
   const double v[3] = {r, g, bl};
   for (unsigned k = 0; k < 3; k++) {
      const double x = v[k] < 0 ? 0 : v[k] > 1 ? 1 : v[k];
      rgb[k] = out == 1 ? n13_srgb_decode(x) : x;
   }
}

static bool
n13_fits(const uint16_t *px, const double rgb[3], bool swap, double tol)
{
   for (unsigned k = 0; k < 3; k++)
      if (fabs(n11_half(px[swap ? 2 - k : k]) - rgb[k]) > tol)
         return false;
   return true;
}

static void
test_ycbcr_sample(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(fr.dev, &ttd);
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   static const char *matrices[4] = {NULL, "ITU_R_709_2", "ITU_R_2020", "SMPTE_240M_1995"};
   static const int matrix_of[4] = {0, 1, 2, 1};
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, YMEM) == 0, "surface memory");
   unsigned made = 0, cases = 0;
   for (unsigned ci = 0; ci < sizeof(n13_cases) / sizeof(n13_cases[0]); ci++) {
      const struct n13_case *c = &n13_cases[ci];
      const double tol = c->out == 2 ? 0.0006 : c->out == 1 ? 0.0045 : 3.0 / 2048;
      for (unsigned video = 0; video < 2; video++)
         for (unsigned m = 0; m < (c->out == 2 ? 1u : 4u); m++) {
            struct n13_planes p;
            n13_fill(c, &p, mem, ci * 8 + video * 4 + m);
            NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
            const struct NmbSurfacePlane sp = {.offset = YLUMA, .bytes_per_row = p.lpitch, .planar = true,
                                               .has_ycbcr = true, .pixel_format = n13_ostype(c, video), .plane = 0,
                                               .width = YW, .height = YH, .chroma_offset = p.coff,
                                               .chroma_bytes_per_row = p.cpitch, .matrix = matrices[m]};
            struct NmbTextureDescriptor td = {.type = 2, .format = c->format, .width = YW, .height = YH,
                                              .levels = 1, .samples = 1, .usage = 1};
            NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
            unsigned sub = 0;
            cases++;
            CHECK(t && target && rp && n11_pass(&fr, rp, target, 2, 1, t, &sub),
                  "format %llu over '%.4s' (matrix %s) builds and is sampled: %s", (unsigned long long)c->format,
                  (const char *)&(uint32_t){__builtin_bswap32(sp.pixel_format)}, matrices[m] ? matrices[m] : "none",
                  mmd_last_error());
            void *shadow = NULL;
            uint64_t sgpu = 0, spitch = 0;
            struct mm_xr_stats st = {0};
            if (t && mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st))
               made++;
            unsigned good = 0, wrong_matrix = 0, wrong_range = 0, swapped = 0, alpha = 0;
            for (unsigned y = 0; shadow && y < YH; y++)
               for (unsigned x = 0; x < YW; x++) {
                  const uint16_t *px = (const uint16_t *)((const uint8_t *)shadow + y * spitch) + x * 4;
                  const unsigned Cb = n13_chroma(c, &p, p.cb, x, y), Cr = n13_chroma(c, &p, p.cr, x, y);
                  double ref[3], twin[3];
                  n13_ref(c->out, c->bits, video, matrix_of[m], p.luma[y][x], Cb, Cr, ref);
                  good += n13_fits(px, ref, false, tol);
                  alpha += px[3] == 0x3c00;
                  n13_ref(c->out, c->bits, video, (matrix_of[m] + 1) % 3, p.luma[y][x], Cb, Cr, twin);
                  wrong_matrix += n13_fits(px, twin, false, tol);
                  n13_ref(c->out, c->bits, !video, matrix_of[m], p.luma[y][x], Cb, Cr, twin);
                  wrong_range += n13_fits(px, twin, false, tol);
                  swapped += n13_fits(px, ref, true, tol);
               }
            CHECK(good == YW * YH && alpha == YW * YH && st.rows_converted == YH,
                  "format %llu, %s range, matrix %s: %u of %u texels match the reference, alpha 1 (%u), %llu rows",
                  (unsigned long long)c->format, video ? "video" : "full", matrices[m] ? matrices[m] : "none", good,
                  YW * YH, alpha, (unsigned long long)st.rows_converted);
            if (c->out != 2) {
               CHECK(wrong_matrix < YW * YH / 2 && wrong_range < YW * YH / 2,
                     "format %llu twin: another matrix (%u) or range (%u) does not fit", (unsigned long long)c->format,
                     wrong_matrix, wrong_range);
            } else {
               CHECK(swapped < YW * YH / 2, "format %llu twin: red Cr and blue Cb, not swapped (%u fit swapped)",
                     (unsigned long long)c->format, swapped);
            }
            mmd_texture_release(t);
            mmd_buffer_release(sbuf);
         }
   }
   CHECK(made == cases, "every case made a held texture (%u of %u)", made, cases);

   /* 542 over the render server's '_RB4' (8-bit 4:4:4, green codes in plane 0, blue and red pairs in plane 1) */
   {
      const struct n13_case *c = &n13_cases[20];
      struct n13_planes p;
      n13_fill(c, &p, mem, 99);
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
      const struct NmbSurfacePlane sp = {.offset = YLUMA, .bytes_per_row = p.lpitch, .planar = true, .has_ycbcr = true,
                                         .pixel_format = n13_cc("_RB4"), .width = YW, .height = YH,
                                         .chroma_offset = p.coff, .chroma_bytes_per_row = p.cpitch};
      struct NmbTextureDescriptor td = {.type = 2, .format = 542, .width = YW, .height = YH, .levels = 1, .samples = 1,
                                        .usage = 5};
      NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      unsigned sub = 0, good = 0;
      CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub), "542 over '_RB4' builds and is sampled: %s",
            mmd_last_error());
      void *shadow = NULL;
      uint64_t sgpu = 0, spitch = 0;
      struct mm_xr_stats st = {0};
      if (t)
         mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st);
      for (unsigned y = 0; shadow && y < YH; y++)
         for (unsigned x = 0; x < YW; x++) {
            const uint16_t *px = (const uint16_t *)((const uint8_t *)shadow + y * spitch) + x * 4;
            const double ref[3] = {p.cr[y][x] / 255.0, p.luma[y][x] / 255.0, p.cb[y][x] / 255.0};
            good += n13_fits(px, ref, false, 0.0006);
         }
      CHECK(good == YW * YH, "542 over '_RB4': red the plane-1 pair's second byte, green plane 0, blue the first "
            "(%u of %u)", good, YW * YH);
      mmd_texture_release(t);
      mmd_buffer_release(sbuf);
   }
   free(mem);
   mmd_render_pipeline_release(rp);
   mmd_texture_release(target);
   n11_close(&fr);
}

/* A changed byte converts only the rows that read it: a luma byte its own row; a 4:2:0 chroma row the texel rows that
 * filter from it (2c - 1 .. 2c + 2); nothing changed, nothing converted. White and black are exact. */
static void
test_ycbcr_rows(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(fr.dev, &ttd);
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, YMEM) == 0, "surface memory");
   const struct n13_case *c = &n13_cases[0]; /* 500 over '420v' */
   struct n13_planes p;
   n13_fill(c, &p, mem, 7);
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
   const struct NmbSurfacePlane sp = {.offset = YLUMA, .bytes_per_row = p.lpitch, .planar = true, .has_ycbcr = true,
                                      .pixel_format = n13_cc("420v"), .width = YW, .height = YH,
                                      .chroma_offset = p.coff, .chroma_bytes_per_row = p.cpitch};
   struct NmbTextureDescriptor td = {.type = 2, .format = 500, .width = YW, .height = YH, .levels = 1, .samples = 1,
                                     .usage = 1};
   NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
   unsigned sub = 0;
   void *shadow = NULL;
   uint64_t sgpu = 0, spitch = 0;
   struct mm_xr_stats st = {0};
   CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub) && mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st) &&
            st.rows_converted == YH, "first pass: every row (%llu)", (unsigned long long)st.rows_converted);
   CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub) && mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st) &&
            st.rows_converted == YH && st.loads == 2, "unchanged: no row (%llu)", (unsigned long long)st.rows_converted);
   mem[YLUMA + 3 * p.lpitch + 5] ^= 0x40;
   CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub) && mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st) &&
            st.rows_converted == YH + 1, "a luma byte of row 3: one row (%llu)",
         (unsigned long long)st.rows_converted - YH);
   mem[p.coff + 2 * p.cpitch + 1] ^= 0x40; /* chroma row 2: texel rows 3, 4, 5, 6 */
   CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub) && mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st) &&
            st.rows_converted == YH + 1 + 4, "a chroma byte of chroma row 2: rows 3-6 (%llu)",
         (unsigned long long)st.rows_converted - YH - 1);
   CHECK(st.rows_converted != YH + 1 + 2, "twin: not only the chroma row's own two texel rows");
   /* the cache maintenance: the luma plane's rows and the chroma plane's rows */
   struct mm_range r[2];
   const unsigned nr = t ? mm_objects_texture_xr_ranges(t, r) : 0;
   const uint64_t base = sbuf ? mmd_buffer_gpu_address(sbuf) : 0;
   CHECK(nr == 2 && r[0].gpu == base + YLUMA && r[0].size == p.lpitch * YH && r[1].gpu == base + p.coff &&
            r[1].size == p.cpitch * p.ch, "cache maintenance of each plane's rows (%u ranges, %llu chroma bytes)", nr,
         nr == 2 ? (unsigned long long)r[1].size : 0ull);
   mmd_texture_release(t);
   mmd_buffer_release(sbuf);

   /* white and black, every matrix, both ranges: exactly 1.0 and 0.0 */
   static const char *matrices[3] = {NULL, "ITU_R_709_2", "ITU_R_2020"};
   unsigned exact = 0, n = 0;
   for (unsigned video = 0; video < 2; video++)
      for (unsigned m = 0; m < 3; m++)
         for (unsigned white = 0; white < 2; white++) {
            memset(mem + YLUMA, white ? (video ? 235 : 255) : (video ? 16 : 0), YH * p.lpitch);
            memset(mem + p.coff, 128, p.ch * p.cpitch);
            sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
            struct NmbSurfacePlane s2 = sp;
            s2.pixel_format = n13_cc(video ? "420v" : "420f");
            s2.matrix = matrices[m];
            t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &s2) : NULL;
            if (t && n11_pass(&fr, rp, target, 2, 1, t, &sub) &&
                mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st)) {
               bool all = true;
               for (unsigned y = 0; y < YH; y++)
                  for (unsigned x = 0; x < YW; x++) {
                     const uint16_t *px = (const uint16_t *)((const uint8_t *)shadow + y * spitch) + x * 4;
                     for (unsigned k = 0; k < 3; k++)
                        all &= px[k] == (white ? 0x3c00 : 0x0000);
                  }
               exact += all;
            }
            n++;
            mmd_texture_release(t);
            mmd_buffer_release(sbuf);
         }
   CHECK(exact == n, "white reads exactly 1.0 and black 0.0 under every matrix and range (%u of %u)", exact, n);
   free(mem);
   mmd_render_pipeline_release(rp);
   mmd_texture_release(target);
   n11_close(&fr);
}

/* Rendered into: '_RB4' as 542 (the widget snapshots) and 545 store each texel's green, blue and red as codes into
 * both planes, the padding and the gap kept, and load-and-store round-trips every byte; 500/502/503/505 store luma and
 * each chroma block's average by the surface's matrix and range, within a code of the test's own float encode. */
static void
n13_encode(unsigned b, bool video, int matrix, const double rgb[3], double ycc[3])
{
   static const double K[3][2] = {{0.299, 0.114}, {0.2126, 0.0722}, {0.2627, 0.0593}};
   const double kr = K[matrix][0], kb = K[matrix][1], kg = 1 - kr - kb;
   const double s = (double)(1u << (b - 8));
   const double yv = kr * rgb[0] + kg * rgb[1] + kb * rgb[2];
   const double cb = (rgb[2] - yv) / (2 * (1 - kb)), cr = (rgb[0] - yv) / (2 * (1 - kr));
   if (video)
      ycc[0] = s * (16 + 219 * yv), ycc[1] = s * (128 + 224 * cb), ycc[2] = s * (128 + 224 * cr);
   else
      ycc[0] = ((1u << b) - 1) * yv, ycc[1] = s * (128 + 256 * cb), ycc[2] = s * (128 + 256 * cr);
}

static unsigned
n13_get(const struct n13_case *c, const uint8_t *row, unsigned i)
{
   if (c->bits == 8)
      return row[i];
   return (unsigned)(row[2 * i] | row[2 * i + 1] << 8) >> 6;
}

/* the half of v in [0, 1] whose significand holds it exactly (the 1/1024 grid) */
static uint16_t
n13_half_of(float v)
{
   if (v == 0.0f)
      return 0;
   int e;
   const float m = frexpf(v, &e); /* v = m 2^e, m in [0.5, 1) */
   if (e - 1 < -14)
      return (uint16_t)lrintf(ldexpf(v, 24));
   return (uint16_t)((e - 1 + 15) << 10 | ((unsigned)lrintf(ldexpf(m, 11)) & 1023));
}

static void
test_ycbcr_store(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, YMEM) == 0, "surface memory");
   static const unsigned which[] = {20, 23, 0, 1, 2, 3}; /* 542, 545, 500, 502, 503, 505 */
   for (unsigned wi = 0; wi < sizeof(which) / sizeof(which[0]); wi++) {
      const struct n13_case *c = &n13_cases[which[wi]];
      const bool codes = c->out == 2;
      const unsigned w = codes ? YW : 12, h = codes ? YH : 6; /* blocks tile the converted ones */
      struct n13_planes p;
      n13_fill(c, &p, mem, 50 + wi);
      p.cw = c->sub < 2 ? w / 2 : w;
      p.ch = c->sub == 0 ? h / 2 : h;
      const bool video = !codes && (wi & 1);
      const int matrix = codes ? 0 : (int)(wi % 3);
      static const char *names[3] = {NULL, "ITU_R_709_2", "ITU_R_2020"};
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
      const struct NmbSurfacePlane sp = {.offset = YLUMA, .bytes_per_row = p.lpitch, .planar = true, .has_ycbcr = true,
                                         .pixel_format = which[wi] == 20 ? n13_cc("_RB4") : n13_ostype(c, video),
                                         .width = w, .height = h, .chroma_offset = p.coff,
                                         .chroma_bytes_per_row = p.cpitch, .matrix = names[matrix]};
      struct NmbTextureDescriptor td = {.type = 2, .format = c->format, .width = w, .height = h, .levels = 1,
                                        .samples = 1, .usage = 5};
      NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      NmbRenderPipeline *rp = n11_pipeline(&fr, c->format);
      CHECK(t && rp, "format %llu: a render target over '%.4s' and a pipeline: %s", (unsigned long long)c->format,
            (const char *)&(uint32_t){__builtin_bswap32(sp.pixel_format)}, mmd_last_error());
      void *shadow = NULL;
      uint64_t sgpu = 0, spitch = 0;
      struct mm_xr_stats st = {0};
      if (t)
         mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st);
      double val[YH][YW][3];
      for (unsigned y = 0; shadow && y < h; y++)
         for (unsigned x = 0; x < w; x++) {
            uint16_t *px = (uint16_t *)((uint8_t *)shadow + y * spitch) + x * 4;
            for (unsigned k = 0; k < 3; k++) {
               const unsigned q = n13_rand() % 1025; /* a half on the 1/1024 grid, exact */
               px[k] = n13_half_of(q / 1024.0f);
               val[y][x][k] = q / 1024.0;
            }
            px[3] = 0x3c00;
         }
      uint8_t before[YMEM];
      memcpy(before, mem, YMEM);
      unsigned sub = 0;
      CHECK(t && rp && n11_pass(&fr, rp, t, 0 /* don't care */, 1, NULL, &sub), "format %llu: a pass storing it: %s",
            (unsigned long long)c->format, mmd_last_error());
      const unsigned max = (1u << c->bits) - 1;
      unsigned good = 0, twin = 0, n = 0, kept = 1;
      for (unsigned y = 0; y < h; y++)
         for (unsigned x = 0; x < w; x++) {
            const unsigned Y = n13_get(c, mem + YLUMA + y * p.lpitch, x);
            double e[3];
            if (codes) {
               const unsigned cy = y, cx = x;
               const unsigned Cb = n13_get(c, mem + p.coff + cy * p.cpitch, 2 * cx),
                              Cr = n13_get(c, mem + p.coff + cy * p.cpitch, 2 * cx + 1);
               good += Y == (unsigned)floor(val[y][x][1] * max + 0.5) && Cb == (unsigned)floor(val[y][x][2] * max + 0.5) &&
                       Cr == (unsigned)floor(val[y][x][0] * max + 0.5);
               twin += Cb == (unsigned)floor(val[y][x][0] * max + 0.5) && Cr == (unsigned)floor(val[y][x][2] * max + 0.5);
            } else {
               n13_encode(c->bits, video, matrix, val[y][x], e);
               double emax = video ? (235 << (c->bits - 8)) : max;
               (void)emax;
               const double ey = e[0] < 0 ? 0 : e[0] > max ? max : e[0];
               good += fabs(Y - ey) <= 1.0;
               n13_encode(c->bits, video, (matrix + 1) % 3, val[y][x], e);
               twin += fabs(Y - e[0]) <= 1.0;
            }
            n++;
         }
      unsigned cgood = 0, cn = 0;
      if (!codes)
         for (unsigned cy = 0; cy < p.ch; cy++)
            for (unsigned cx = 0; cx < p.cw; cx++) {
               const unsigned bx = c->sub < 2 ? 2 : 1, by = c->sub == 0 ? 2 : 1;
               double avg[3] = {0, 0, 0};
               for (unsigned j = 0; j < by; j++)
                  for (unsigned i = 0; i < bx; i++) {
                     double e[3];
                     n13_encode(c->bits, video, matrix, val[cy * by + j][cx * bx + i], e);
                     for (unsigned k = 1; k < 3; k++)
                        avg[k] += e[k] / (bx * by);
                  }
               const unsigned Cb = n13_get(c, mem + p.coff + cy * p.cpitch, 2 * cx),
                              Cr = n13_get(c, mem + p.coff + cy * p.cpitch, 2 * cx + 1);
               const double lim = c->bits == 8 ? 1.0 : 1.0;
               cgood += fabs(Cb - (avg[1] < 0 ? 0 : avg[1] > max ? max : avg[1])) <= lim &&
                        fabs(Cr - (avg[2] < 0 ? 0 : avg[2] > max ? max : avg[2])) <= lim;
               cn++;
            }
      /* every byte outside the planes' codes untouched */
      const uint64_t row = (uint64_t)w * (c->bits == 8 ? 1 : 2), crow = (uint64_t)2 * p.cw * (c->bits == 8 ? 1 : 2);
      for (uint64_t i = 0; i < YMEM; i++) {
         const bool in_luma = i >= YLUMA && i < YLUMA + h * p.lpitch && (i - YLUMA) % p.lpitch < row;
         const bool in_chroma = i >= p.coff && i < p.coff + p.ch * p.cpitch && (i - p.coff) % p.cpitch < crow;
         if (!in_luma && !in_chroma && mem[i] != before[i])
            kept = 0;
      }
      CHECK(good == n && (codes || cgood == cn), "format %llu over '%.4s' (%s range, matrix %d): luma %u of %u, chroma "
            "%u of %u stored as the reference", (unsigned long long)c->format,
            (const char *)&(uint32_t){__builtin_bswap32(sp.pixel_format)}, video ? "video" : "full", matrix, good, n,
            cgood, cn);
      CHECK(twin < n / 2, "format %llu twin: not %s (%u of %u)", (unsigned long long)c->format,
            codes ? "red and blue swapped" : "another matrix", twin, n);
      CHECK(kept, "format %llu: the rows' padding and the bytes between the planes untouched",
            (unsigned long long)c->format);
      if (codes) {
         memcpy(before, mem, YMEM);
         CHECK(t && n11_pass(&fr, rp, t, 1 /* load */, 1, NULL, &sub) && !memcmp(before, mem, YMEM),
               "format %llu: loaded and stored, both planes round-trip byte for byte", (unsigned long long)c->format);
      }
      mmd_render_pipeline_release(rp);
      mmd_texture_release(t);
      mmd_buffer_release(sbuf);
   }
   free(mem);
   n11_close(&fr);
}

/* Refused by name, as Metal or the bridge refuses: plain creation, another plane, codes of other bits or chroma
 * coarser than the format's, an unknown matrix, another size, the packed code formats; rendering into a sRGB twin, a
 * packed or a subsampled code format, or a 4:2:0 one of odd size; a view as another format. */
static void
test_ycbcr_refusals(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, YMEM) == 0, "surface memory");
   struct n13_planes p;
   n13_fill(&n13_cases[0], &p, mem, 3);
   NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
   const struct NmbSurfacePlane sp = {.offset = YLUMA, .bytes_per_row = p.lpitch, .planar = true, .has_ycbcr = true,
                                      .pixel_format = n13_cc("420v"), .width = YW, .height = YH,
                                      .chroma_offset = p.coff, .chroma_bytes_per_row = p.cpitch};
   struct NmbTextureDescriptor td = {.type = 2, .format = 500, .width = YW, .height = YH, .levels = 1, .samples = 1,
                                     .usage = 5};
   CHECK(!mmd_texture_new(fr.dev, &td) && strstr(mmd_last_error(), "over an IOSurface"),
         "plain creation of 500 refused by name: %s", mmd_last_error());
   CHECK(sbuf && !mmd_texture_new_on_buffer(sbuf, &td, 0, 64, false) && strstr(mmd_last_error(), "two-plane YCbCr"),
         "500 over a buffer refused by name");
   struct NmbSurfacePlane bad = sp;
   bad.plane = 1;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad) && strstr(mmd_last_error(), "plane 1"),
         "plane 1 refused: %s", mmd_last_error());
   bad = sp;
   bad.pixel_format = n13_cc("x420");
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad) && strstr(mmd_last_error(), "'x420'"),
         "500 over 10-bit codes refused naming the OSType: %s", mmd_last_error());
   bad = sp;
   struct NmbTextureDescriptor t503 = td;
   t503.format = 503;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &t503, &bad) && strstr(mmd_last_error(), "'420v'"),
         "503 (4:4:4) over a 4:2:0 surface refused");
   bad.matrix = "P3_D65";
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad) && strstr(mmd_last_error(), "P3_D65"),
         "an unknown matrix refused naming it: %s", mmd_last_error());
   bad = sp;
   bad.width = YW + 2;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad), "a texture of another size than the surface's refused");
   bad = sp;
   bad.chroma_offset = YLUMA + 64;
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &td, &bad), "a chroma plane inside the luma plane refused");
   struct NmbTextureDescriptor t546 = td;
   t546.format = 546;
   bad = sp;
   bad.pixel_format = n13_cc("p420");
   CHECK(sbuf && !mmd_texture_new_iosurface(sbuf, &t546, &bad) && strstr(mmd_last_error(), "546"),
         "546 (packed codes) refused by name: %s", mmd_last_error());
   NmbTexture *ok = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
   CHECK(ok, "the same surface as 500: %s", mmd_last_error());
   const uint64_t lv[2] = {0, 1}, sl[2] = {0, 1};
   CHECK(ok && !mmd_texture_new_view(ok, 540, 2, lv, sl, true) && strstr(mmd_last_error(), "two-plane YCbCr"),
         "a view of 500 as 540 (codes) refused by name: %s", mmd_last_error());
   CHECK(ok && !mmd_texture_new_view(ok, 520, 2, lv, sl, false) && strstr(mmd_last_error(), "_sRGB twin"),
         "a view of 500 as 520 by levels and slices (not whole) refused by name: %s", mmd_last_error());
   CHECK(ok && !mmd_texture_new_view(ok, 115, 2, lv, sl, true), "a view of 500 as RGBA16Float refused");
   NmbTexture *same = ok ? mmd_texture_new_view(ok, 500, 2, lv, sl, true) : NULL;
   CHECK(same, "a view of 500 as 500: %s", mmd_last_error());
   mmd_texture_release(same);
   /* 13x7 4:2:0: no target (its chroma blocks do not tile) */
   NmbRenderPipeline *rp = n11_pipeline(&fr, 500);
   unsigned sub = 0;
   CHECK(ok && rp && !n11_pass(&fr, rp, ok, 0, 1, NULL, &sub) && strstr(mmd_last_error(), "rendering into"),
         "a pass into an odd-sized 4:2:0 texture refused by name: %s", mmd_last_error());
   mmd_texture_release(ok);
   struct NmbTextureDescriptor t520 = td;
   t520.format = 520;
   NmbTexture *srgb = sbuf ? mmd_texture_new_iosurface(sbuf, &t520, &sp) : NULL;
   CHECK(srgb && !n11_pass(&fr, rp, srgb, 0, 1, NULL, &sub) && strstr(mmd_last_error(), "rendering into"),
         "a pass into 520 (sRGB) refused by name; sampling it works: %s", mmd_last_error());
   mmd_texture_release(srgb);
   struct NmbTextureDescriptor t540 = td;
   t540.format = 540;
   NmbTexture *c540 = sbuf ? mmd_texture_new_iosurface(sbuf, &t540, &sp) : NULL;
   CHECK(c540 && !n11_pass(&fr, rp, c540, 0, 1, NULL, &sub) && strstr(mmd_last_error(), "rendering into"),
         "a pass into 540 (subsampled codes) refused by name: %s", mmd_last_error());
   mmd_texture_release(c540);
   mmd_render_pipeline_release(rp);
   mmd_buffer_release(sbuf);
   free(mem);
   n11_close(&fr);
}

/* The bridge's two more readings: a converted texture viewed whole as its _sRGB twin (another conversion over the
 * same planes: the view's texels are the sRGB reference, the texture's stay the linear one), and a texture over plane
 * 1 of an unpacked surface whose chroma is not halved vertically ('_RB4' as widget snapshots make it, '422v', '444f'):
 * plane 1's codes as luma, the chroma codes zero. Twins: the view does not read as the linear reference, plane 1 does
 * not read as plane 0 nor with neutral chroma. Refused by name: plane 1 of a 4:2:0 or packed surface, a plane-1
 * texture whose plane is not the surface's chroma plane, a pass into one. */
static void
test_ycbcr_twin_plane1(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   struct NmbTextureDescriptor ttd = {.type = 2, .format = 80, .width = 32, .height = 32, .levels = 1, .samples = 1};
   NmbTexture *target = mmd_texture_new(fr.dev, &ttd);
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, YMEM) == 0, "surface memory");
   const uint64_t lv[2] = {0, 1}, sl[2] = {0, 1};
   /* twins: 500 <-> 520, 507 <-> 527, video and full, BT.709 */
   static const unsigned pairs[][2] = {{0, 9}, {5, 14}, {9, 0}};
   for (unsigned pi = 0; pi < 3; pi++) {
      const struct n13_case *c = &n13_cases[pairs[pi][0]], *v = &n13_cases[pairs[pi][1]];
      const bool video = pi != 1;
      struct n13_planes p;
      n13_fill(c, &p, mem, 70 + pi);
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
      const struct NmbSurfacePlane sp = {.offset = YLUMA, .bytes_per_row = p.lpitch, .planar = true, .has_ycbcr = true,
                                         .pixel_format = n13_ostype(c, video), .width = YW, .height = YH,
                                         .chroma_offset = p.coff, .chroma_bytes_per_row = p.cpitch,
                                         .matrix = "ITU_R_709_2"};
      struct NmbTextureDescriptor td = {.type = 2, .format = c->format, .width = YW, .height = YH, .levels = 1,
                                        .samples = 1, .usage = 1};
      NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      NmbTexture *view = t ? mmd_texture_new_view(t, v->format, 2, lv, sl, true) : NULL;
      unsigned sub = 0;
      CHECK(view && n11_pass(&fr, rp, target, 2, 1, view, &sub) && n11_pass(&fr, rp, target, 2, 1, t, &sub),
            "format %llu viewed as %llu: made and both sampled: %s", (unsigned long long)c->format,
            (unsigned long long)v->format, mmd_last_error());
      struct NmbTextureDescriptor vd = {0};
      if (view)
         mmd_texture_describe(view, &vd);
      CHECK(vd.format == v->format && vd.width == YW && vd.height == YH, "the view describes as %llu %llux%llu",
            (unsigned long long)vd.format, (unsigned long long)vd.width, (unsigned long long)vd.height);
      void *vs = NULL, *ts = NULL;
      uint64_t g = 0, vp = 0, tp = 0;
      struct mm_xr_stats st = {0};
      if (view)
         mm_objects_texture_xr(view, &vs, &g, &vp, &st);
      if (t)
         mm_objects_texture_xr(t, &ts, &g, &tp, &st);
      unsigned good_v = 0, good_t = 0, twin = 0, n = 0;
      for (unsigned y = 0; vs && ts && y < YH; y++)
         for (unsigned x = 0; x < YW; x++) {
            const unsigned Cb = n13_chroma(c, &p, p.cb, x, y), Cr = n13_chroma(c, &p, p.cr, x, y);
            double ref_v[3], ref_t[3];
            n13_ref(v->out, c->bits, video, 1, p.luma[y][x], Cb, Cr, ref_v);
            n13_ref(c->out, c->bits, video, 1, p.luma[y][x], Cb, Cr, ref_t);
            const uint16_t *pv = (const uint16_t *)((const uint8_t *)vs + y * vp) + x * 4,
                           *pt = (const uint16_t *)((const uint8_t *)ts + y * tp) + x * 4;
            good_v += n13_fits(pv, ref_v, false, v->out == 1 ? 0.0045 : 3.0 / 2048);
            good_t += n13_fits(pt, ref_t, false, c->out == 1 ? 0.0045 : 3.0 / 2048);
            const bool differ = !n13_fits(pv, ref_t, false, 0.01) || !n13_fits(pt, ref_v, false, 0.01);
            twin += !differ; /* the mutation: the view read as the texture's own conversion */
            n++;
         }
      CHECK(n && good_v == n && good_t == n, "%llu as %llu: the view %u of %u, the texture %u of %u as their references",
            (unsigned long long)c->format, (unsigned long long)v->format, good_v, n, good_t, n);
      CHECK(twin < n / 2, "%llu as %llu twin: the view is not the texture's conversion (%u of %u alike)",
            (unsigned long long)c->format, (unsigned long long)v->format, twin, n);
      mmd_texture_release(t); /* the view holds it */
      CHECK(view && n11_pass(&fr, rp, target, 2, 1, view, &sub), "the view sampled after its texture's release: %s",
            mmd_last_error());
      mmd_texture_release(view);
      mmd_buffer_release(sbuf);
   }
   /* plane 1: 542 over '_RB4' (codes), 503 over '444v' and 500 over '422f' (converted) */
   static const struct {
      unsigned ci;
      const char *os;
      bool video;
      unsigned ssub; /* the surface's subsampling: 1 4:2:2, 2 4:4:4 */
   } p1[] = {{20, "_RB4", false, 2}, {2, "444v", true, 2}, {0, "422f", false, 1}};
   for (unsigned k = 0; k < 3; k++) {
      const struct n13_case *c = &n13_cases[p1[k].ci];
      struct n13_case sc = *c;
      sc.sub = p1[k].ssub;
      struct n13_planes p;
      n13_fill(&sc, &p, mem, 90 + k);
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
      const struct NmbSurfacePlane sp = {.offset = p.coff, .bytes_per_row = p.cpitch, .planar = true,
                                         .has_ycbcr = true, .pixel_format = n13_cc(p1[k].os), .plane = 1,
                                         .width = YW, .height = YH, .chroma_offset = p.coff,
                                         .chroma_bytes_per_row = p.cpitch, .matrix = "ITU_R_2020"};
      struct NmbTextureDescriptor td = {.type = 2, .format = c->format, .width = YW, .height = YH, .levels = 1,
                                        .samples = 1, .usage = 5};
      NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      unsigned sub = 0;
      CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub), "format %llu over plane 1 of '%s': made and sampled: %s",
            (unsigned long long)c->format, p1[k].os, mmd_last_error());
      struct mm_range r[2];
      CHECK(t && mm_objects_texture_xr_ranges(t, r) == 1 && r[0].gpu && r[0].size == p.cpitch * (YH - 1) + p.cpitch,
            "format %llu over plane 1: one cache range, plane 1's rows", (unsigned long long)c->format);
      void *ts = NULL;
      uint64_t g = 0, tp = 0;
      struct mm_xr_stats st = {0};
      if (t)
         mm_objects_texture_xr(t, &ts, &g, &tp, &st);
      unsigned good = 0, as_plane0 = 0, neutral = 0, n = 0;
      const unsigned mid = 1u << (c->bits - 1);
      for (unsigned y = 0; ts && y < YH; y++)
         for (unsigned x = 0; x < YW; x++) {
            /* plane 1's x-th code of row y: Cb/Cr interleaved */
            const unsigned code = (x & 1) ? p.cr[y][x / 2] : p.cb[y][x / 2];
            double ref[3], alt[3], neu[3];
            n13_ref(c->out, c->bits, p1[k].video, 2, code, 0, 0, ref);
            n13_ref(c->out, c->bits, p1[k].video, 2, p.luma[y][x], 0, 0, alt);
            n13_ref(c->out, c->bits, p1[k].video, 2, code, mid, mid, neu);
            const uint16_t *px = (const uint16_t *)((const uint8_t *)ts + y * tp) + x * 4;
            const double tol = c->out == 2 ? 0.0006 : 3.0 / 2048;
            good += n13_fits(px, ref, false, tol);
            as_plane0 += n13_fits(px, alt, false, tol);
            neutral += n13_fits(px, neu, false, tol);
            n++;
         }
      CHECK(n && good == n, "format %llu over plane 1 of '%s': %u of %u texels plane 1's codes as luma, chroma zero",
            (unsigned long long)c->format, p1[k].os, good, n);
      CHECK(as_plane0 < n / 2 && neutral < n / 2, "format %llu over plane 1 twins: not plane 0 (%u), not neutral "
            "chroma (%u)", (unsigned long long)c->format, as_plane0, neutral);
      NmbRenderPipeline *tp1 = n11_pipeline(&fr, c->format);
      CHECK(t && tp1 && !n11_pass(&fr, tp1, t, 0, 1, NULL, &sub) && strstr(mmd_last_error(), "plane 1"),
            "a pass into a plane-1 texture refused by name: %s", mmd_last_error());
      mmd_render_pipeline_release(tp1);
      if (k == 0) {
         struct NmbSurfacePlane bad = sp;
         bad.offset = p.coff + p.cpitch;
         CHECK(!mmd_texture_new_iosurface(sbuf, &td, &bad), "a plane-1 texture not at the chroma plane refused");
         bad = sp;
         bad.pixel_format = n13_cc("420f");
         struct NmbTextureDescriptor t500 = td;
         t500.format = 500;
         CHECK(!mmd_texture_new_iosurface(sbuf, &t500, &bad) && strstr(mmd_last_error(), "plane 1"),
               "plane 1 of a 4:2:0 surface refused by name: %s", mmd_last_error());
         bad.pixel_format = n13_cc("pf22");
         struct NmbTextureDescriptor t509 = td;
         t509.format = 509;
         CHECK(!mmd_texture_new_iosurface(sbuf, &t509, &bad) && strstr(mmd_last_error(), "plane 1"),
               "plane 1 of a packed surface refused by name: %s", mmd_last_error());
      }
      mmd_texture_release(t);
      mmd_buffer_release(sbuf);
   }
   mmd_render_pipeline_release(rp);
   mmd_texture_release(target);
   free(mem);
   n11_close(&fr);
}

/* A store writes only the rows that changed (N13): a pass that changes one texel row of a 4:4:4 target writes one luma
 * and one chroma row, in one cache range each, and leaves every other byte of the planes as it was; the twin -- the
 * mirror forgotten by a pass that does not store -- writes every row again. A 4:2:0 target's one changed row writes it
 * and the chroma row it shares. */
static void
test_ycbcr_changed_rows(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   uint8_t *mem = NULL;
   CHECK(posix_memalign((void **)&mem, 16384, YMEM) == 0, "surface memory");
   static const unsigned which[] = {20, 0}; /* 542 over '_RB4', 500 over '420v' */
   for (unsigned wi = 0; wi < 2; wi++) {
      const struct n13_case *c = &n13_cases[which[wi]];
      const unsigned w = wi ? 12 : YW, h = wi ? 6 : YH;
      struct n13_planes p;
      n13_fill(c, &p, mem, 110 + wi);
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, YMEM, 0);
      const struct NmbSurfacePlane sp = {.offset = YLUMA, .bytes_per_row = p.lpitch, .planar = true, .has_ycbcr = true,
                                         .pixel_format = n13_cc(wi ? "420v" : "_RB4"), .width = w, .height = h,
                                         .chroma_offset = p.coff, .chroma_bytes_per_row = p.cpitch};
      struct NmbTextureDescriptor td = {.type = 2, .format = c->format, .width = w, .height = h, .levels = 1,
                                        .samples = 1, .usage = 5};
      NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      NmbRenderPipeline *rp = n11_pipeline(&fr, c->format);
      void *shadow = NULL;
      uint64_t g = 0, spitch = 0;
      struct mm_xr_stats s0 = {0}, s1 = {0}, s2 = {0}, s3 = {0};
      if (t)
         mm_objects_texture_xr(t, &shadow, &g, &spitch, &s0);
      for (unsigned y = 0; shadow && y < h; y++)
         for (unsigned x = 0; x < w; x++) {
            uint16_t *px = (uint16_t *)((uint8_t *)shadow + y * spitch) + x * 4;
            for (unsigned k = 0; k < 3; k++)
               px[k] = n13_half_of((n13_rand() % 1025) / 1024.0f);
            px[3] = 0x3c00;
         }
      unsigned sub = 0;
      CHECK(t && rp && n11_pass(&fr, rp, t, 1 /* load */, 1, NULL, &sub), "format %llu: a first store: %s",
            (unsigned long long)c->format, mmd_last_error());
      if (t)
         mm_objects_texture_xr(t, &shadow, &g, &spitch, &s1);
      /* the load converted every row into the shadow over what was set: set it again, then one row changes */
      uint8_t before[YMEM];
      memcpy(before, mem, YMEM);
      CHECK(t && n11_pass(&fr, rp, t, 1, 1, NULL, &sub), "format %llu: a pass that changes nothing: %s",
            (unsigned long long)c->format, mmd_last_error());
      if (t)
         mm_objects_texture_xr(t, &shadow, &g, &spitch, &s2);
      CHECK(s2.rows_stored == s1.rows_stored && s2.store_ranges == s1.store_ranges && !memcmp(before, mem, YMEM),
            "format %llu: a store of the planes' own rows writes none (%llu rows)", (unsigned long long)c->format,
            (unsigned long long)(s2.rows_stored - s1.rows_stored));
      const unsigned row = 3;
      for (unsigned x = 0; shadow && x < w; x++) {
         uint16_t *px = (uint16_t *)((uint8_t *)shadow + row * spitch) + x * 4;
         px[0] = px[1] = px[2] = n13_half_of(x & 1 ? 1.0f : 0.0f);
      }
      /* the shadow as the tile buffer leaves it: a pass that neither loads nor clears it (don't care) and stores */
      CHECK(t && n11_pass(&fr, rp, t, 0, 1, NULL, &sub), "format %llu: a pass changing row %u: %s",
            (unsigned long long)c->format, row, mmd_last_error());
      if (t)
         mm_objects_texture_xr(t, &shadow, &g, &spitch, &s3);
      const unsigned crow = wi ? row / 2 : row;
      unsigned outside = 0, inside = 0;
      for (uint64_t i = 0; i < YMEM; i++) {
         const bool lrow = i >= YLUMA + row * p.lpitch && i < YLUMA + (row + 1) * p.lpitch;
         const bool crw = i >= p.coff + crow * p.cpitch && i < p.coff + (crow + 1) * p.cpitch;
         if (mem[i] != before[i])
            *(lrow || crw ? &inside : &outside) += 1;
      }
      CHECK(s3.rows_stored - s2.rows_stored == 2 && s3.store_ranges - s2.store_ranges == 2 && inside && !outside,
            "format %llu: one changed row writes its luma row and chroma row %u (%llu rows, %llu ranges; %u bytes "
            "changed in them, %u elsewhere)", (unsigned long long)c->format, crow,
            (unsigned long long)(s3.rows_stored - s2.rows_stored),
            (unsigned long long)(s3.store_ranges - s2.store_ranges), inside, outside);
      /* twin: a pass that discards forgets the mirror; the next store writes every row */
      CHECK(t && n11_pass(&fr, rp, t, 1, 0 /* don't care */, NULL, &sub) && n11_pass(&fr, rp, t, 0, 1, NULL, &sub),
            "format %llu: a discarding pass, then a storing one: %s", (unsigned long long)c->format, mmd_last_error());
      struct mm_xr_stats s4 = {0};
      if (t)
         mm_objects_texture_xr(t, &shadow, &g, &spitch, &s4);
      const uint64_t all = h + (wi ? h / 2 : h);
      CHECK(s4.rows_stored - s3.rows_stored == all && s4.store_ranges - s3.store_ranges == 2,
            "format %llu twin: after a discard every row is written again (%llu of %llu, %llu ranges)",
            (unsigned long long)c->format, (unsigned long long)(s4.rows_stored - s3.rows_stored),
            (unsigned long long)all, (unsigned long long)(s4.store_ranges - s3.store_ranges));
      mmd_render_pipeline_release(rp);
      mmd_texture_release(t);
      mmd_buffer_release(sbuf);
   }
   free(mem);
   n11_close(&fr);
}

/* N13: a texture made from recycled memory (PR 529's cache: a released texture's bytes) reads zeroes, as a new kernel
 * buffer does -- zeroed before its first use that reads any of a level, and not at all when the first use writes the
 * whole level (a pass that does not load it and stores it whole, a full replace). The fake GPU does not render, so a
 * level a pass "overwrote" still holds the old bytes: that is the twin, the proof that nothing was zeroed there. */
static void
test_recycled_zero(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   NmbRenderPipeline *rp = n11_pipeline(&fr, 80);
   struct NmbTextureDescriptor td = {.type = 2, .format = 80, .width = 64, .height = 64, .levels = 1, .samples = 1,
                                     .usage = 5};
   struct NmbTextureDescriptor ttd = td;
   ttd.width = ttd.height = 16;
   NmbTexture *target = mmd_texture_new(fr.dev, &ttd);
   static uint8_t px[64 * 64 * 4], got[64 * 64 * 4];
   const uint64_t whole[6] = {0, 0, 0, 64, 64, 1};
   uint64_t z0[3], z1[3];
   unsigned sub = 0;
   /* a: filled, released, made again: sampled first -> zeroed */
   memset(px, 0xa5, sizeof(px));
   NmbTexture *t = mmd_texture_new(fr.dev, &td);
   CHECK(t && mmd_texture_replace(t, whole, 0, 0, px, 256, 0, sizeof(px)), "a texture filled");
   mmd_texture_release(t);
   mm_objects_texture_zero_stats(fr.dev, &z0[0], &z0[1], &z0[2]);
   t = mmd_texture_new(fr.dev, &td);
   CHECK(t && n11_pass(&fr, rp, target, 2, 1, t, &sub), "the recycled texture sampled: %s", mmd_last_error());
   mm_objects_texture_zero_stats(fr.dev, &z1[0], &z1[1], &z1[2]);
   memset(got, 0x77, sizeof(got));
   bool zero = t && mmd_texture_get_bytes(t, got, 256, 0, sizeof(got), whole, 0, 0);
   for (size_t i = 0; i < sizeof(got); i++)
      zero = zero && got[i] == 0;
   CHECK(z1[0] - z0[0] == 1 && z1[1] - z0[1] >= sizeof(px) && zero,
         "recycled memory sampled first is zeroed (%llu textures, %llu bytes; reads zero: %d)",
         (unsigned long long)(z1[0] - z0[0]), (unsigned long long)(z1[1] - z0[1]), zero);
   /* b (twin): filled, released, made again; first a pass that clears and stores it whole -> nothing zeroed */
   memset(px, 0x5a, sizeof(px));
   CHECK(t && mmd_texture_replace(t, whole, 0, 0, px, 256, 0, sizeof(px)), "filled again");
   mmd_texture_release(t);
   mm_objects_texture_zero_stats(fr.dev, &z0[0], &z0[1], &z0[2]);
   t = mmd_texture_new(fr.dev, &td);
   CHECK(t && n11_pass(&fr, rp, t, 2 /* clear */, 1, NULL, &sub) && n11_pass(&fr, rp, target, 2, 1, t, &sub),
         "the recycled texture cleared whole, then sampled: %s", mmd_last_error());
   mm_objects_texture_zero_stats(fr.dev, &z1[0], &z1[1], &z1[2]);
   CHECK(t && mmd_texture_get_bytes(t, got, 256, 0, sizeof(got), whole, 0, 0) && got[0] == 0x5a &&
            z1[0] == z0[0] && z1[2] - z0[2] == 1,
         "twin: a first pass that stores it whole zeroes nothing (%llu zeroed, %llu overwritten; old byte %02x left for "
         "the GPU to write)", (unsigned long long)(z1[0] - z0[0]), (unsigned long long)(z1[2] - z0[2]), got[0]);
   /* c: a partial replace first zeroes the rest */
   mmd_texture_release(t);
   t = mmd_texture_new(fr.dev, &td);
   memset(px, 0x11, 8 * 8 * 4);
   const uint64_t part[6] = {0, 0, 0, 8, 8, 1};
   CHECK(t && mmd_texture_replace(t, part, 0, 0, px, 32, 0, 8 * 8 * 4) &&
            mmd_texture_get_bytes(t, got, 256, 0, sizeof(got), whole, 0, 0) && got[0] == 0x11 && got[8 * 4] == 0 &&
            got[63 * 256 + 255] == 0,
         "a partial replace of recycled memory: its texels and zeroes elsewhere (%02x %02x %02x)", got[0], got[32],
         got[63 * 256 + 255]);
   mmd_texture_release(t);
   /* d: three levels, each filled; made again: level 0 stored whole, level 1 sampled -> level 1 alone zeroed */
   struct NmbTextureDescriptor md = td;
   md.levels = 3;
   t = mmd_texture_new(fr.dev, &md);
   memset(px, 0x33, sizeof(px));
   for (unsigned l = 0; t && l < 3; l++) {
      const uint64_t r[6] = {0, 0, 0, 64 >> l, 64 >> l, 1};
      CHECK(mmd_texture_replace(t, r, l, 0, px, (64 >> l) * 4, 0, sizeof(px)), "level %u filled", l);
   }
   mmd_texture_release(t);
   mm_objects_texture_zero_stats(fr.dev, &z0[0], &z0[1], &z0[2]);
   t = mmd_texture_new(fr.dev, &md);
   const uint64_t lv[2] = {1, 1}, sl[2] = {0, 1};
   NmbTexture *l1 = t ? mmd_texture_new_view(t, 80, 2, lv, sl, false) : NULL;
   CHECK(t && l1 && n11_pass(&fr, rp, t, 0, 1, NULL, &sub) && n11_pass(&fr, rp, target, 2, 1, l1, &sub),
         "level 0 stored, level 1 sampled: %s", mmd_last_error());
   mm_objects_texture_zero_stats(fr.dev, &z1[0], &z1[1], &z1[2]);
   const uint64_t r1[6] = {0, 0, 0, 32, 32, 1}, r2[6] = {0, 0, 0, 16, 16, 1};
   bool l1zero = t && mmd_texture_get_bytes(t, got, 128, 0, sizeof(got), r1, 1, 0);
   for (size_t i = 0; i < 32 * 128; i++)
      l1zero = l1zero && got[i] == 0;
   const bool l0old = t && mmd_texture_get_bytes(t, got, 256, 0, sizeof(got), whole, 0, 0) && got[0] == 0x33;
   CHECK(z1[0] - z0[0] == 1 && z1[1] - z0[1] == 32 * 128 && z1[2] - z0[2] == 1 && l1zero && l0old,
         "levels: level 1 alone zeroed (%llu bytes), level 0 overwritten by its pass (old bytes kept: %d)",
         (unsigned long long)(z1[1] - z0[1]), l0old);
   uint64_t z2[3];
   bool l2zero = t && mmd_texture_get_bytes(t, got, 64, 0, sizeof(got), r2, 2, 0) && got[0] == 0 && got[16 * 64 - 1] == 0;
   mm_objects_texture_zero_stats(fr.dev, &z2[0], &z2[1], &z2[2]);
   CHECK(l2zero && z2[1] - z1[1] == 16 * 64, "level 2 zeroed at its own first read (%llu bytes)",
         (unsigned long long)(z2[1] - z1[1]));
   mmd_texture_release(l1);
   mmd_texture_release(t);
   mmd_texture_release(target);
   mmd_render_pipeline_release(rp);
   n11_close(&fr);
}

/* the test's own sRGB decode (not the driver's) */
static float
n13_srgb_lin(float s)
{
   return s <= 0.04045f ? s / 12.92f : powf((s + 0.055f) / 1.055f, 2.4f);
}

/* R10Unorm_X6 / RG10Unorm_X12 (576-579) over an IOSurface: a 10-bit code in bits 6-15 of each 16-bit word, read as
 * code / 1023 (577 sRGB-decoded; 579 read as 578, the bridge's measurement of Metal), the low 6 bits unread; a store
 * writes round(v * 1023) of v clamped to [0, 1], the low 6 bits zero. Twins: code / 1024 is not what is read, and the
 * low bits are not kept. */
static void
test_x6_formats(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   enum { XW = 33, XH = 32, XP = 192 }; /* 33 * 4 = 132 bytes a row of RG10Unorm_X12 */
   static const uint64_t fmts[] = {576, 577, 578, 579};
   for (unsigned fi = 0; fi < 4; fi++) {
      const uint64_t fmt = fmts[fi];
      const unsigned bpp = fmt >= 578 ? 4 : 2, nch = bpp / 2;
      const bool srgb = fmt == 577;
      uint8_t *mem = NULL;
      if (posix_memalign((void **)&mem, 16384, 16384))
         mem = NULL;
      CHECK(mem, "surface memory");
      if (!mem)
         break;
      memset(mem, 0xa5, 16384);
      /* every code 0..1023 among the pixels' channels, with the low 6 bits set to junk */
      for (unsigned y = 0; y < XH; y++)
         for (unsigned x = 0; x < XW; x++)
            for (unsigned k = 0; k < nch; k++) {
               const uint16_t w = (uint16_t)((((y * XW + x) * nch + k) % 1024) << 6 | 0x2a);
               memcpy(mem + y * XP + x * bpp + k * 2, &w, 2);
            }
      uint8_t orig[XP * XH];
      memcpy(orig, mem, sizeof(orig));
      NmbBuffer *sbuf = mmd_buffer_new_no_copy(fr.dev, mem, 16384, 0);
      struct NmbTextureDescriptor td = {.type = 2, .format = fmt, .width = XW, .height = XH, .levels = 1,
                                        .samples = 1, .usage = 5};
      const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = XP,
                                         .pixel_format = bpp == 2 ? 0x4c303130u /* 'L010' */ : 0x32433130u};
      NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
      NmbRenderPipeline *rp = n11_pipeline(&fr, fmt);
      CHECK(t && rp, "format %llu over an IOSurface, and a pipeline for it: %s", (unsigned long long)fmt,
            mmd_last_error());
      void *shadow = NULL;
      uint64_t sgpu = 0, spitch = 0;
      struct mm_xr_stats st = {0};
      unsigned sub = 0;
      /* a pass that loads it (and does not store): the shadow holds the decoded codes */
      CHECK(t && n11_pass(&fr, rp, t, 1, 0, NULL, &sub), "%llu: a loading pass: %s", (unsigned long long)fmt,
            mmd_last_error());
      if (t)
         mm_objects_texture_xr(t, &shadow, &sgpu, &spitch, &st);
      unsigned good = 0, twin = 0;
      for (unsigned y = 0; shadow && y < XH; y++)
         for (unsigned x = 0; x < XW; x++) {
            const uint16_t *px = (const uint16_t *)((const uint8_t *)shadow + y * spitch) + x * 4;
            bool ok = px[2] == 0 && px[3] == 0x3c00 && (nch == 2 || px[1] == 0), tw = true;
            for (unsigned k = 0; k < nch; k++) {
               const unsigned c = ((y * XW + x) * nch + k) % 1024;
               const float v = (float)c / 1023.0f;
               ok &= n11_half_is(px[k], srgb ? n13_srgb_lin(v) : v);
               const float w = (float)c / 1024.0f;
               tw &= n11_half_is(px[k], srgb ? n13_srgb_lin(w) : w);
            }
            good += ok;
            twin += tw;
         }
      CHECK(good == XW * XH, "%llu: the shadow holds code / 1023%s, absent channels 0, alpha 1: %u of %u",
            (unsigned long long)fmt, srgb ? " sRGB-decoded" : "", good, XW * XH);
      CHECK(twin < XW * XH / 2, "%llu twin: not code / 1024 (%u of %u)", (unsigned long long)fmt, twin, XW * XH);
      CHECK(!memcmp(orig, mem, sizeof(orig)), "%llu: a pass that does not store leaves the surface alone",
            (unsigned long long)fmt);
      /* load and store: every code round-trips, the low 6 bits written zero (twin: the junk is not kept) */
      CHECK(t && n11_pass(&fr, rp, t, 1, 1, NULL, &sub), "%llu: a loading and storing pass", (unsigned long long)fmt);
      unsigned rt = 0, junk = 0, pad = 0;
      for (unsigned y = 0; y < XH; y++) {
         for (unsigned x = 0; x < XW; x++)
            for (unsigned k = 0; k < nch; k++) {
               uint16_t w;
               memcpy(&w, mem + y * XP + x * bpp + k * 2, 2);
               rt += w == (uint16_t)((((y * XW + x) * nch + k) % 1024) << 6);
               junk += (w & 63) == 0x2a;
            }
         for (unsigned b = XW * bpp; b < XP; b++)
            pad += mem[y * XP + b] == 0xa5;
      }
      CHECK(rt == XW * XH * nch && junk == 0, "%llu: every code round-trips, the low bits zero: %u of %u (%u junk)",
            (unsigned long long)fmt, rt, XW * XH * nch, junk);
      CHECK(pad == (XP - XW * bpp) * XH, "%llu: the rows' padding is untouched", (unsigned long long)fmt);
      /* a store of what the GPU wrote: values in and out of [0, 1] clamp */
      static const uint16_t hv[] = {0x0000, 0x3c00, 0x3800 /* 0.5 */, 0xb800 /* -0.5 */, 0x4000 /* 2 */,
                                    0x7e00 /* NaN */, 0x3400 /* 0.25 */};
      static const unsigned want_lin[] = {0, 1023, 512, 0, 1023, 0, 256}, want_srgb[] = {0, 1023, 752, 0, 1023, 0,
                                                                                        549};
      for (unsigned y = 0; shadow && y < XH; y++)
         for (unsigned x = 0; x < XW; x++) {
            uint16_t *px = (uint16_t *)((uint8_t *)shadow + y * spitch) + x * 4;
            px[0] = hv[(x + y) % 7];
            px[1] = hv[(x + y + 3) % 7];
         }
      CHECK(t && n11_pass(&fr, rp, t, 0, 1, NULL, &sub), "%llu: a storing pass", (unsigned long long)fmt);
      unsigned sv = 0;
      for (unsigned y = 0; y < XH; y++)
         for (unsigned x = 0; x < XW; x++)
            for (unsigned k = 0; k < nch; k++) {
               uint16_t w;
               memcpy(&w, mem + y * XP + x * bpp + k * 2, 2);
               const unsigned i = (x + y + 3 * k) % 7;
               sv += w == (uint16_t)((srgb ? want_srgb[i] : want_lin[i]) << 6);
            }
      CHECK(sv == XW * XH * nch, "%llu: a store writes round(v * 1023)%s of v clamped to [0, 1], a NaN 0: %u of %u",
            (unsigned long long)fmt, srgb ? " sRGB-encoded" : "", sv, XW * XH * nch);
      mmd_render_pipeline_release(rp);
      mmd_texture_release(t);
      mmd_buffer_release(sbuf);
      free(mem);
   }
   /* a texture of the format without memory: refused by name, as Metal refuses it */
   struct NmbTextureDescriptor td = {.type = 2, .format = 576, .width = 8, .height = 8, .levels = 1, .samples = 1,
                                     .usage = 5};
   NmbTexture *t = mmd_texture_new(fr.dev, &td);
   CHECK(!t && strstr(mmd_last_error(), "576"), "576 without memory is refused by name: %s", mmd_last_error());
   mmd_texture_release(t);
   n11_close(&fr);
}

/* N13 item 6: every pixel format metal2vulkan makes a texture of over an IOSurface plane (its make_texture_over: any
 * format with a byte layout of its own, whatever the OSType; the extended-range formats; the bfloat formats), made by
 * mali-metal over a plain surface plane, and each that Metal renders to rendered to and stored by a pass. (The two-
 * plane YCbCr and 'b3a8' formats are tested above, over their planes.) Twins: a format neither accepts, refused by
 * name; and the not-renderable RGB9E5Float refused as a pass's target. */
static void
test_iosurface_format_audit(void)
{
   struct n11_frame fr;
   if (!n11_open(&fr)) {
      CHECK(false, "the frame: %s", mmd_last_error());
      n11_close(&fr);
      return;
   }
   static const uint16_t fmts[] = {
      1, 10, 11, 12, 13, 14, 20, 22, 23, 24, 25, 30, 31, 32, 33, 34, 40, 42, 43, 53, 54, 55, 60, 62, 63, 64,
      65, 70, 71, 72, 73, 74, 80, 81, 84, 85, 90, 91, 92, 93, 94, 103, 104, 105, 110, 112, 113, 114, 115,
      123, 124, 125, 300, 301, 302, 303, 304, 313, 314, 315, 323, 324, 325, 552, 553, 554, 555, 576, 577, 578, 579};
   const unsigned n = sizeof(fmts) / sizeof(fmts[0]);
   uint8_t *mem = NULL;
   if (posix_memalign((void **)&mem, 16384, 16384))
      mem = NULL;
   NmbBuffer *sbuf = mem ? mmd_buffer_new_no_copy(fr.dev, mem, 16384, 0) : NULL;
   unsigned made = 0, rendered = 0;
   char failed[512] = "";
   for (unsigned i = 0; sbuf && i < n; i++) {
      memset(mem, 0, 16384);
      struct NmbTextureDescriptor td = {.type = 2, .format = fmts[i], .width = 16, .height = 8, .levels = 1,
                                        .samples = 1, .usage = 5};
      const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = 256, .pixel_format = 0x42475241 /* 'BGRA' */};
      NmbTexture *t = mmd_texture_new_iosurface(sbuf, &td, &sp);
      unsigned sub = 0;
      if (t)
         made++;
      else
         snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), " %u(make: %.60s)", fmts[i],
                  mmd_last_error());
      /* v9 renders RGB9E5Float too */
      const bool sampled_only = (PAN_ARCH < 9 && fmts[i] == 93) || fmts[i] == 302;
      if (t && !sampled_only) {
         if (n11_pass(&fr, NULL, t, 1, 1, NULL, &sub))
            rendered++;
         else
            snprintf(failed + strlen(failed), sizeof(failed) - strlen(failed), " %u(pass: %.60s)", fmts[i],
                     mmd_last_error());
      }
      if (t && sampled_only)
         CHECK(!n11_pass(&fr, NULL, t, 1, 1, NULL, &sub) && strstr(mmd_last_error(), "rendering into"),
               "%u is sampled, not rendered to, by name (RGB9E5Float: Metal does not render it either; RGBX8Snorm: "
               "a known gap, its image is RGBX8_SNORM, which v6's tile buffer has not): %s", fmts[i], mmd_last_error());
      mmd_texture_release(t);
   }
   CHECK(made == n && rendered == n - (PAN_ARCH < 9 ? 2 : 1), "every format the bridge accepts over an IOSurface plane: %u of %u made, %u "
         "of %u rendered and stored:%s", made, n, rendered, n - 2, failed);
   /* the known gaps, refused by name (docs/ios27/NATIVE-METAL.md, N13 item 6), so that a change shows: the bfloat
    * formats (the bridge holds them raw; no texture of them here), the depth formats over a surface plane, and the
    * 4:2:2 one-plane GBGR422/BGRG422 (240, 241) over a '2vuy'/'yuvs' surface. Core Animation's logs show none. */
   static const uint16_t gaps[] = {26, 66, 116, 250, 252, 260, 240, 241};
   unsigned named = 0;
   for (unsigned i = 0; sbuf && i < sizeof(gaps) / sizeof(gaps[0]); i++) {
      struct NmbTextureDescriptor gd = {.type = 2, .format = gaps[i], .width = 16, .height = 8, .levels = 1,
                                        .samples = 1, .usage = 1};
      const struct NmbSurfacePlane gp = {.offset = 0, .bytes_per_row = 256, .pixel_format = 0x42475241};
      NmbTexture *g = mmd_texture_new_iosurface(sbuf, &gd, &gp);
      char num[8];
      snprintf(num, sizeof(num), "%u", gaps[i]);
      named += !g && strstr(mmd_last_error(), num);
      mmd_texture_release(g);
   }
   CHECK(named == sizeof(gaps) / sizeof(gaps[0]), "the known gaps are refused by name: %u of %zu", named,
         sizeof(gaps) / sizeof(gaps[0]));
   /* twin: ASTC 4x4 (186) over a plain surface, refused by name */
   struct NmbTextureDescriptor td = {.type = 2, .format = 186, .width = 16, .height = 8, .levels = 1, .samples = 1,
                                     .usage = 1};
   const struct NmbSurfacePlane sp = {.offset = 0, .bytes_per_row = 256, .pixel_format = 0x42475241};
   NmbTexture *t = sbuf ? mmd_texture_new_iosurface(sbuf, &td, &sp) : NULL;
   CHECK(!t && strstr(mmd_last_error(), "186"), "twin: a compressed format over a surface is refused by name: %s",
         mmd_last_error());
   mmd_texture_release(t);
   mmd_buffer_release(sbuf);
   free(mem);
   n11_close(&fr);
}

void
mm_test_n13_ycbcr(void)
{
   test_x6_formats();
   test_iosurface_format_audit();
   test_recycled_zero();
   test_ycbcr_sample();
   test_ycbcr_rows();
   test_ycbcr_store();
   test_ycbcr_refusals();
   test_ycbcr_twin_plane1();
   test_ycbcr_changed_rows();
}
