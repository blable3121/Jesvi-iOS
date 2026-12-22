/* SPDX-License-Identifier: MIT */
/*
 * Cross-checks mali-metal/tables against Mesa 26.2.6 Panfrost tables, genxml unpackers,
 * random-colour blend evaluation, and mutation checks.
 */
#include "mmt_internal.h"
#include "mmt_test.h"

#include <math.h>

#include "lib/pan_blend.h"
#include "lib/pan_encoder.h"
#include "lib/pan_props.h"
#include "lib/pan_texture.h"
#include "lib/pan_util.h"

extern const uint32_t mmt_all_pixel_formats[];
extern const unsigned mmt_all_pixel_formats_count;

/* ---- 1. Format cross-checks + mutations ----------------------------------------------------------------------- */

static bool
check_format_against_mesa(const struct mmt_pixel_format_info *info)
{
   if (!info->supported)
      return true;

   enum pipe_format pipe = (enum pipe_format)info->pipe_format;
   const struct pan_format *pf = &pan_pipe_format_v6[pipe];
   const struct pan_blendable_format *bf = &pan_blendable_formats_v6[pipe];
   const struct util_format_description *desc = util_format_description(pipe);

   if (info->tex_format_word != pf->hw)
      return false;
   if (info->mali_format != MALI_EXTRACT_INDEX(pf->hw))
      return false;
   if (info->swizzle != (pf->hw & BITFIELD_MASK(12)))
      return false;
   if (info->srgb != (((pf->hw >> 20) & 1u) != 0))
      return false;
   if (info->internal_format != bf->internal || info->writeback_format != bf->writeback)
      return false;
   if (info->texturable != ((pf->bind & PAN_BIND_SAMPLER_VIEW) != 0))
      return false;
   if (info->bytes_per_block != desc->block.bits / 8)
      return false;
   if ((info->render_target || info->depth_stencil) &&
       info->tib_size != pan_format_tib_size(pipe, info->blendable_hw))
      return false;
   return true;
}

static void
cross_formats(void)
{
   for (unsigned i = 0; i < mmt_all_pixel_formats_count; i++) {
      struct mmt_pixel_format_info info;
      mmt_pixel_format(mmt_all_pixel_formats[i], &info);
      CHECK(check_format_against_mesa(&info), "format %u diverged from Mesa pan_pipe_format_v6",
            mmt_all_pixel_formats[i]);
      if (info.supported && info.msaa) {
         unsigned max_msaa = pan_get_max_msaa(6, 8192, 8, info.tib_size);
         uint32_t expected = 1u | 4u | (max_msaa >= 8 ? 8u : 0u) | (max_msaa >= 16 ? 16u : 0u);
         CHECK(mmt_pixel_format_msaa_sample_counts(&info) == expected,
               "format %u MSAA sample counts mismatch", mmt_all_pixel_formats[i]);
      }
   }

   /* Mutation checks on BGRA8Unorm_sRGB. */
   struct mmt_pixel_format_info orig, mut;
   CHECK(mmt_pixel_format(MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB, &orig) &&
            check_format_against_mesa(&orig),
         "BGRA8_SRGB baseline");

   mut = orig;
   mut.tex_format_word ^= 1u << 20; /* drop sRGB bit */
   CHECK(!check_format_against_mesa(&mut), "mutation: dropped sRGB bit must fail");

   mut = orig;
   mut.swizzle ^= 0x7u; /* corrupt swizzle */
   CHECK(!check_format_against_mesa(&mut), "mutation: corrupted swizzle must fail");

   mut = orig;
   mut.internal_format = 0; /* corrupt blendable internal format */
   CHECK(!check_format_against_mesa(&mut), "mutation: corrupted internal_format must fail");
}

/* ---- 2. Blend random-colour evaluator + genxml unpack + mutations --------------------------------------------- */

static uint32_t
xorshift32(uint32_t *state)
{
   uint32_t x = *state;
   x ^= x << 13;
   x ^= x >> 17;
   x ^= x << 5;
   *state = x;
   return x;
}

static float
rand01(uint32_t *state)
{
   return (float)(xorshift32(state) & 0xffffu) / 65535.0f;
}

static void
eval_metal_factor(uint32_t factor, const float src[4], const float dst[4], float out[4])
{
   switch (factor) {
   case MMT_MTL_BLEND_FACTOR_ZERO:
      out[0] = out[1] = out[2] = out[3] = 0.0f;
      break;
   case MMT_MTL_BLEND_FACTOR_ONE:
      out[0] = out[1] = out[2] = out[3] = 1.0f;
      break;
   case MMT_MTL_BLEND_FACTOR_SOURCE_COLOR:
      for (int i = 0; i < 4; i++) out[i] = src[i];
      break;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_COLOR:
      for (int i = 0; i < 4; i++) out[i] = 1.0f - src[i];
      break;
   case MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA:
      out[0] = out[1] = out[2] = out[3] = src[3];
      break;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA:
      out[0] = out[1] = out[2] = out[3] = 1.0f - src[3];
      break;
   case MMT_MTL_BLEND_FACTOR_DESTINATION_COLOR:
      for (int i = 0; i < 4; i++) out[i] = dst[i];
      break;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_DESTINATION_COLOR:
      for (int i = 0; i < 4; i++) out[i] = 1.0f - dst[i];
      break;
   case MMT_MTL_BLEND_FACTOR_DESTINATION_ALPHA:
      out[0] = out[1] = out[2] = out[3] = dst[3];
      break;
   case MMT_MTL_BLEND_FACTOR_ONE_MINUS_DESTINATION_ALPHA:
      out[0] = out[1] = out[2] = out[3] = 1.0f - dst[3];
      break;
   default:
      out[0] = out[1] = out[2] = out[3] = 0.0f;
      break;
   }
}

static float
eval_metal_op(uint32_t op, float s, float fs, float d, float fd)
{
   switch (op) {
   case MMT_MTL_BLEND_OPERATION_ADD: return s * fs + d * fd;
   case MMT_MTL_BLEND_OPERATION_SUBTRACT: return s * fs - d * fd;
   case MMT_MTL_BLEND_OPERATION_REVERSE_SUBTRACT: return d * fd - s * fs;
   default: return 0.0f;
   }
}

static void
eval_metal_blend(bool enable, uint32_t rgb_op, uint32_t rgb_src, uint32_t rgb_dst,
                 uint32_t a_op, uint32_t a_src, uint32_t a_dst, uint32_t write_mask,
                 const float src[4], const float dst[4], float out[4])
{
   float fs[4], fd[4], fa_s[4], fa_d[4];
   if (!enable) {
      for (int i = 0; i < 4; i++) out[i] = src[i];
   } else {
      eval_metal_factor(rgb_src, src, dst, fs);
      eval_metal_factor(rgb_dst, src, dst, fd);
      eval_metal_factor(a_src, src, dst, fa_s);
      eval_metal_factor(a_dst, src, dst, fa_d);
      for (int i = 0; i < 3; i++)
         out[i] = eval_metal_op(rgb_op, src[i], fs[i], dst[i], fd[i]);
      out[3] = eval_metal_op(a_op, src[3], fa_s[3], dst[3], fa_d[3]);
   }
   /* Metal MTLColorWriteMask: Alpha=1, Blue=2, Green=4, Red=8. */
   const uint32_t mask_bits[4] = {
      MMT_MTL_COLOR_WRITE_MASK_RED,
      MMT_MTL_COLOR_WRITE_MASK_GREEN,
      MMT_MTL_COLOR_WRITE_MASK_BLUE,
      MMT_MTL_COLOR_WRITE_MASK_ALPHA,
   };
   for (int i = 0; i < 4; i++) {
      if (!(write_mask & mask_bits[i]))
         out[i] = dst[i];
   }
}

static float
eval_mali_func(const struct MALI_BLEND_FUNCTION *fn, float s, float d, float sa, float da)
{
   float a = 0.0f, b = 0.0f, c = 0.0f;
   switch (fn->a) {
   case MALI_BLEND_OPERAND_A_ZERO: a = 0.0f; break;
   case MALI_BLEND_OPERAND_A_SRC: a = s; break;
   case MALI_BLEND_OPERAND_A_DEST: a = d; break;
   default: break;
   }
   if (fn->negate_a)
      a = -a;

   switch (fn->b) {
   case MALI_BLEND_OPERAND_B_SRC: b = s; break;
   case MALI_BLEND_OPERAND_B_DEST: b = d; break;
   case MALI_BLEND_OPERAND_B_SRC_PLUS_DEST: b = s + d; break;
   case MALI_BLEND_OPERAND_B_SRC_MINUS_DEST: b = s - d; break;
   default: break;
   }
   if (fn->negate_b)
      b = -b;

   switch (fn->c) {
   case MALI_BLEND_OPERAND_C_ZERO: c = 0.0f; break;
   case MALI_BLEND_OPERAND_C_SRC: c = s; break;
   case MALI_BLEND_OPERAND_C_DEST: c = d; break;
   case MALI_BLEND_OPERAND_C_SRC_X_2: c = 2.0f * s; break;
   case MALI_BLEND_OPERAND_C_SRC_ALPHA: c = sa; break;
   case MALI_BLEND_OPERAND_C_DEST_ALPHA: c = da; break;
   default: break;
   }
   if (fn->invert_c)
      c = 1.0f - c;

   return a + b * c;
}

static bool
check_mali_blend_against_metal(bool enable, uint32_t rgb_op, uint32_t rgb_src, uint32_t rgb_dst,
                               uint32_t a_op, uint32_t a_src, uint32_t a_dst, uint32_t write_mask,
                               uint32_t equation_word, uint32_t *rng)
{
   struct mali_blend_equation_packed packed = { .opaque = { equation_word } };
   struct MALI_BLEND_EQUATION eq;
   MALI_BLEND_EQUATION_unpack(&packed, &eq);

   for (int t = 0; t < 4; t++) {
      float src[4] = { rand01(rng), rand01(rng), rand01(rng), rand01(rng) };
      float dst[4] = { rand01(rng), rand01(rng), rand01(rng), rand01(rng) };
      float mtl_out[4], mali_out[4];

      eval_metal_blend(enable, rgb_op, rgb_src, rgb_dst, a_op, a_src, a_dst, write_mask, src, dst,
                       mtl_out);

      for (int i = 0; i < 4; i++) {
         if (eq.color_mask & (1u << i)) {
            mali_out[i] =
               eval_mali_func(i < 3 ? &eq.rgb : &eq.alpha, src[i], dst[i], src[3], dst[3]);
         } else {
            mali_out[i] = dst[i];
         }
         if (fabsf(mtl_out[i] - mali_out[i]) > 1e-4f)
            return false;
      }
   }
   return true;
}

static void
cross_blend(void)
{
   uint32_t rng = 0x12345678u;
   unsigned ff_tested = 0;

   const uint32_t masks[] = {
      MMT_MTL_COLOR_WRITE_MASK_NONE,
      MMT_MTL_COLOR_WRITE_MASK_RED,
      MMT_MTL_COLOR_WRITE_MASK_ALPHA,
      MMT_MTL_COLOR_WRITE_MASK_RED | MMT_MTL_COLOR_WRITE_MASK_BLUE,
      MMT_MTL_COLOR_WRITE_MASK_ALL,
   };

   for (uint32_t op = 0; op <= MMT_MTL_BLEND_OPERATION_REVERSE_SUBTRACT; op++) {
      for (uint32_t sf = 0; sf <= MMT_MTL_BLEND_FACTOR_ONE_MINUS_DESTINATION_ALPHA; sf++) {
         for (uint32_t df = 0; df <= MMT_MTL_BLEND_FACTOR_ONE_MINUS_DESTINATION_ALPHA; df++) {
            for (unsigned mi = 0; mi < sizeof(masks) / sizeof(masks[0]); mi++) {
               struct mmt_blend_result res;
               CHECK(mmt_blend_translate(true, op, sf, df, op, sf, df, masks[mi], true, false,
                                         &res),
                     "blend translate");
               if (!res.needs_shader) {
                  ff_tested++;
                  CHECK(check_mali_blend_against_metal(true, op, sf, df, op, sf, df, masks[mi],
                                                       res.equation_word, &rng),
                        "random color mismatch op=%u sf=%u df=%u mask=%u", op, sf, df, masks[mi]);
               }
            }
         }
      }
   }
   CHECK(ff_tested > 500, "expected >500 fixed-function blend combos tested, got %u", ff_tested);

   /* 2*src*dst special Bifrost encoding check. */
   struct mmt_blend_result two_src;
   CHECK(mmt_blend_translate(true,
                             MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_DESTINATION_COLOR,
                             MMT_MTL_BLEND_FACTOR_SOURCE_COLOR,
                             MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_DESTINATION_ALPHA,
                             MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA,
                             MMT_MTL_COLOR_WRITE_MASK_ALL, true, false, &two_src) &&
            !two_src.needs_shader &&
            check_mali_blend_against_metal(true,
                                           MMT_MTL_BLEND_OPERATION_ADD,
                                           MMT_MTL_BLEND_FACTOR_DESTINATION_COLOR,
                                           MMT_MTL_BLEND_FACTOR_SOURCE_COLOR,
                                           MMT_MTL_BLEND_OPERATION_ADD,
                                           MMT_MTL_BLEND_FACTOR_DESTINATION_ALPHA,
                                           MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA,
                                           MMT_MTL_COLOR_WRITE_MASK_ALL,
                                           two_src.equation_word, &rng),
         "2*src*dest Bifrost encoding");

   /* Mutation checks on premultiplied over. */
   struct mmt_blend_result over;
   CHECK(mmt_blend_translate(true, 0, MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                             0, MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                             MMT_MTL_COLOR_WRITE_MASK_RED | MMT_MTL_COLOR_WRITE_MASK_GREEN,
                             true, false, &over) &&
            !over.needs_shader,
         "over RG");

   struct mali_blend_equation_packed p = { .opaque = { over.equation_word } };
   struct MALI_BLEND_EQUATION eq;
   MALI_BLEND_EQUATION_unpack(&p, &eq);
   eq.rgb.invert_c = !eq.rgb.invert_c;
   struct mali_blend_equation_packed bad;
   MALI_BLEND_EQUATION_pack(&bad, &eq);
   CHECK(!check_mali_blend_against_metal(true, 0, MMT_MTL_BLEND_FACTOR_ONE,
                                         MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                                         0, MMT_MTL_BLEND_FACTOR_ONE,
                                         MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                                         MMT_MTL_COLOR_WRITE_MASK_RED | MMT_MTL_COLOR_WRITE_MASK_GREEN,
                                         bad.opaque[0], &rng),
         "mutation: flipped invert_c must fail");

   MALI_BLEND_EQUATION_unpack(&p, &eq);
   eq.color_mask = 0x8u; /* swapped R/A */
   MALI_BLEND_EQUATION_pack(&bad, &eq);
   CHECK(!check_mali_blend_against_metal(true, 0, MMT_MTL_BLEND_FACTOR_ONE,
                                         MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                                         0, MMT_MTL_BLEND_FACTOR_ONE,
                                         MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                                         MMT_MTL_COLOR_WRITE_MASK_RED | MMT_MTL_COLOR_WRITE_MASK_GREEN,
                                         bad.opaque[0], &rng),
         "mutation: wrong color_mask bit order must fail");
}

/* ---- 3. Depth/stencil genxml round-trip + mutations ----------------------------------------------------------- */

static bool
check_depth_unpacked(const struct mmt_depth_stencil_state *ds, uint32_t depth_cmp, bool depth_write,
                     bool clip, uint8_t front_wmask, uint8_t back_wmask, uint8_t front_rmask,
                     uint32_t front_cmp)
{
   struct mali_multisample_misc_packed msp = { .opaque = { ds->multisample_misc } };
   struct MALI_MULTISAMPLE_MISC ms;
   MALI_MULTISAMPLE_MISC_unpack(&msp, &ms);

   struct mali_stencil_mask_misc_packed smp = { .opaque = { ds->stencil_mask_misc } };
   struct MALI_STENCIL_MASK_MISC sm;
   MALI_STENCIL_MASK_MISC_unpack(&smp, &sm);

   struct mali_stencil_packed sfp = { .opaque = { ds->stencil_front } };
   struct MALI_STENCIL sf;
   MALI_STENCIL_unpack(&sfp, &sf);

   return ms.depth_function == (enum mali_func)depth_cmp &&
          ms.depth_write_mask == depth_write &&
          ms.fixed_function_near_discard == clip &&
          ms.fixed_function_far_discard == clip &&
          ms.fixed_function_depth_range_fixed == clip &&
          ms.shader_depth_range_fixed == true &&
          sm.stencil_enable == ds->stencil_enable &&
          sm.stencil_mask_front == front_wmask &&
          sm.stencil_mask_back == back_wmask &&
          sf.mask == front_rmask &&
          sf.compare_function == (enum mali_func)front_cmp;
}

static void
cross_depth(void)
{
   /* Verify enum mali_func order matches MTLCompareFunction. */
   CHECK((int)MMT_MTL_COMPARE_FUNCTION_NEVER == MALI_FUNC_NEVER &&
            (int)MMT_MTL_COMPARE_FUNCTION_LESS == MALI_FUNC_LESS &&
            (int)MMT_MTL_COMPARE_FUNCTION_EQUAL == MALI_FUNC_EQUAL &&
            (int)MMT_MTL_COMPARE_FUNCTION_LESS_EQUAL == MALI_FUNC_LEQUAL &&
            (int)MMT_MTL_COMPARE_FUNCTION_GREATER == MALI_FUNC_GREATER &&
            (int)MMT_MTL_COMPARE_FUNCTION_NOT_EQUAL == MALI_FUNC_NOT_EQUAL &&
            (int)MMT_MTL_COMPARE_FUNCTION_GREATER_EQUAL == MALI_FUNC_GEQUAL &&
            (int)MMT_MTL_COMPARE_FUNCTION_ALWAYS == MALI_FUNC_ALWAYS,
         "MTLCompareFunction != mali_func");

   struct mmt_depth_stencil_state ds;
   CHECK(mmt_depth_stencil_translate(MMT_MTL_COMPARE_FUNCTION_LESS_EQUAL, true,
                                     true, MMT_MTL_COMPARE_FUNCTION_EQUAL,
                                     MMT_MTL_STENCIL_OPERATION_KEEP,
                                     MMT_MTL_STENCIL_OPERATION_INCREMENT_WRAP,
                                     MMT_MTL_STENCIL_OPERATION_REPLACE, 0xf0, 0x0f,
                                     true, MMT_MTL_COMPARE_FUNCTION_NOT_EQUAL,
                                     MMT_MTL_STENCIL_OPERATION_ZERO,
                                     MMT_MTL_STENCIL_OPERATION_INVERT,
                                     MMT_MTL_STENCIL_OPERATION_DECREMENT_CLAMP, 0xaa, 0x55,
                                     1.0f, 2.0f, 0.0f, true, false,
                                     MMT_MTL_DEPTH_CLIP_MODE_CLIP, &ds),
         "ds translate");
   CHECK(check_depth_unpacked(&ds, MMT_MTL_COMPARE_FUNCTION_LESS_EQUAL, true, true,
                              0x0f, 0x55, 0xf0, MMT_MTL_COMPARE_FUNCTION_EQUAL),
         "ds genxml round-trip");

   /* Clamp mode check. */
   struct mmt_depth_stencil_state ds_clamp;
   CHECK(mmt_depth_stencil_translate(MMT_MTL_COMPARE_FUNCTION_LESS, false,
                                     false, 7, 0, 0, 0, 0, 0,
                                     false, 7, 0, 0, 0, 0, 0,
                                     0, 0, 0, false, true,
                                     MMT_MTL_DEPTH_CLIP_MODE_CLAMP, &ds_clamp) &&
            check_depth_unpacked(&ds_clamp, MMT_MTL_COMPARE_FUNCTION_LESS, false, false,
                                 0, 0, 0, MMT_MTL_COMPARE_FUNCTION_ALWAYS),
         "ds clamp mode genxml round-trip");

   /* Mutation check: invert fixed_function_depth_range_fixed. */
   struct mmt_depth_stencil_state mut = ds;
   struct mali_multisample_misc_packed msp = { .opaque = { mut.multisample_misc } };
   struct MALI_MULTISAMPLE_MISC ms;
   MALI_MULTISAMPLE_MISC_unpack(&msp, &ms);
   ms.fixed_function_depth_range_fixed = !ms.fixed_function_depth_range_fixed;
   MALI_MULTISAMPLE_MISC_pack(&msp, &ms);
   mut.multisample_misc = msp.opaque[0];
   CHECK(!check_depth_unpacked(&mut, MMT_MTL_COMPARE_FUNCTION_LESS_EQUAL, true, true,
                               0x0f, 0x55, 0xf0, MMT_MTL_COMPARE_FUNCTION_EQUAL),
         "mutation: inverted fixed_function_depth_range_fixed must fail");
}

/* ---- 4. Sampler genxml round-trip + mutations ----------------------------------------------------------------- */

static bool
check_sampler_unpacked(const struct mmt_sampler_desc *s, bool min_nearest, bool mag_nearest,
                       enum mali_mipmap_mode mip, enum mali_func cmp, uint32_t border_a_bits,
                       bool rne)
{
   struct mali_sampler_packed packed;
   memcpy(packed.opaque, s->opaque, sizeof(packed.opaque));
   struct MALI_SAMPLER u;
   MALI_SAMPLER_unpack(&packed, &u);

   return u.minify_nearest == min_nearest &&
          u.magnify_nearest == mag_nearest &&
          u.mipmap_mode == mip &&
          u.compare_function == cmp &&
          u.border_color_a == border_a_bits &&
          u.round_to_nearest_even == rne;
}

static void
cross_sampler(void)
{
   struct mmt_sampler_desc s;
   CHECK(mmt_sampler_translate(MMT_MTL_SAMPLER_FILTER_LINEAR,
                               MMT_MTL_SAMPLER_FILTER_LINEAR,
                               MMT_MTL_SAMPLER_MIP_FILTER_LINEAR,
                               MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_BORDER_COLOR,
                               MMT_MTL_SAMPLER_ADDRESS_REPEAT,
                               MMT_MTL_SAMPLER_ADDRESS_MIRROR_REPEAT,
                               MMT_MTL_COMPARE_FUNCTION_LESS,
                               1.0f, 8.0f, 0.5f, 1,
                               MMT_MTL_SAMPLER_BORDER_COLOR_OPAQUE_BLACK,
                               true, &s),
         "sampler translate");
   /* Compare LESS flips to GREATER; opaque black alpha is 1.0f = 0x3f800000. */
   CHECK(check_sampler_unpacked(&s, false, false, MALI_MIPMAP_MODE_TRILINEAR, MALI_FUNC_GREATER,
                                0x3f800000u, true),
         "sampler genxml round-trip");

   /* Nearest/nearest disables round_to_nearest_even; NotMipmapped sets lods to 0. */
   struct mmt_sampler_desc sn;
   CHECK(mmt_sampler_translate(MMT_MTL_SAMPLER_FILTER_NEAREST,
                               MMT_MTL_SAMPLER_FILTER_NEAREST,
                               MMT_MTL_SAMPLER_MIP_FILTER_NOT_MIPMAPPED,
                               MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_ZERO,
                               MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_ZERO,
                               MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_ZERO,
                               MMT_MTL_COMPARE_FUNCTION_NEVER,
                               3.0f, 9.0f, 0.0f, 1,
                               MMT_MTL_SAMPLER_BORDER_COLOR_OPAQUE_WHITE,
                               true, &sn),
         "sampler nearest");
   CHECK(check_sampler_unpacked(&sn, true, true, MALI_MIPMAP_MODE_NONE, MALI_FUNC_NEVER,
                                0x00000000u, false),
         "nearest/clamp_to_zero genxml round-trip");

   /* Mutation checks: unflip compare func; use 0xff instead of 1.0f for border alpha. */
   struct mmt_sampler_desc mut = s;
   struct mali_sampler_packed packed;
   memcpy(packed.opaque, mut.opaque, sizeof(packed.opaque));
   struct MALI_SAMPLER u;
   MALI_SAMPLER_unpack(&packed, &u);
   u.compare_function = MALI_FUNC_LESS;
   MALI_SAMPLER_pack(&packed, &u);
   memcpy(mut.opaque, packed.opaque, sizeof(mut.opaque));
   CHECK(!check_sampler_unpacked(&mut, false, false, MALI_MIPMAP_MODE_TRILINEAR, MALI_FUNC_GREATER,
                                 0x3f800000u, true),
         "mutation: unflipped compare func must fail");

   memcpy(packed.opaque, s.opaque, sizeof(packed.opaque));
   MALI_SAMPLER_unpack(&packed, &u);
   u.border_color_a = 0xffu;
   MALI_SAMPLER_pack(&packed, &u);
   memcpy(mut.opaque, packed.opaque, sizeof(mut.opaque));
   CHECK(!check_sampler_unpacked(&mut, false, false, MALI_MIPMAP_MODE_TRILINEAR, MALI_FUNC_GREATER,
                                 0x3f800000u, true),
         "mutation: 8-bit 0xff border color must fail");
}

/* ---- 5. Raster/viewport genxml round-trip + mutations --------------------------------------------------------- */

static bool
check_viewport_unpacked(const struct mmt_viewport *vp, uint32_t minx, uint32_t miny,
                        uint32_t maxx, uint32_t maxy, float minz, float maxz)
{
   struct mali_viewport_packed packed;
   memcpy(packed.opaque, vp->viewport_desc, sizeof(packed.opaque));
   struct MALI_VIEWPORT u;
   MALI_VIEWPORT_unpack(&packed, &u);

   return vp->scale[1] < 0.0f &&
          u.scissor_minimum_x == minx && u.scissor_minimum_y == miny &&
          u.scissor_maximum_x == maxx && u.scissor_maximum_y == maxy &&
          fabsf(u.minimum_z - minz) < 1e-5f && fabsf(u.maximum_z - maxz) < 1e-5f;
}

static void
cross_raster(void)
{
   uint32_t mode = 0, idx = 0;
   CHECK(mmt_draw_mode(MMT_MTL_PRIMITIVE_TYPE_LINE_STRIP, &mode) &&
            mode == MALI_DRAW_MODE_LINE_STRIP,
         "LINE_STRIP mismatch");
   CHECK(mmt_draw_mode(MMT_MTL_PRIMITIVE_TYPE_TRIANGLE, &mode) &&
            mode == MALI_DRAW_MODE_TRIANGLES,
         "TRIANGLE mismatch");
   CHECK(mmt_index_type(MMT_MTL_INDEX_TYPE_UINT16, &idx) && idx == MALI_INDEX_TYPE_UINT16,
         "UINT16 mismatch");
   CHECK(mmt_index_type(MMT_MTL_INDEX_TYPE_UINT32, &idx) && idx == MALI_INDEX_TYPE_UINT32,
         "UINT32 mismatch");

   struct mmt_viewport vp;
   CHECK(mmt_viewport_translate(0, 0, 256, 128, 0.0, 1.0, true, 16, 24, 64, 32, 256, 128, &vp),
         "vp translate");
   CHECK(check_viewport_unpacked(&vp, 16, 24, 79, 55, 0.0f, 1.0f), "viewport genxml round-trip");

   /* Mutation: positive scale.y or Y-flipped scissor. */
   struct mmt_viewport mut = vp;
   mut.scale[1] = -mut.scale[1];
   CHECK(!check_viewport_unpacked(&mut, 16, 24, 79, 55, 0.0f, 1.0f),
         "mutation: positive scale.y must fail");

   mut = vp;
   struct mali_viewport_packed packed;
   memcpy(packed.opaque, mut.viewport_desc, sizeof(packed.opaque));
   struct MALI_VIEWPORT u;
   MALI_VIEWPORT_unpack(&packed, &u);
   u.scissor_minimum_y = 128 - (24 + 32);
   MALI_VIEWPORT_pack(&packed, &u);
   memcpy(mut.viewport_desc, packed.opaque, sizeof(mut.viewport_desc));
   CHECK(!check_viewport_unpacked(&mut, 16, 24, 79, 55, 0.0f, 1.0f),
         "mutation: Y-flipped scissor must fail");
}

/* ---- 6. Render pass clear colour cross-check against Mesa pan_pack_color -------------------------------------- */

static void
cross_pass(void)
{
   const uint32_t fmts[] = {
      MMT_MTL_PIXEL_FORMAT_A8_UNORM,
      MMT_MTL_PIXEL_FORMAT_R8_UNORM,
      MMT_MTL_PIXEL_FORMAT_RG8_UNORM,
      MMT_MTL_PIXEL_FORMAT_B5G6R5_UNORM,
      MMT_MTL_PIXEL_FORMAT_ABGR4_UNORM,
      MMT_MTL_PIXEL_FORMAT_BGR5A1_UNORM,
      MMT_MTL_PIXEL_FORMAT_RGBA8_UNORM,
      MMT_MTL_PIXEL_FORMAT_RGBA8_UNORM_SRGB,
      MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM,
      MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM_SRGB,
      MMT_MTL_PIXEL_FORMAT_RGB10A2_UNORM,
      MMT_MTL_PIXEL_FORMAT_BGR10A2_UNORM,
      MMT_MTL_PIXEL_FORMAT_RG11B10_FLOAT,
      MMT_MTL_PIXEL_FORMAT_R16_FLOAT,
      MMT_MTL_PIXEL_FORMAT_RGBA16_FLOAT,
      MMT_MTL_PIXEL_FORMAT_R32_FLOAT,
      MMT_MTL_PIXEL_FORMAT_RGBA32_FLOAT,
      MMT_MTL_PIXEL_FORMAT_R8_UINT,
   };
   const float col[4] = { 0.41875f, 0.25f, 0.75f, 0.9f };

   for (unsigned i = 0; i < sizeof(fmts) / sizeof(fmts[0]); i++) {
      struct mmt_pass_attachment pa;
      CHECK(mmt_pass_attachment_translate(MMT_MTL_LOAD_ACTION_CLEAR, MMT_MTL_STORE_ACTION_STORE,
                                          fmts[i], 1, col, &pa) &&
               pa.supported,
            "pass clear fmt %u", fmts[i]);

      enum pipe_format pipe = (enum pipe_format)mmt_pipe_format(fmts[i]);
      uint32_t mesa_clear[4] = { 0 };
      union pipe_color_union pcol;
      memcpy(pcol.f, col, sizeof(col));
      pan_pack_color(pan_blendable_formats_v6, mesa_clear, &pcol, pipe, false);
      CHECK(memcmp(pa.clear_value, mesa_clear, sizeof(mesa_clear)) == 0,
            "clear_value mismatch with Mesa pan_pack_color for fmt %u", fmts[i]);
   }

   /* Mutation check: dithered=true differs from dithered=false on ABGR4Unorm. */
   struct mmt_pass_attachment pa4;
   CHECK(mmt_pass_attachment_translate(MMT_MTL_LOAD_ACTION_CLEAR, MMT_MTL_STORE_ACTION_STORE,
                                       MMT_MTL_PIXEL_FORMAT_ABGR4_UNORM, 1, col, &pa4) &&
            pa4.supported,
         "ABGR4 clear");
   uint32_t dithered_clear[4] = { 0 };
   union pipe_color_union pcol;
   memcpy(pcol.f, col, sizeof(col));
   pan_pack_color(pan_blendable_formats_v6, dithered_clear, &pcol, PIPE_FORMAT_A4B4G4R4_UNORM, true);
   CHECK(memcmp(pa4.clear_value, dithered_clear, sizeof(dithered_clear)) != 0,
         "mutation: dithered clear must differ from undithered pan_fb clear");
}

void
mmt_test_mesa_cross(void)
{
   cross_formats();
   cross_blend();
   cross_depth();
   cross_sampler();
   cross_raster();
   cross_pass();
}
