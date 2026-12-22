/* SPDX-License-Identifier: MIT */
/*
 * Table 2: Metal blend state -> Bifrost v6 MALI_BLEND_EQUATION word and blend-shader predicate,
 * following Mesa 26.2.6's pan_blend.c and panvk_vX_blend.c for PAN_ARCH == 6.
 */
#include "mmt_internal.h"

#include <string.h>

#include "lib/pan_blend.h"

static int
mmt_to_pipe_factor(uint32_t mtl)
{
   switch (mtl) {
   case MMT_MTL_BLEND_FACTOR_ZERO: return PIPE_BLENDFACTOR_ZERO;
   case MMT_MTL_BLEND_FACTOR_ONE: return PIPE_BLENDFACTOR_ONE;
   case MMT_MTL_BLEND_FACTOR_SOURCE_COLOR: return PIPE_BLENDFACTOR_SRC_COLOR;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_COLOR: return PIPE_BLENDFACTOR_INV_SRC_COLOR;
   case MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA: return PIPE_BLENDFACTOR_SRC_ALPHA;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA: return PIPE_BLENDFACTOR_INV_SRC_ALPHA;
   case MMT_MTL_BLEND_FACTOR_DESTINATION_COLOR: return PIPE_BLENDFACTOR_DST_COLOR;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_DESTINATION_COLOR: return PIPE_BLENDFACTOR_INV_DST_COLOR;
   case MMT_MTL_BLEND_FACTOR_DESTINATION_ALPHA: return PIPE_BLENDFACTOR_DST_ALPHA;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_DESTINATION_ALPHA: return PIPE_BLENDFACTOR_INV_DST_ALPHA;
   case MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA_SATURATED: return PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE;
   case MMT_MTL_BLEND_FACTOR_BLEND_COLOR: return PIPE_BLENDFACTOR_CONST_COLOR;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_BLEND_COLOR: return PIPE_BLENDFACTOR_INV_CONST_COLOR;
   case MMT_MTL_BLEND_FACTOR_BLEND_ALPHA: return PIPE_BLENDFACTOR_CONST_ALPHA;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_BLEND_ALPHA: return PIPE_BLENDFACTOR_INV_CONST_ALPHA;
   case MMT_MTL_BLEND_FACTOR_SOURCE_1_COLOR: return PIPE_BLENDFACTOR_SRC1_COLOR;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_1_COLOR: return PIPE_BLENDFACTOR_INV_SRC1_COLOR;
   case MMT_MTL_BLEND_FACTOR_SOURCE_1_ALPHA: return PIPE_BLENDFACTOR_SRC1_ALPHA;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_1_ALPHA: return PIPE_BLENDFACTOR_INV_SRC1_ALPHA;
   default: return -1;
   }
}

static int
mmt_to_pipe_op(uint32_t mtl)
{
   switch (mtl) {
   case MMT_MTL_BLEND_OPERATION_ADD: return PIPE_BLEND_ADD;
   case MMT_MTL_BLEND_OPERATION_SUBTRACT: return PIPE_BLEND_SUBTRACT;
   case MMT_MTL_BLEND_OPERATION_REVERSE_SUBTRACT: return PIPE_BLEND_REVERSE_SUBTRACT;
   case MMT_MTL_BLEND_OPERATION_MIN: return PIPE_BLEND_MIN;
   case MMT_MTL_BLEND_OPERATION_MAX: return PIPE_BLEND_MAX;
   default: return -1;
   }
}

/* Metal MTLColorWriteMask (Alpha=1, Blue=2, Green=4, Red=8) -> Mali/Gallium RGBA (R=1, G=2, B=4, A=8). */
static uint32_t
mmt_to_mali_write_mask(uint32_t mtl_mask)
{
   return ((mtl_mask & MMT_MTL_COLOR_WRITE_MASK_RED) ? 1u : 0u) |
          ((mtl_mask & MMT_MTL_COLOR_WRITE_MASK_GREEN) ? 2u : 0u) |
          ((mtl_mask & MMT_MTL_COLOR_WRITE_MASK_BLUE) ? 4u : 0u) |
          ((mtl_mask & MMT_MTL_COLOR_WRITE_MASK_ALPHA) ? 8u : 0u);
}

static bool
mmt_has_factor(enum pipe_blendfactor f, enum pipe_blendfactor base)
{
   return util_blendfactor_without_invert(f) == base;
}

static bool
mmt_any_factor(const struct pan_blend_equation *eq, enum pipe_blendfactor base)
{
   return mmt_has_factor(eq->rgb_src_factor, base) ||
          mmt_has_factor(eq->rgb_dst_factor, base) ||
          mmt_has_factor(eq->alpha_src_factor, base) ||
          mmt_has_factor(eq->alpha_dst_factor, base);
}

bool
mmt_blend_translate(bool blend_enable,
                    uint32_t rgb_op_mtl, uint32_t rgb_src_mtl, uint32_t rgb_dst_mtl,
                    uint32_t alpha_op_mtl, uint32_t alpha_src_mtl, uint32_t alpha_dst_mtl,
                    uint32_t write_mask, bool is_blendable_rt, bool is_float_rt,
                    struct mmt_blend_result *out)
{
   memset(out, 0, sizeof(*out));
   if (write_mask > MMT_MTL_COLOR_WRITE_MASK_ALL)
      return false;

   int rgb_op = mmt_to_pipe_op(rgb_op_mtl);
   int rgb_src = mmt_to_pipe_factor(rgb_src_mtl);
   int rgb_dst = mmt_to_pipe_factor(rgb_dst_mtl);
   int alpha_op = mmt_to_pipe_op(alpha_op_mtl);
   int alpha_src = mmt_to_pipe_factor(alpha_src_mtl);
   int alpha_dst = mmt_to_pipe_factor(alpha_dst_mtl);
   if (rgb_op < 0 || rgb_src < 0 || rgb_dst < 0 || alpha_op < 0 || alpha_src < 0 || alpha_dst < 0)
      return false;

   uint32_t mali_mask = mmt_to_mali_write_mask(write_mask);
   out->mali_color_mask = mali_mask;

   struct pan_blend_equation eq = {
      .blend_enable = blend_enable,
      .is_float = is_float_rt,
      .rgb_func = (enum pipe_blend_func)rgb_op,
      .rgb_src_factor = (enum pipe_blendfactor)rgb_src,
      .rgb_dst_factor = (enum pipe_blendfactor)rgb_dst,
      .alpha_func = (enum pipe_blend_func)alpha_op,
      .alpha_src_factor = util_blendfactor_to_alpha((enum pipe_blendfactor)alpha_src),
      .alpha_dst_factor = util_blendfactor_to_alpha((enum pipe_blendfactor)alpha_dst),
      .color_mask = mali_mask,
   };

   if (mali_mask == 0) {
      out->equation_word = pan_pack_blend((struct pan_blend_equation){ .color_mask = 0 });
      return true;
   }

   /* MIN/MAX ignore blend factors in Metal/GL/VK; normalize to ONE before checking opaque/FF. */
   if (eq.blend_enable) {
      if (eq.rgb_func == PIPE_BLEND_MIN || eq.rgb_func == PIPE_BLEND_MAX) {
         eq.rgb_src_factor = PIPE_BLENDFACTOR_ONE;
         eq.rgb_dst_factor = PIPE_BLENDFACTOR_ONE;
      }
      if (eq.alpha_func == PIPE_BLEND_MIN || eq.alpha_func == PIPE_BLEND_MAX) {
         eq.alpha_src_factor = PIPE_BLENDFACTOR_ONE;
         eq.alpha_dst_factor = PIPE_BLENDFACTOR_ONE;
      }
   }

   out->opaque = pan_blend_is_opaque(eq);
   out->load_destination = pan_blend_reads_dest(eq);
   if (eq.blend_enable && !out->opaque) {
      out->alpha_zero_nop = pan_blend_alpha_zero_nop(eq);
      out->alpha_one_store = pan_blend_alpha_one_store(eq);
   }

   /* Opaque writes (including blending disabled with full write mask) need no blend shader on any RT. */
   if (out->opaque) {
      out->equation_word = pan_pack_blend(eq);
      return true;
   }

   /* On Bifrost v6, non-blendable RTs (all float/snorm/int formats) require a blend shader
    * whenever the blend unit is not opaque (either blending enabled or partial write mask). */
   if (!is_blendable_rt) {
      out->needs_shader = true;
      out->reason = is_float_rt
                       ? "floating-point render targets have no Bifrost v6 fixed-function tile-buffer format"
                       : "render target format is not hardware-blendable on Bifrost v6";
      return true;
   }

   if (eq.rgb_func == PIPE_BLEND_MIN || eq.rgb_func == PIPE_BLEND_MAX ||
       eq.alpha_func == PIPE_BLEND_MIN || eq.alpha_func == PIPE_BLEND_MAX) {
      out->needs_shader = true;
      out->reason = "MIN/MAX blend operations require a blend shader on Bifrost v6";
      return true;
   }

   if (pan_blend_constant_mask(eq) != 0) {
      out->needs_shader = true;
      out->reason = "blend constants are not supported in Bifrost v6 fixed-function blending";
      return true;
   }

   if (!pan_blend_can_fixed_function(PAN_ARCH, eq, pan_blend_supports_2src(PAN_ARCH))) {
      out->needs_shader = true;
      if (mmt_any_factor(&eq, PIPE_BLENDFACTOR_SRC_ALPHA_SATURATE))
         out->reason = "SourceAlphaSaturated has no Bifrost v6 fixed-function operand";
      else if (mmt_any_factor(&eq, PIPE_BLENDFACTOR_SRC1_COLOR) ||
               mmt_any_factor(&eq, PIPE_BLENDFACTOR_SRC1_ALPHA))
         out->reason = "Source1 factors require dual-source blend shader";
      else
         out->reason = "source and destination factors must match up to inversion or be ZERO/ONE";
      return true;
   }

   out->equation_word = pan_pack_blend(eq);
   return true;
}
