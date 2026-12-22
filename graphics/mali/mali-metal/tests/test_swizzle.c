/* SPDX-License-Identifier: MIT */
/*
 * Metal's texture swizzle (MTLTextureSwizzleChannels) on a texture: the lock screen's poster is a BGRA8 IOSurface whose
 * alpha is 0, which backboardd samples through a view swizzled to alpha One. Unswizzled, the poster reads as transparent
 * and the composite doubles it (blown out). mm_texture_swizzle gives the texture's TEXTURE descriptor Metal's channels
 * (0 zero, 1 one, 2-5 R G B A; byte i the source of channel i), composed with the format's own.
 * Checked: the descriptor's swizzle after alpha One (and a full reversal), the identity word as none, refusals (a byte
 * over 5, a word over 32 bits, a texture with a view on it), and an AFBC texture demoted to linear by a CPU blit keeping it.
 * Broken-variant twin: with mm_swizzle_mutation set (the swizzle dropped) the alpha check must fail.
 */
#include <stdlib.h>
#include <string.h>

#include "mali_metal.h"
#include "mm_private.h"
#include "mm_test.h"
#include "mmd_abi.h"

static NmbTexture *
sw_texture(NmbDevice *dev, uint64_t format, uint64_t usage, uint64_t storage, uint64_t size)
{
   const struct NmbTextureDescriptor td = {.type = 2, .format = format, .width = size, .height = size, .depth = 1,
                                           .levels = 1, .samples = 1, .array_length = 1, .usage = usage,
                                           .options = storage << 4};
   return mmd_texture_new(dev, &td);
}

/* the texture's sampled swizzle, channel by channel (PIPE_SWIZZLE_*) as the descriptor holds it */
static unsigned
sw_alpha(const NmbTexture *t)
{
   const struct mm_image *img = mm_objects_texture_image(t);
   pan_unpack(&img->texture, TEXTURE, tx);
   return (tx.swizzle >> 9) & 7;
}

static bool
sw_alpha_one(NmbDevice *dev)
{
   NmbTexture *t = sw_texture(dev, 80 /* BGRA8Unorm */, 1, 0, 16);
   const bool ok = t && mm_texture_swizzle(t, 0x01040302u) && sw_alpha(t) == MALI_CHANNEL_1;
   if (t)
      mmd_texture_release(t);
   return ok;
}

void
mm_test_swizzle(void)
{
   NmbDevice *dev = mmd_device_open("fake", NULL);
   CHECK(dev, "swizzle: fake device");
   if (!dev)
      return;

   NmbTexture *t = sw_texture(dev, 80, 1, 0, 16);
   CHECK(t, "swizzle: a BGRA8 texture");
   const unsigned a0 = sw_alpha(t);
   CHECK(mm_texture_swizzle(t, 0x05040302u) && sw_alpha(t) == a0, "swizzle: the identity word changes nothing");
   CHECK(mm_texture_swizzle(t, 0x01040302u) && sw_alpha(t) == MALI_CHANNEL_1,
         "swizzle: alpha One reads 1 (the poster's alpha-0 IOSurface sampled opaque): %s", mmd_last_error());
   CHECK(mm_texture_swizzle(t, 0x01040302u), "swizzle: the same word again is accepted");
   CHECK(!mm_texture_swizzle(t, 0x06040302u) && sw_alpha(t) == MALI_CHANNEL_1,
         "swizzle: a byte over 5 refused, the old swizzle kept");
   CHECK(!mm_texture_swizzle(t, 0x100000000ull | 0x05040302u), "swizzle: a word over 32 bits refused");
   CHECK(mm_texture_swizzle(t, 0x05040302u) && sw_alpha(t) == a0, "swizzle: back to identity restores alpha");
   CHECK(mm_texture_swizzle(t, 0x00030405u), "swizzle: a reversal (A B G R, alpha Zero) accepted");
   CHECK(sw_alpha(t) == MALI_CHANNEL_0, "swizzle: the reversal's alpha reads Zero");
   /* a texture with a view on it (refs > 1): the view shares its image, so a swizzle of it is refused */
   const uint64_t lv[2] = {0, 1}, sl[2] = {0, 1};
   NmbTexture *view = mmd_texture_new_view(t, 80, 2, lv, sl, false);
   CHECK(view && !mm_texture_swizzle(t, 0x01040302u) && sw_alpha(t) == MALI_CHANNEL_0,
         "swizzle: a texture with a view on it is refused, unchanged");
   if (view)
      mmd_texture_release(view);
   mmd_texture_release(t);

   /* an AFBC render target, never drawn: a CPU blit demotes it to linear, and the new image keeps the swizzle (AFBC on
    * by default: MM_AFBC unset for this, as the run may have set it) */
   const char *saved = getenv("MM_AFBC");
   char *keep = saved ? strdup(saved) : NULL;
   unsetenv("MM_AFBC");
   NmbTexture *af = sw_texture(dev, 80, 1 | 4 /* shader read, render target */, 2 /* private */, 64);
   CHECK(af && mm_objects_texture_is_afbc(af), "swizzle: a private BGRA8 render target is AFBC");
   if (af && mm_objects_texture_is_afbc(af)) {
      CHECK(mm_texture_swizzle(af, 0x01040302u) && sw_alpha(af) == MALI_CHANNEL_1, "swizzle: an AFBC texture's alpha One");
      NmbQueue *q = mmd_queue_new(dev);
      NmbBuffer *buf = mmd_buffer_new(dev, 64 * 64 * 4, 0, NULL);
      NmbCommandBuffer *cb = q ? mmd_command_buffer_new(q) : NULL;
      NmbEncoder *e = cb ? mmd_blit_encoder_new(cb) : NULL;
      const uint64_t o[3] = {0, 0, 0}, s[3] = {64, 64, 1};
      bool ok = e && buf && mmd_blit_buffer_to_texture(e, buf, 0, 64 * 4, 64 * 64 * 4, s, af, 0, 0, o);
      if (e)
         mmd_encoder_end(e);
      ok = ok && mmd_command_buffer_commit(cb) && mmd_command_buffer_wait(cb, 5000) == 0;
      CHECK(ok && !mm_objects_texture_is_afbc(af) && sw_alpha(af) == MALI_CHANNEL_1,
            "swizzle: the AFBC texture demoted to linear by a blit keeps alpha One: %s", mmd_last_error());
      if (cb)
         mmd_command_buffer_release(cb);
      if (buf)
         mmd_buffer_release(buf);
      if (q)
         mmd_queue_release(q);
   }
   if (af)
      mmd_texture_release(af);
   if (keep)
      setenv("MM_AFBC", keep, 1);
   free(keep);

   /* broken variant: the swizzle dropped must be caught by the alpha check */
   CHECK(sw_alpha_one(dev), "swizzle: the alpha check passes as built");
   mm_swizzle_mutation = 1;
   CHECK(!sw_alpha_one(dev), "swizzle: broken variant (swizzle dropped) caught by the alpha check");
   mm_swizzle_mutation = 0;

   mmd_device_release(dev);
}
