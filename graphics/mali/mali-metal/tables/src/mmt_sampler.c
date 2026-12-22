/* SPDX-License-Identifier: MIT */
/*
 * Table 4: MTLSamplerDescriptor -> Bifrost v6 MALI_SAMPLER descriptor, matching
 * Mesa 26.2.6's panfrost_create_sampler_state and panvk_sampler_fill_desc.
 */
#include "mmt_internal.h"

#include <math.h>
#include <string.h>

#include "lib/pan_encoder.h"

static int
mmt_to_wrap_mode(uint32_t address)
{
   switch (address) {
   case MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_EDGE: return MALI_WRAP_MODE_CLAMP_TO_EDGE;
   case MMT_MTL_SAMPLER_ADDRESS_MIRROR_CLAMP_TO_EDGE: return MALI_WRAP_MODE_MIRRORED_CLAMP_TO_EDGE;
   case MMT_MTL_SAMPLER_ADDRESS_REPEAT: return MALI_WRAP_MODE_REPEAT;
   case MMT_MTL_SAMPLER_ADDRESS_MIRROR_REPEAT: return MALI_WRAP_MODE_MIRRORED_REPEAT;
   case MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_ZERO:
   case MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_BORDER_COLOR: return MALI_WRAP_MODE_CLAMP_TO_BORDER;
   default: return -1;
   }
}

static uint32_t
mmt_float_bits(float f)
{
   uint32_t u;
   memcpy(&u, &f, sizeof(u));
   return u;
}

static bool
mmt_border_color_words(uint32_t border, bool clamp_to_zero, uint32_t out[4])
{
   if (border > MMT_MTL_SAMPLER_BORDER_COLOR_OPAQUE_WHITE)
      return false;

   if (clamp_to_zero) {
      out[0] = out[1] = out[2] = out[3] = mmt_float_bits(0.0f);
      return true;
   }

   switch (border) {
   case MMT_MTL_SAMPLER_BORDER_COLOR_TRANSPARENT_BLACK:
      out[0] = out[1] = out[2] = out[3] = mmt_float_bits(0.0f);
      return true;
   case MMT_MTL_SAMPLER_BORDER_COLOR_OPAQUE_BLACK:
      out[0] = out[1] = out[2] = mmt_float_bits(0.0f);
      out[3] = mmt_float_bits(1.0f);
      return true;
   case MMT_MTL_SAMPLER_BORDER_COLOR_OPAQUE_WHITE:
      out[0] = out[1] = out[2] = out[3] = mmt_float_bits(1.0f);
      return true;
   default:
      return false;
   }
}

bool
mmt_sampler_translate(uint32_t min_filter, uint32_t mag_filter, uint32_t mip_filter,
                      uint32_t s_address, uint32_t t_address, uint32_t r_address,
                      uint32_t compare_function, float min_lod, float max_lod, float lod_bias,
                      uint32_t max_anisotropy, uint32_t border_color,
                      bool normalized_coords, struct mmt_sampler_desc *out)
{
   memset(out, 0, sizeof(*out));
   if (min_filter > MMT_MTL_SAMPLER_FILTER_LINEAR ||
       mag_filter > MMT_MTL_SAMPLER_FILTER_LINEAR ||
       mip_filter > MMT_MTL_SAMPLER_MIP_FILTER_LINEAR)
      return false;

   int wrap_s = mmt_to_wrap_mode(s_address);
   int wrap_t = mmt_to_wrap_mode(t_address);
   int wrap_r = mmt_to_wrap_mode(r_address);
   if (wrap_s < 0 || wrap_t < 0 || wrap_r < 0)
      return false;

   if (compare_function > MMT_MTL_COMPARE_FUNCTION_ALWAYS)
      return false;
   if (max_anisotropy < 1 || max_anisotropy > 16)
      return false;
   if (isnan(min_lod) || isnan(max_lod) || isnan(lod_bias))
      return false;

   bool any_zero = (s_address == MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_ZERO ||
                    t_address == MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_ZERO ||
                    r_address == MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_ZERO);
   bool any_border = (s_address == MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_BORDER_COLOR ||
                      t_address == MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_BORDER_COLOR ||
                      r_address == MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_BORDER_COLOR);

   uint32_t border[4];
   if (!mmt_border_color_words(border_color, any_zero && !any_border, border))
      return false;

   bool not_mipmapped = (mip_filter == MMT_MTL_SAMPLER_MIP_FILTER_NOT_MIPMAPPED);
   bool nearest_both = (min_filter == MMT_MTL_SAMPLER_FILTER_NEAREST &&
                        mag_filter == MMT_MTL_SAMPLER_FILTER_NEAREST);

   if (max_anisotropy > 1) {
      out->anisotropy_unsupported = true;
      out->note = "Mali-G72 r0p1 (0x62210001) is below pan_model.min_rev_anisotropic (r0p3)";
   }

   struct mali_sampler_packed packed;
   pan_pack(&packed, SAMPLER, cfg) {
      cfg.magnify_nearest = (mag_filter == MMT_MTL_SAMPLER_FILTER_NEAREST);
      cfg.minify_nearest = (min_filter == MMT_MTL_SAMPLER_FILTER_NEAREST);
      cfg.round_to_nearest_even = !nearest_both;

      cfg.normalized_coordinates = normalized_coords;
      cfg.lod_bias = lod_bias;
      cfg.minimum_lod = not_mipmapped ? 0.0f : min_lod;
      cfg.maximum_lod = not_mipmapped ? 0.0f : max_lod;

      cfg.wrap_mode_s = (enum mali_wrap_mode)wrap_s;
      cfg.wrap_mode_t = (enum mali_wrap_mode)wrap_t;
      cfg.wrap_mode_r = (enum mali_wrap_mode)wrap_r;

      if (not_mipmapped)
         cfg.mipmap_mode = MALI_MIPMAP_MODE_NONE;
      else if (mip_filter == MMT_MTL_SAMPLER_MIP_FILTER_NEAREST)
         cfg.mipmap_mode = MALI_MIPMAP_MODE_NEAREST;
      else
         cfg.mipmap_mode = (max_anisotropy > 1) ? MALI_MIPMAP_MODE_PERFORMANCE_TRILINEAR
                                                : MALI_MIPMAP_MODE_TRILINEAR;

      cfg.compare_function = (compare_function == MMT_MTL_COMPARE_FUNCTION_NEVER)
                                ? MALI_FUNC_NEVER
                                : pan_flip_compare_func((enum mali_func)compare_function);

      cfg.seamless_cube_map = true;
      cfg.clamp_integer_array_indices = true;
      if (max_anisotropy > 1) {
         cfg.maximum_anisotropy = max_anisotropy;
         cfg.lod_algorithm = MALI_LOD_ALGORITHM_ANISOTROPIC;
      }

      cfg.border_color_r = border[0];
      cfg.border_color_g = border[1];
      cfg.border_color_b = border[2];
      cfg.border_color_a = border[3];
   }
   memcpy(out->opaque, packed.opaque, sizeof(out->opaque));
   return true;
}
