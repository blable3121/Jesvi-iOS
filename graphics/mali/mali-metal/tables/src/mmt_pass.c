/* SPDX-License-Identifier: MIT */
/*
 * Table 6: Metal render-pass actions (MTLLoadAction / MTLStoreAction) -> Bifrost v6 FBD
 * parameters and clear packing, matching Mesa 26.2.6's pan_fb.c and pan_clear.c.
 */
#include "mmt_internal.h"

#include <string.h>

#include "lib/pan_encoder.h"
#include "util/format_srgb.h"
#include "util/rounding.h"
#include "util/u_pack_color.h"

struct mmt_tib_layout {
   unsigned int_r, frac_r;
   unsigned int_g, frac_g;
   unsigned int_b, frac_b;
   unsigned int_a, frac_a;
};

/* clang-format off */
static const struct mmt_tib_layout mmt_tib_layouts[] = {
   [MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A8]    = {  8, 0,  8, 0,  8, 0, 8, 0 },
   [MALI_COLOR_BUFFER_INTERNAL_FORMAT_R10G10B10A2] = { 10, 0, 10, 0, 10, 0, 2, 0 },
   [MALI_COLOR_BUFFER_INTERNAL_FORMAT_R8G8B8A2]    = {  8, 2,  8, 2,  8, 2, 2, 0 },
   [MALI_COLOR_BUFFER_INTERNAL_FORMAT_R4G4B4A4]    = {  4, 4,  4, 4,  4, 4, 4, 4 },
   [MALI_COLOR_BUFFER_INTERNAL_FORMAT_R5G6B5A0]    = {  5, 5,  6, 4,  5, 5, 0, 2 },
   [MALI_COLOR_BUFFER_INTERNAL_FORMAT_R5G5B5A1]    = {  5, 5,  5, 5,  5, 5, 1, 1 },
};
/* clang-format on */

static uint32_t
mmt_float_to_fixed(float f, unsigned bits_int, unsigned bits_frac, bool dithered)
{
   uint32_t m = (1u << bits_int) - 1;
   if (dithered) {
      float factor = (float)(m << bits_frac);
      return (uint32_t)_mesa_roundevenf(f * factor);
   }
   uint32_t v = (uint32_t)_mesa_roundevenf(f * (float)m);
   return v << bits_frac;
}

static void
mmt_pack_color_32(uint32_t *packed, uint32_t v)
{
   for (unsigned i = 0; i < 4; ++i)
      packed[i] = v;
}

static void
mmt_pack_color(uint32_t *packed, const float color[4], enum pipe_format format, bool dithered)
{
   enum mali_color_buffer_internal_format internal =
      GENX(pan_blendable_formats)[format].internal;

   if (util_format_is_float(format) ||
       internal == MALI_COLOR_BUFFER_INTERNAL_FORMAT_RAW_VALUE) {
      union util_color out = { 0 };
      unsigned size = util_format_get_blocksize(format);
      util_pack_color(color, format, &out);
      if (size == 1) {
         uint32_t b = out.ui[0] & 0xffu;
         uint32_t w = b | (b << 8);
         mmt_pack_color_32(packed, w | (w << 16));
      } else if (size == 2) {
         uint32_t w = out.ui[0] & 0xffffu;
         mmt_pack_color_32(packed, w | (w << 16));
      } else if (size <= 4) {
         mmt_pack_color_32(packed, out.ui[0]);
      } else if (size <= 8) {
         memcpy(packed + 0, out.ui, 8);
         memcpy(packed + 2, out.ui, 8);
      } else {
         memcpy(packed, out.ui, 16);
      }
      return;
   }

   float c[4] = { SATURATE(color[0]), SATURATE(color[1]), SATURATE(color[2]), SATURATE(color[3]) };
   if (!util_format_has_alpha(format))
      c[3] = 1.0f;
   if (util_format_is_srgb(format)) {
      c[0] = util_format_linear_to_srgb_float(c[0]);
      c[1] = util_format_linear_to_srgb_float(c[1]);
      c[2] = util_format_linear_to_srgb_float(c[2]);
   }

   const struct mmt_tib_layout *l = &mmt_tib_layouts[internal];
   unsigned count_r = l->int_r + l->frac_r;
   unsigned count_g = l->int_g + l->frac_g + count_r;
   unsigned count_b = l->int_b + l->frac_b + count_g;

   uint32_t ur = mmt_float_to_fixed(c[0], l->int_r, l->frac_r, dithered) << 0;
   uint32_t ug = mmt_float_to_fixed(c[1], l->int_g, l->frac_g, dithered) << count_r;
   uint32_t ub = mmt_float_to_fixed(c[2], l->int_b, l->frac_b, dithered) << count_g;
   uint32_t ua = mmt_float_to_fixed(c[3], l->int_a, l->frac_a, dithered) << count_b;
   mmt_pack_color_32(packed, ur | ug | ub | ua);
}

static bool
mmt_valid_load(uint32_t load)
{
   return load <= MMT_MTL_LOAD_ACTION_CLEAR;
}

static bool
mmt_valid_store(uint32_t store)
{
   return store <= MMT_MTL_STORE_ACTION_CUSTOM_SAMPLE_DEPTH_STORE;
}

static bool
mmt_store_uses_resolve(uint32_t store)
{
   return store == MMT_MTL_STORE_ACTION_MULTISAMPLE_RESOLVE ||
          store == MMT_MTL_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE;
}

bool
mmt_pass_attachment_translate(uint32_t load_action, uint32_t store_action,
                              uint32_t mtl_pixel_format, uint32_t sample_count,
                              const float clear_color[4],
                              struct mmt_pass_attachment *out)
{
   memset(out, 0, sizeof(*out));
   if (!mmt_valid_load(load_action) || !mmt_valid_store(store_action))
      return false;
   if (load_action == MMT_MTL_LOAD_ACTION_CLEAR && !clear_color)
      return false;

   struct mmt_pixel_format_info fmt;
   if (!mmt_pixel_format(mtl_pixel_format, &fmt) || !fmt.render_target) {
      out->supported = false;
      out->reason = "pixel format cannot be a colour render target";
      return true;
   }

   uint32_t allowed_samples = mmt_pixel_format_msaa_sample_counts(&fmt);
   if (sample_count == 0 || sample_count > 16 || !(allowed_samples & sample_count)) {
      out->supported = false;
      out->reason = "sample count unsupported for this format on Mali-G72";
      return true;
   }

   if (store_action == MMT_MTL_STORE_ACTION_UNKNOWN ||
       store_action == MMT_MTL_STORE_ACTION_CUSTOM_SAMPLE_DEPTH_STORE) {
      out->supported = false;
      out->reason = "MTLStoreActionUnknown / CustomSampleDepthStore cannot be encoded";
      return true;
   }

   if (mmt_store_uses_resolve(store_action)) {
      if (sample_count <= 1) {
         out->supported = false;
         out->reason = "multisample resolve requires sample_count > 1";
         return true;
      }
      if (!fmt.blendable_hw) {
         out->supported = false;
         out->reason = "Bifrost v6 hardware average resolve requires a blendable internal format";
         return true;
      }
   }

   out->supported = true;

   switch (load_action) {
   case MMT_MTL_LOAD_ACTION_CLEAR:
      out->clear = true;
      /* pan_fb.c (pan_fill_fb_info / emit_rgb_rt_desc) packs clear values with dithered = false. */
      mmt_pack_color(out->clear_value, clear_color, (enum pipe_format)fmt.pipe_format, false);
      break;
   case MMT_MTL_LOAD_ACTION_LOAD:
      out->preload = true;
      out->pre_frame_mode = MALI_PRE_POST_FRAME_SHADER_MODE_ALWAYS;
      break;
   case MMT_MTL_LOAD_ACTION_DONT_CARE:
      break;
   }

   switch (store_action) {
   case MMT_MTL_STORE_ACTION_STORE:
      out->write_enable = true;
      break;
   case MMT_MTL_STORE_ACTION_DONT_CARE:
      break;
   case MMT_MTL_STORE_ACTION_MULTISAMPLE_RESOLVE:
      out->msaa_resolve = true;
      break;
   case MMT_MTL_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE:
      out->write_enable = true;
      out->msaa_resolve = true;
      break;
   }
   return true;
}

bool
mmt_pass_zs_translate(uint32_t depth_load_action, uint32_t depth_store_action,
                      uint32_t stencil_load_action, uint32_t stencil_store_action,
                      uint32_t depth_mtl_format, uint32_t stencil_mtl_format,
                      uint32_t sample_count,
                      float depth_clear, uint32_t stencil_clear,
                      struct mmt_pass_zs *out)
{
   memset(out, 0, sizeof(*out));
   if (!mmt_valid_load(depth_load_action) || !mmt_valid_store(depth_store_action) ||
       !mmt_valid_load(stencil_load_action) || !mmt_valid_store(stencil_store_action))
      return false;

   if (sample_count == 0 || sample_count > 16 || ((sample_count & (sample_count - 1)) != 0))
      return false;

   bool has_z = (depth_mtl_format != 0);
   bool has_s = (stencil_mtl_format != 0);
   struct mmt_pixel_format_info z = { 0 }, s = { 0 };

   if (has_z && (!mmt_pixel_format(depth_mtl_format, &z) || !z.depth_stencil || !z.has_depth)) {
      out->supported = false;
      out->reason = "pixel format cannot be a depth attachment";
      return true;
   }
   if (has_s && (!mmt_pixel_format(stencil_mtl_format, &s) || !s.depth_stencil || !s.has_stencil)) {
      out->supported = false;
      out->reason = "pixel format cannot be a stencil attachment";
      return true;
   }

   if ((has_z && (depth_store_action == MMT_MTL_STORE_ACTION_UNKNOWN ||
                  depth_store_action == MMT_MTL_STORE_ACTION_CUSTOM_SAMPLE_DEPTH_STORE)) ||
       (has_s && (stencil_store_action == MMT_MTL_STORE_ACTION_UNKNOWN ||
                  stencil_store_action == MMT_MTL_STORE_ACTION_CUSTOM_SAMPLE_DEPTH_STORE))) {
      out->supported = false;
      out->reason = "MTLStoreActionUnknown / CustomSampleDepthStore cannot be encoded";
      return true;
   }

   if ((has_z && mmt_store_uses_resolve(depth_store_action) && sample_count <= 1) ||
       (has_s && mmt_store_uses_resolve(stencil_store_action) && sample_count <= 1)) {
      out->supported = false;
      out->reason = "multisample resolve requires sample_count > 1";
      return true;
   }

   out->supported = true;
   out->z_internal_format = has_z ? pan_get_z_internal_format((enum pipe_format)z.pipe_format)
                                  : MALI_Z_INTERNAL_FORMAT_D24;

   out->z_clear = has_z && (depth_load_action == MMT_MTL_LOAD_ACTION_CLEAR);
   out->s_clear = has_s && (stencil_load_action == MMT_MTL_LOAD_ACTION_CLEAR);
   out->z_clear_value = depth_clear;
   out->s_clear_value = stencil_clear & 0xffu;
   out->z_preload = has_z && (depth_load_action == MMT_MTL_LOAD_ACTION_LOAD);
   out->s_preload = has_s && (stencil_load_action == MMT_MTL_LOAD_ACTION_LOAD);
   out->z_write_enable = has_z && (depth_store_action == MMT_MTL_STORE_ACTION_STORE ||
                                   depth_store_action == MMT_MTL_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
   out->s_write_enable = has_s && (stencil_store_action == MMT_MTL_STORE_ACTION_STORE ||
                                   stencil_store_action == MMT_MTL_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE);
   out->z_msaa_resolve = has_z && mmt_store_uses_resolve(depth_store_action);
   out->s_msaa_resolve = has_s && mmt_store_uses_resolve(stencil_store_action);
   return true;
}
