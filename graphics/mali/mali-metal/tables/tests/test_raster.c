/* SPDX-License-Identifier: MIT */
#include "mmt_test.h"

#include <math.h>

void
mmt_test_raster(void)
{
   uint32_t mode = 0, idx = 0;

   /* Every MTLPrimitiveType (0..4) and out-of-enum. */
   for (uint32_t p = 0; p <= MMT_MTL_PRIMITIVE_TYPE_TRIANGLE_STRIP; p++)
      CHECK(mmt_draw_mode(p, &mode), "primitive %u", p);
   CHECK(!mmt_draw_mode(5, &mode), "primitive 5 must fail");

   /* Every MTLIndexType (0..1) and out-of-enum. */
   CHECK(mmt_index_type(MMT_MTL_INDEX_TYPE_UINT16, &idx), "uint16");
   CHECK(mmt_index_type(MMT_MTL_INDEX_TYPE_UINT32, &idx), "uint32");
   CHECK(!mmt_index_type(2, &idx), "index type 2 must fail");

   /* Cull / winding / fill mode. */
   struct mmt_draw_state ds;
   for (uint32_t c = 0; c <= MMT_MTL_CULL_MODE_BACK; c++) {
      for (uint32_t w = 0; w <= MMT_MTL_WINDING_COUNTER_CLOCKWISE; w++) {
         for (uint32_t f = 0; f <= MMT_MTL_TRIANGLE_FILL_MODE_LINES; f++) {
            CHECK(mmt_draw_state_translate(c, w, f, true, &ds), "draw state c=%u w=%u f=%u", c, w, f);
            CHECK(ds.front_face_ccw == (w == MMT_MTL_WINDING_COUNTER_CLOCKWISE), "winding");
            CHECK(ds.cull_front == (c == MMT_MTL_CULL_MODE_FRONT), "cull_front");
            CHECK(ds.cull_back == (c == MMT_MTL_CULL_MODE_BACK), "cull_back");
            CHECK(ds.fill_unsupported == (f == MMT_MTL_TRIANGLE_FILL_MODE_LINES), "fill_unsupported");
         }
         /* Non-polygon primitives disable culling. */
         CHECK(mmt_draw_state_translate(MMT_MTL_CULL_MODE_BACK, w,
                                        MMT_MTL_TRIANGLE_FILL_MODE_FILL, false, &ds) &&
                  !ds.cull_front && !ds.cull_back,
               "non-polygon must not cull");
      }
   }
   CHECK(!mmt_draw_state_translate(3, 0, 0, true, &ds), "bad cull");
   CHECK(!mmt_draw_state_translate(0, 2, 0, true, &ds), "bad winding");
   CHECK(!mmt_draw_state_translate(0, 0, 2, true, &ds), "bad fill");

   /* Viewport + scissor: Metal NDC Y-up -> Mali top-left Y-down, NO scissor Y-flip. */
   struct mmt_viewport vp;
   CHECK(!mmt_viewport_translate(0, 0, 0, 100, 0, 1, false, 0, 0, 0, 0, 256, 128, &vp), "width=0");
   CHECK(!mmt_viewport_translate(0, 0, 100, -10, 0, 1, false, 0, 0, 0, 0, 256, 128, &vp), "height<0");
   CHECK(mmt_viewport_translate(10, 20, 200, 100, 0.25, 0.75,
                                true, 50, 30, 60, 40, 256, 128, &vp),
         "viewport translate");
   CHECK(!vp.empty, "non-empty scissor");
   CHECK(fabsf(vp.scale[0] - 100.0f) < 1e-5f && fabsf(vp.scale[1] - (-50.0f)) < 1e-5f &&
            fabsf(vp.scale[2] - 0.5f) < 1e-5f,
         "viewport scale");
   CHECK(fabsf(vp.offset[0] - 110.0f) < 1e-5f && fabsf(vp.offset[1] - 70.0f) < 1e-5f &&
            fabsf(vp.offset[2] - 0.25f) < 1e-5f,
         "viewport offset");
   /* Verify NDC top (+1) maps to y=20 and NDC bottom (-1) maps to y=120. */
   CHECK(fabsf(1.0f * vp.scale[1] + vp.offset[1] - 20.0f) < 1e-5f, "NDC +1 -> top");
   CHECK(fabsf(-1.0f * vp.scale[1] + vp.offset[1] - 120.0f) < 1e-5f, "NDC -1 -> bottom");
   /* Scissor (50,30,60,40) inside viewport (10,20,200,100) -> [50,109] x [30,69]. */
   CHECK(vp.scissor_min_x == 50 && vp.scissor_min_y == 30 &&
            vp.scissor_max_x == 109 && vp.scissor_max_y == 69,
         "scissor top-left inclusive bounds");

   /* Disjoint scissor -> empty. */
   CHECK(mmt_viewport_translate(0, 0, 100, 100, 0, 1, true, 120, 0, 10, 10, 256, 128, &vp) &&
            vp.empty,
         "disjoint scissor must report empty");
}
