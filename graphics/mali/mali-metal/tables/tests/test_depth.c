/* SPDX-License-Identifier: MIT */
#include "mmt_test.h"

void
mmt_test_depth(void)
{
   struct mmt_depth_stencil_state ds;

   /* Out-of-enum rejection. */
   CHECK(!mmt_depth_stencil_translate(8, true, false, 7, 0, 0, 0, 0, 0, false, 7, 0, 0, 0, 0, 0,
                                      0.0f, 0.0f, 0.0f, false, false, MMT_MTL_DEPTH_CLIP_MODE_CLIP, &ds),
         "bad depth compare");
   CHECK(!mmt_depth_stencil_translate(7, true, true, 8, 0, 0, 0, 0, 0, false, 7, 0, 0, 0, 0, 0,
                                      0.0f, 0.0f, 0.0f, false, false, MMT_MTL_DEPTH_CLIP_MODE_CLIP, &ds),
         "bad front func");
   CHECK(!mmt_depth_stencil_translate(7, true, true, 7, 8, 0, 0, 0, 0, false, 7, 0, 0, 0, 0, 0,
                                      0.0f, 0.0f, 0.0f, false, false, MMT_MTL_DEPTH_CLIP_MODE_CLIP, &ds),
         "bad front fail op");
   CHECK(!mmt_depth_stencil_translate(7, true, false, 7, 0, 0, 0, 0, 0, true, 7, 0, 0, 8, 0, 0,
                                      0.0f, 0.0f, 0.0f, false, false, MMT_MTL_DEPTH_CLIP_MODE_CLIP, &ds),
         "bad back pass op");
   CHECK(!mmt_depth_stencil_translate(7, true, false, 7, 0, 0, 0, 0, 0, false, 7, 0, 0, 0, 0, 0,
                                      0.0f, 0.0f, 0.0f, false, false, 2, &ds),
         "bad clip mode");

   /* Sweep all compare functions and stencil ops. */
   for (uint32_t cmp = 0; cmp <= MMT_MTL_COMPARE_FUNCTION_ALWAYS; cmp++) {
      for (uint32_t op = 0; op <= MMT_MTL_STENCIL_OPERATION_DECREMENT_WRAP; op++) {
         CHECK(mmt_depth_stencil_translate(cmp, true,
                                           true, cmp, op, op, op, 0xaa, 0x55,
                                           true, cmp, op, op, op, 0x33, 0xcc,
                                           1.5f, 2.0f, 0.0f, true, false,
                                           MMT_MTL_DEPTH_CLIP_MODE_CLIP, &ds),
               "ds cmp=%u op=%u", cmp, op);
         CHECK(ds.depth_test_enable == (cmp != MMT_MTL_COMPARE_FUNCTION_ALWAYS),
               "depth_test_enable mismatch");
         CHECK(ds.depth_write_enable && ds.stencil_enable, "write/stencil enable mismatch");
         CHECK(ds.depth_units == 3.0f && ds.depth_factor == 2.0f, "fixed-point depth bias 2x");
      }
   }

   /* Float depth bias is unscaled; disabled bias zeroes values. */
   CHECK(mmt_depth_stencil_translate(MMT_MTL_COMPARE_FUNCTION_LESS, true,
                                     false, 7, 0, 0, 0, 0, 0,
                                     false, 7, 0, 0, 0, 0, 0,
                                     1.5f, 2.0f, 0.25f, true, true,
                                     MMT_MTL_DEPTH_CLIP_MODE_CLAMP, &ds),
         "float depth bias");
   CHECK(ds.depth_units == 1.5f && ds.depth_factor == 2.0f && ds.depth_bias_clamp == 0.25f,
         "float depth bias unscaled");
   CHECK(!ds.stencil_enable && ds.stencil_front == ds.stencil_back, "disabled stencil");
}
