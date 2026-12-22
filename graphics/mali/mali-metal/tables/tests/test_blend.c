/* SPDX-License-Identifier: MIT */
#include "mmt_test.h"

void
mmt_test_blend(void)
{
   struct mmt_blend_result res;

   /* Out-of-enum inputs must fail cleanly. */
   CHECK(!mmt_blend_translate(true, 5, 1, 0, 0, 1, 0, 15, true, false, &res), "bad rgb op");
   CHECK(!mmt_blend_translate(true, 0, 19, 0, 0, 1, 0, 15, true, false, &res), "bad rgb src");
   CHECK(!mmt_blend_translate(true, 0, 1, 19, 0, 1, 0, 15, true, false, &res), "bad rgb dst");
   CHECK(!mmt_blend_translate(true, 0, 1, 0, 5, 1, 0, 15, true, false, &res), "bad alpha op");
   CHECK(!mmt_blend_translate(true, 0, 1, 0, 0, 19, 0, 15, true, false, &res), "bad alpha src");
   CHECK(!mmt_blend_translate(true, 0, 1, 0, 0, 1, 19, 15, true, false, &res), "bad alpha dst");
   CHECK(!mmt_blend_translate(true, 0, 1, 0, 0, 1, 0, 16, true, false, &res), "bad write mask");

   /* CoreAnimation premultiplied over: (ONE, ONE_MINUS_SOURCE_ALPHA). */
   CHECK(mmt_blend_translate(true,
                             MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                             MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                             MMT_MTL_COLOR_WRITE_MASK_ALL, true, false, &res),
         "premultiplied over translate");
   CHECK(!res.needs_shader && !res.opaque && res.load_destination && res.mali_color_mask == 0xf,
         "premultiplied over should be fixed-function");

   /* On RGBA16Float (is_blendable_rt = false on Bifrost v6), non-opaque blend needs a shader. */
   CHECK(mmt_blend_translate(true,
                             MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                             MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_ALPHA,
                             MMT_MTL_COLOR_WRITE_MASK_ALL, false, true, &res),
         "float blend translate");
   CHECK(res.needs_shader && res.reason != NULL, "float non-opaque blend needs shader on v6");

   /* Blending disabled with full write mask is opaque even on float targets. */
   CHECK(mmt_blend_translate(false,
                             MMT_MTL_BLEND_OPERATION_MIN,
                             MMT_MTL_BLEND_FACTOR_BLEND_COLOR,
                             MMT_MTL_BLEND_FACTOR_SOURCE_1_COLOR,
                             MMT_MTL_BLEND_OPERATION_MAX,
                             MMT_MTL_BLEND_FACTOR_BLEND_ALPHA,
                             MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA_SATURATED,
                             MMT_MTL_COLOR_WRITE_MASK_ALL, false, true, &res),
         "disabled blend");
   CHECK(!res.needs_shader && res.opaque && !res.load_destination, "disabled blend is opaque");

   /* Write mask 0 writes nothing -> no shader. */
   CHECK(mmt_blend_translate(true,
                             MMT_MTL_BLEND_OPERATION_MIN,
                             MMT_MTL_BLEND_FACTOR_BLEND_COLOR,
                             MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_OPERATION_ADD,
                             MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_BLEND_FACTOR_ONE,
                             MMT_MTL_COLOR_WRITE_MASK_NONE, false, true, &res),
         "zero write mask");
   CHECK(!res.needs_shader && res.mali_color_mask == 0, "zero write mask needs no shader");

   /* Metal MTLColorWriteMask bit order: Alpha=1, Blue=2, Green=4, Red=8 -> Mali R=1, G=2, B=4, A=8. */
   CHECK(mmt_blend_translate(false, 0, 1, 0, 0, 1, 0, MMT_MTL_COLOR_WRITE_MASK_RED, true, false, &res) &&
            res.mali_color_mask == 1u && !res.opaque && res.load_destination,
         "RED write mask -> Mali bit 0");
   CHECK(mmt_blend_translate(false, 0, 1, 0, 0, 1, 0, MMT_MTL_COLOR_WRITE_MASK_GREEN, true, false, &res) &&
            res.mali_color_mask == 2u,
         "GREEN write mask -> Mali bit 1");
   CHECK(mmt_blend_translate(false, 0, 1, 0, 0, 1, 0, MMT_MTL_COLOR_WRITE_MASK_BLUE, true, false, &res) &&
            res.mali_color_mask == 4u,
         "BLUE write mask -> Mali bit 2");
   CHECK(mmt_blend_translate(false, 0, 1, 0, 0, 1, 0, MMT_MTL_COLOR_WRITE_MASK_ALPHA, true, false, &res) &&
            res.mali_color_mask == 8u,
         "ALPHA write mask -> Mali bit 3");

   /* Sweep all ops x all factors x all write masks (for blendable UNORM RT): every combo must succeed. */
   for (uint32_t op = 0; op <= MMT_MTL_BLEND_OPERATION_MAX; op++) {
      for (uint32_t sf = 0; sf <= MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_1_ALPHA; sf++) {
         for (uint32_t df = 0; df <= MMT_MTL_BLEND_FACTOR_ONE_MINUS_SOURCE_1_ALPHA; df++) {
            CHECK(mmt_blend_translate(true, op, sf, df, op, sf, df,
                                      MMT_MTL_COLOR_WRITE_MASK_ALL, true, false, &res),
                  "blend op=%u sf=%u df=%u", op, sf, df);
            if (op == MMT_MTL_BLEND_OPERATION_MIN || op == MMT_MTL_BLEND_OPERATION_MAX ||
                sf == MMT_MTL_BLEND_FACTOR_BLEND_COLOR || df == MMT_MTL_BLEND_FACTOR_BLEND_COLOR ||
                sf == MMT_MTL_BLEND_FACTOR_BLEND_ALPHA || df == MMT_MTL_BLEND_FACTOR_BLEND_ALPHA ||
                sf == MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA_SATURATED ||
                df == MMT_MTL_BLEND_FACTOR_SOURCE_ALPHA_SATURATED ||
                sf >= MMT_MTL_BLEND_FACTOR_SOURCE_1_COLOR ||
                df >= MMT_MTL_BLEND_FACTOR_SOURCE_1_COLOR) {
               CHECK(res.needs_shader && res.reason != NULL,
                     "op=%u sf=%u df=%u must require blend shader", op, sf, df);
            }
         }
      }
   }
}
