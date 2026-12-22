/* SPDX-License-Identifier: MIT */
/*
 * AFBC (PR 533), on by default: a GPU-only private 2D render target of one level is AFBC 16x16 sparse (YTR for RGB) on
 * Bifrost v6 unless MM_AFBC=0. The checks, on the fake GPU:
 *   - on by default (MM_AFBC unset or empty) and with MM_AFBC=1; MM_AFBC=0 is off and stays linear;
 *   - on: a private render target is AFBC and counted; never AFBC: more than one level (mipmaps are made on the CPU),
 *     ShaderWrite or PixelFormatView usage, shared storage, a held format (XR, held as RGBA16Float), a texture over a
 *     buffer (an IOSurface's), a size under 16;
 *   - a clear and a load pass of an AFBC target run and decode clean (pandecode reads its AFBC descriptors);
 *   - a CPU blit with an AFBC texture the GPU has not used demotes it to linear in place (counted) and its bytes are
 *     right; one with an AFBC texture the GPU has used (an attachment, a binding) is refused by name and counted;
 *   - a view of an AFBC texture as another format is refused (Bifrost v6 cannot reinterpret AFBC);
 *   - MM_AFBC_ZERO (GPU fault 1215, on by default): an AFBC texture made over a recycled BO full of old bytes has its
 *     header block zeroed (counted, bytes too); MM_AFBC_ZERO=0 leaves the old bytes (the behaviour before); the twin
 *     (mm_afbc_zero_mutation 1: nothing written) is caught.
 */
#include <stdlib.h>
#include <string.h>

#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"

static NmbTexture *
af_texture(NmbDevice *dev, uint64_t format, uint64_t w, uint64_t h, uint64_t levels, uint64_t usage, uint64_t storage)
{
   const struct NmbTextureDescriptor td = {.type = 2, .format = format, .width = w, .height = h, .depth = 1,
                                           .levels = levels, .samples = 1, .array_length = 1, .usage = usage,
                                           .options = storage << 4};
   return mmd_texture_new(dev, &td);
}

/* one pass on T: cleared (load 2) or loaded (load 1), stored; true when it ran and every submit decoded clean */
static bool
af_pass(NmbDevice *dev, NmbQueue *q, NmbTexture *t, unsigned w, unsigned h, unsigned load)
{
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   const unsigned subs = f->nr_submits;
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   struct NmbRenderPassDescriptor rp = {.width = w, .height = h};
   rp.colors[0] = (struct NmbPassAttachment){.texture = t, .load = load, .store = 1,
                                             .clear = {0.25, 0.5, 0.75, 1.0}};
   NmbEncoder *e = cb ? mmd_render_encoder_new(cb, &rp) : NULL;
   bool ok = e && mmd_encoder_end(e) && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
   ok = ok && f->nr_submits > subs;
   for (unsigned i = subs; ok && i < f->nr_submits; i++) {
      const struct mm_fake_submit *sub = &f->submits[i % MM_FAKE_MAX_SUBMITS];
      char *text = NULL;
      bool v = !sub->vtc_jc || mm_test_decode(f, sub->vtc_jc, &text);
      free(text);
      text = NULL;
      bool g = !sub->frag_jc || mm_test_decode(f, sub->frag_jc, &text);
      CHECK(v && g, "afbc: pass (load %u) submit %u decodes clean:\n%s", load, i - subs, text ? text : "");
      free(text);
      ok = ok && v && g;
   }
   if (cb)
      mmd_command_buffer_release(cb);
   return ok;
}

static bool
af_blit_in(NmbQueue *q, NmbBuffer *src, NmbTexture *t, uint64_t w, uint64_t h)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = cb ? mmd_blit_encoder_new(cb) : NULL;
   const uint64_t o[3] = {0, 0, 0}, s[3] = {w, h, 1};
   bool ok = e && mmd_blit_buffer_to_texture(e, src, 0, w * 4, w * h * 4, s, t, 0, 0, o);
   if (e)
      mmd_encoder_end(e);
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
   if (cb)
      mmd_command_buffer_release(cb);
   return ok;
}

static bool
af_blit_out(NmbQueue *q, NmbTexture *t, NmbBuffer *dst, uint64_t w, uint64_t h)
{
   NmbCommandBuffer *cb = mmd_command_buffer_new(q);
   NmbEncoder *e = cb ? mmd_blit_encoder_new(cb) : NULL;
   const uint64_t o[3] = {0, 0, 0}, s[3] = {w, h, 1};
   bool ok = e && mmd_blit_texture_to_buffer(e, t, 0, 0, o, s, dst, 0, w * 4, w * h * 4);
   if (e)
      mmd_encoder_end(e);
   ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
   if (cb)
      mmd_command_buffer_release(cb);
   return ok;
}

/* An AFBC 64x64 BGRA8 texture made over the memory of one just released after it was filled with 0xa5: true when it
 * did land on that memory (recycled) and *zero says whether its 16 header blocks (16 x 16 bytes at offset 0) are 0 */
static bool
af_recycled_headers(NmbDevice *dev, bool *zero)
{
   const uint64_t RT = 4 | 1, PRIVATE = 2;
   struct mm_fake_gpu *f = mm_objects_fake_gpu(dev);
   NmbTexture *a = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   if (!a || !mm_objects_texture_is_afbc(a))
      return false;
   const uint64_t base = mm_objects_texture_base(a), bytes = mm_image_size_afbc(80, 64, 64, 1);
   uint8_t *p = mm_fake_gpu_cpu(f, base, bytes);
   if (!p) {
      mmd_texture_release(a);
      return false;
   }
   memset(p, 0xa5, bytes);
   mmd_texture_release(a);
   NmbTexture *b = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   bool same = b && mm_objects_texture_is_afbc(b) && mm_objects_texture_base(b) == base;
   const uint8_t *h = same ? mm_fake_gpu_cpu(f, base, 256) : NULL;
   *zero = false;
   if (h) {
      *zero = true;
      for (unsigned i = 0; i < 256; i++)
         *zero = *zero && h[i] == 0;
   }
   if (b)
      mmd_texture_release(b);
   return same && h;
}

void
mm_test_afbc(void)
{
   const char *saved = getenv("MM_AFBC");
   char *keep = saved ? strdup(saved) : NULL;
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "afbc device: %s", mmd_last_error());
   if (!dev) {
      free(keep);
      return;
   }
   NmbQueue *q = mmd_queue_new(dev);
   const uint64_t RT = 4 | 1 /* RenderTarget | ShaderRead */, PRIVATE = 2, SHARED = 0;
   struct mm_afbc_stats s0, s1;

   /* on by default (unset, empty), and MM_AFBC=0 is off */
   unsetenv("MM_AFBC");
   mm_objects_afbc_stats(&s0);
   NmbTexture *t = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   mm_objects_afbc_stats(&s1);
   CHECK(t && mm_objects_texture_is_afbc(t) && s1.made == s0.made + 1,
         "afbc: on by default (MM_AFBC unset): a one-level private target is AFBC and counted");
   mmd_texture_release(t);
   setenv("MM_AFBC", "", 1);
   t = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   CHECK(t && mm_objects_texture_is_afbc(t), "afbc: on by default (MM_AFBC empty)");
   mmd_texture_release(t);
   setenv("MM_AFBC", "0", 1);
   mm_objects_afbc_stats(&s0);
   t = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   mm_objects_afbc_stats(&s1);
   CHECK(t && !mm_objects_texture_is_afbc(t) && s1.made == s0.made, "afbc: MM_AFBC=0 is off: a private target is linear");
   mmd_texture_release(t);

   setenv("MM_AFBC", "1", 1);
   mm_objects_afbc_stats(&s0);
   t = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   mm_objects_afbc_stats(&s1);
   CHECK(t && mm_objects_texture_is_afbc(t) && s1.made == s0.made + 1,
         "afbc: MM_AFBC=1: a one-level private BGRA8 target is AFBC and counted (made %llu -> %llu)",
         (unsigned long long)s0.made, (unsigned long long)s1.made);
   NmbTexture *rgba = af_texture(dev, 70, 64, 64, 1, RT, PRIVATE);
   CHECK(rgba && mm_objects_texture_is_afbc(rgba), "afbc: RGBA8 too");
   mmd_texture_release(rgba);

   /* never AFBC */
   static const struct {
      uint64_t format, w, h, levels, usage, storage;
      const char *why;
   } never[] = {
      {80, 64, 64, 2, 4 | 1, 2, "two levels (mipmaps are made on the CPU)"},
      {80, 64, 64, 7, 4 | 1, 2, "seven levels"},
      {80, 64, 64, 1, 4 | 2 | 1, 2, "ShaderWrite usage"},
      {80, 64, 64, 1, 4 | 0x10 | 1, 2, "PixelFormatView usage"},
      {80, 64, 64, 1, 4 | 1, 0, "shared storage"},
      {80, 64, 64, 1, 1, 2, "no RenderTarget usage"},
      {80, 8, 8, 1, 4 | 1, 2, "under 16 texels"},
      {554, 64, 64, 1, 4 | 1, 2, "BGR10_XR (held as RGBA16Float)"},
      {552, 64, 64, 1, 4 | 1, 2, "BGRA10_XR (held as RGBA16Float)"},
   };
   for (unsigned i = 0; i < sizeof(never) / sizeof(never[0]); i++) {
      NmbTexture *n = af_texture(dev, never[i].format, never[i].w, never[i].h, never[i].levels, never[i].usage,
                                 never[i].storage);
      CHECK(!n || !mm_objects_texture_is_afbc(n), "afbc: never AFBC: %s", never[i].why);
      if (n)
         mmd_texture_release(n);
   }
   /* a texture over a buffer's bytes (an IOSurface's): linear, its bytes the surface's */
   NmbBuffer *ob = mmd_buffer_new(dev, 64 * 64 * 4, 0, NULL);
   const struct NmbTextureDescriptor otd = {.type = 2, .format = 80, .width = 64, .height = 64, .depth = 1,
                                            .levels = 1, .samples = 1, .array_length = 1, .usage = RT,
                                            .options = PRIVATE << 4};
   NmbTexture *on = ob ? mmd_texture_new_on_buffer(ob, &otd, 0, 256, true) : NULL;
   CHECK(!on || !mm_objects_texture_is_afbc(on), "afbc: never AFBC: a texture over an IOSurface's buffer");
   if (on)
      mmd_texture_release(on);

   /* a clear and a load pass of an AFBC target decode clean */
   CHECK(q && af_pass(dev, q, t, 64, 64, 2), "afbc: a clear pass of an AFBC target runs: %s", mmd_last_error());
   CHECK(q && af_pass(dev, q, t, 64, 64, 1), "afbc: a load pass of an AFBC target runs: %s", mmd_last_error());

   /* a view as another format of the same size: refused (Bifrost v6 cannot reinterpret AFBC) */
   const uint64_t lv[2] = {0, 1}, sl[2] = {0, 1};
   NmbTexture *view = mmd_texture_new_view(t, 70, 2, lv, sl, false);
   CHECK(!view, "afbc: a view of an AFBC BGRA8 texture as RGBA8 is refused");
   if (view)
      mmd_texture_release(view);

   /* a CPU blit with one the GPU has used: refused by name and counted */
   NmbBuffer *buf = mmd_buffer_new(dev, 64 * 64 * 4, 0, NULL), *back = mmd_buffer_new(dev, 64 * 64 * 4, 0, NULL);
   mm_objects_afbc_stats(&s0);
   bool out = buf && af_blit_out(q, t, buf, 64, 64);
   mm_objects_afbc_stats(&s1);
   CHECK(!out && strstr(mmd_last_error(), "AFBC") && s1.refused == s0.refused + 1 && mm_objects_texture_is_afbc(t),
         "afbc: a CPU blit from an AFBC texture the GPU drew: refused by name, counted, still AFBC (%s)",
         mmd_last_error());
   mmd_texture_release(t);

   /* a CPU blit with one the GPU has not used: demoted to linear in place, counted, bytes right */
   t = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   CHECK(t && mm_objects_texture_is_afbc(t), "afbc: a second AFBC target");
   if (buf) {
      uint8_t *p = mmd_buffer_contents(buf);
      for (unsigned i = 0; i < 64 * 64 * 4; i++)
         p[i] = (uint8_t)(i * 7 + 3);
   }
   mm_objects_afbc_stats(&s0);
   bool in = t && buf && af_blit_in(q, buf, t, 64, 64);
   mm_objects_afbc_stats(&s1);
   CHECK(in && !mm_objects_texture_is_afbc(t) && s1.demoted == s0.demoted + 1,
         "afbc: a blit into an AFBC texture never used by the GPU demotes it to linear (demoted %llu -> %llu): %s",
         (unsigned long long)s0.demoted, (unsigned long long)s1.demoted, mmd_last_error());
   out = in && back && af_blit_out(q, t, back, 64, 64);
   CHECK(out && !memcmp(mmd_buffer_contents(back), mmd_buffer_contents(buf), 64 * 64 * 4),
         "afbc: the demoted texture's bytes read back as written: %s", mmd_last_error());
   CHECK(out && af_pass(dev, q, t, 64, 64, 1), "afbc: a load pass of the demoted (linear) texture runs");
   mmd_texture_release(t);

   /* a bound (sampled) AFBC texture is used: a later blit into it is refused, not demoted under the binding */
   t = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   NmbTexture *target = af_texture(dev, 80, 32, 32, 1, RT, SHARED);
   NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
   struct NmbRenderPassDescriptor rp = {.width = 32, .height = 32};
   rp.colors[0] = (struct NmbPassAttachment){.texture = target, .load = 2, .store = 1};
   NmbEncoder *e = cb && target ? mmd_render_encoder_new(cb, &rp) : NULL;
   bool bound = e && mmd_encoder_set_texture(e, 2, t, 0);
   if (e)
      mmd_encoder_discard(e);
   if (cb)
      mmd_command_buffer_release(cb);
   mm_objects_afbc_stats(&s0);
   in = bound && buf && af_blit_in(q, buf, t, 64, 64);
   mm_objects_afbc_stats(&s1);
   CHECK(bound && !in && s1.refused == s0.refused + 1 && mm_objects_texture_is_afbc(t),
         "afbc: a blit into an AFBC texture once bound for sampling: refused, counted, still AFBC (%s)",
         mmd_last_error());
   if (t)
      mmd_texture_release(t);
   if (target)
      mmd_texture_release(target);

   /* mutation twin: the same blit with AFBC off (MM_AFBC=0) is a plain linear blit (nothing counted) */
   setenv("MM_AFBC", "0", 1);
   t = af_texture(dev, 80, 64, 64, 1, RT, PRIVATE);
   mm_objects_afbc_stats(&s0);
   in = t && buf && af_blit_in(q, buf, t, 64, 64);
   mm_objects_afbc_stats(&s1);
   CHECK(in && !mm_objects_texture_is_afbc(t) && !memcmp(&s0, &s1, sizeof(s0)),
         "afbc: off: a blit into a private target is linear and counts nothing");
   if (t)
      mmd_texture_release(t);

   /* MM_AFBC_ZERO: a recycled BO's old bytes never become AFBC headers */
   setenv("MM_AFBC", "1", 1);
   const char *zsaved = getenv("MM_AFBC_ZERO");
   char *zkeep = zsaved ? strdup(zsaved) : NULL;
   unsetenv("MM_AFBC_ZERO");
   bool zero = false;
   mm_objects_afbc_stats(&s0);
   bool rec = af_recycled_headers(dev, &zero);
   mm_objects_afbc_stats(&s1);
   CHECK(rec && zero && s1.zeroed == s0.zeroed + 2 && s1.zeroed_bytes >= s0.zeroed_bytes + 2 * 256 &&
            s1.unmapped == s0.unmapped,
         "afbc: zero (default): an AFBC texture over a recycled BO of old bytes has zeroed headers, counted "
         "(recycled %d zero %d zeroed %llu -> %llu)",
         rec, zero, (unsigned long long)s0.zeroed, (unsigned long long)s1.zeroed);
   setenv("MM_AFBC_ZERO", "0", 1);
   mm_objects_afbc_stats(&s0);
   rec = af_recycled_headers(dev, &zero);
   mm_objects_afbc_stats(&s1);
   CHECK(rec && !zero && s1.zeroed == s0.zeroed && s1.zeroed_bytes == s0.zeroed_bytes,
         "afbc: MM_AFBC_ZERO=0: the old bytes stay (the behaviour before), nothing counted");
   unsetenv("MM_AFBC_ZERO");
   mm_afbc_zero_mutation = 1;
   rec = af_recycled_headers(dev, &zero);
   CHECK(rec && !zero, "afbc: twin (zeroing skipped) caught: the old bytes are left as headers");
   mm_afbc_zero_mutation = 0;
   rec = af_recycled_headers(dev, &zero);
   CHECK(rec && zero, "afbc: zero again after the twin");
   if (zkeep)
      setenv("MM_AFBC_ZERO", zkeep, 1);
   free(zkeep);

   if (buf)
      mmd_buffer_release(buf);
   if (back)
      mmd_buffer_release(back);
   if (ob)
      mmd_buffer_release(ob);
   if (q)
      mmd_queue_release(q);
   mmd_device_release(dev);
   if (keep)
      setenv("MM_AFBC", keep, 1);
   else
      unsetenv("MM_AFBC");
   free(keep);
}
