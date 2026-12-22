/* SPDX-License-Identifier: MIT */
/*
 * Table 3: Metal depth/stencil state -> Bifrost v6 RENDERER_STATE fragments, matching
 * Mesa 26.2.6's pan_cmdstream.c and panvk_vX_cmd_draw.c.
 */
#include "mmt_internal.h"

#include <math.h>
#include <string.h>

static bool
mmt_valid_compare(uint32_t f)
{
   return f <= MMT_MTL_COMPARE_FUNCTION_ALWAYS;
}

static bool
mmt_valid_stencil_op(uint32_t op)
{
   return op <= MMT_MTL_STENCIL_OPERATION_DECREMENT_WRAP;
}

static enum mali_stencil_op
mmt_to_stencil_op(uint32_t op)
{
   switch (op) {
   case MMT_MTL_STENCIL_OPERATION_KEEP: return MALI_STENCIL_OP_KEEP;
   case MMT_MTL_STENCIL_OPERATION_ZERO: return MALI_STENCIL_OP_ZERO;
   case MMT_MTL_STENCIL_OPERATION_REPLACE: return MALI_STENCIL_OP_REPLACE;
   case MMT_MTL_STENCIL_OPERATION_INCREMENT_CLAMP: return MALI_STENCIL_OP_INCR_SAT;
   case MMT_MTL_STENCIL_OPERATION_DECREMENT_CLAMP: return MALI_STENCIL_OP_DECR_SAT;
   case MMT_MTL_STENCIL_OPERATION_INVERT: return MALI_STENCIL_OP_INVERT;
   case MMT_MTL_STENCIL_OPERATION_INCREMENT_WRAP: return MALI_STENCIL_OP_INCR_WRAP;
   case MMT_MTL_STENCIL_OPERATION_DECREMENT_WRAP: return MALI_STENCIL_OP_DECR_WRAP;
   default: return MALI_STENCIL_OP_KEEP;
   }
}

static uint32_t
mmt_pack_stencil(uint32_t func, uint32_t fail, uint32_t depth_fail, uint32_t depth_pass,
                 uint8_t read_mask)
{
   struct mali_stencil_packed packed;
   pan_pack(&packed, STENCIL, cfg) {
      cfg.reference_value = 0;
      cfg.mask = read_mask;
      cfg.compare_function = (enum mali_func)func;
      cfg.stencil_fail = mmt_to_stencil_op(fail);
      cfg.depth_fail = mmt_to_stencil_op(depth_fail);
      cfg.depth_pass = mmt_to_stencil_op(depth_pass);
   }
   return packed.opaque[0];
}

bool
mmt_depth_stencil_translate(uint32_t depth_compare, bool depth_write,
                            bool front_enabled,
                            uint32_t front_func, uint32_t front_fail, uint32_t front_depth_fail,
                            uint32_t front_depth_pass, uint8_t front_read_mask, uint8_t front_write_mask,
                            bool back_enabled,
                            uint32_t back_func, uint32_t back_fail, uint32_t back_depth_fail,
                            uint32_t back_depth_pass, uint8_t back_read_mask, uint8_t back_write_mask,
                            float depth_bias_units, float depth_bias_slope, float depth_bias_clamp,
                            bool depth_bias_enable, bool is_float_depth,
                            uint32_t depth_clip_mode,
                            struct mmt_depth_stencil_state *out)
{
   memset(out, 0, sizeof(*out));
   if (!mmt_valid_compare(depth_compare) || !mmt_valid_compare(front_func) ||
       !mmt_valid_compare(back_func) || !mmt_valid_stencil_op(front_fail) ||
       !mmt_valid_stencil_op(front_depth_fail) || !mmt_valid_stencil_op(front_depth_pass) ||
       !mmt_valid_stencil_op(back_fail) || !mmt_valid_stencil_op(back_depth_fail) ||
       !mmt_valid_stencil_op(back_depth_pass) ||
       depth_clip_mode > MMT_MTL_DEPTH_CLIP_MODE_CLAMP)
      return false;

   if (depth_bias_enable &&
       (isnan(depth_bias_units) || isnan(depth_bias_slope) || isnan(depth_bias_clamp)))
      return false;

   bool clip = (depth_clip_mode == MMT_MTL_DEPTH_CLIP_MODE_CLIP);
   bool stencil_enable = front_enabled || back_enabled;

   uint32_t f_func = front_enabled ? front_func : MMT_MTL_COMPARE_FUNCTION_ALWAYS;
   uint32_t f_fail = front_enabled ? front_fail : MMT_MTL_STENCIL_OPERATION_KEEP;
   uint32_t f_dfail = front_enabled ? front_depth_fail : MMT_MTL_STENCIL_OPERATION_KEEP;
   uint32_t f_dpass = front_enabled ? front_depth_pass : MMT_MTL_STENCIL_OPERATION_KEEP;
   uint8_t f_rmask = front_enabled ? front_read_mask : 0;
   uint8_t f_wmask = front_enabled ? front_write_mask : 0;

   out->depth_test_enable = (depth_compare != MMT_MTL_COMPARE_FUNCTION_ALWAYS);
   out->depth_write_enable = depth_write;
   out->stencil_enable = stencil_enable;

   struct mali_multisample_misc_packed ms;
   pan_pack(&ms, MULTISAMPLE_MISC, cfg) {
      cfg.depth_function = (enum mali_func)depth_compare;
      cfg.depth_write_mask = depth_write;
      cfg.fixed_function_near_discard = clip;
      cfg.fixed_function_far_discard = clip;
      /* Fixed-function depth range is fixed to [0, 1] when clipping (not clamping). */
      cfg.fixed_function_depth_range_fixed = clip;
      cfg.shader_depth_range_fixed = true;
   }
   out->multisample_misc = ms.opaque[0];

   struct mali_stencil_mask_misc_packed sm;
   pan_pack(&sm, STENCIL_MASK_MISC, cfg) {
      cfg.stencil_enable = stencil_enable;
      cfg.stencil_mask_front = f_wmask;
      cfg.stencil_mask_back = back_enabled ? back_write_mask : f_wmask;
      cfg.alpha_test_compare_function = MALI_FUNC_ALWAYS;
      cfg.front_facing_depth_bias = depth_bias_enable;
      cfg.back_facing_depth_bias = depth_bias_enable;
   }
   out->stencil_mask_misc = sm.opaque[0];

   out->stencil_front = mmt_pack_stencil(f_func, f_fail, f_dfail, f_dpass, f_rmask);
   out->stencil_back = back_enabled
                          ? mmt_pack_stencil(back_func, back_fail, back_depth_fail, back_depth_pass,
                                             back_read_mask)
                          : out->stencil_front;

   if (depth_bias_enable) {
      out->depth_units = is_float_depth ? depth_bias_units : 2.0f * depth_bias_units;
      out->depth_factor = depth_bias_slope;
      out->depth_bias_clamp = depth_bias_clamp;
   }
   return true;
}
