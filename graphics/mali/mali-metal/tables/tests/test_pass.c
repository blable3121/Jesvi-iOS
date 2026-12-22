/* SPDX-License-Identifier: MIT */
#include "mmt_test.h"

void
mmt_test_pass(void)
{
   struct mmt_pass_attachment pa;
   const float red[4] = { 1.0f, 0.0f, 0.0f, 1.0f };

   /* Out-of-enum checks. */
   CHECK(!mmt_pass_attachment_translate(3, 1, MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, 1, red, &pa),
         "bad load");
   CHECK(!mmt_pass_attachment_translate(0, 6, MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, 1, red, &pa),
         "bad store");
   CHECK(!mmt_pass_attachment_translate(MMT_MTL_LOAD_ACTION_CLEAR, MMT_MTL_STORE_ACTION_STORE,
                                        MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, 1, NULL, &pa),
         "clear without color");

   /* Unsupported render target format. */
   CHECK(mmt_pass_attachment_translate(MMT_MTL_LOAD_ACTION_CLEAR, MMT_MTL_STORE_ACTION_STORE,
                                       MMT_MTL_PIXEL_FORMAT_ASTC_4X4_LDR, 1, red, &pa) &&
            !pa.supported && pa.reason != NULL,
         "ASTC render target must be unsupported");

   /* Sweep load x store on 1x and 4x BGRA8Unorm. */
   for (uint32_t load = 0; load <= MMT_MTL_LOAD_ACTION_CLEAR; load++) {
      for (uint32_t store = 0; store <= MMT_MTL_STORE_ACTION_CUSTOM_SAMPLE_DEPTH_STORE; store++) {
         CHECK(mmt_pass_attachment_translate(load, store, MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, 1,
                                             red, &pa),
               "1x load=%u store=%u", load, store);
         if (store == MMT_MTL_STORE_ACTION_STORE || store == MMT_MTL_STORE_ACTION_DONT_CARE)
            CHECK(pa.supported, "1x store=%u should be supported", store);
         else
            CHECK(!pa.supported && pa.reason != NULL, "1x store=%u must be unsupported", store);

         CHECK(mmt_pass_attachment_translate(load, store, MMT_MTL_PIXEL_FORMAT_BGRA8_UNORM, 4,
                                             red, &pa),
               "4x load=%u store=%u", load, store);
         if (store <= MMT_MTL_STORE_ACTION_STORE_AND_MULTISAMPLE_RESOLVE)
            CHECK(pa.supported, "4x store=%u should be supported", store);
         else
            CHECK(!pa.supported && pa.reason != NULL, "4x store=%u must be unsupported", store);
      }
   }

   /* Non-blendable RGBA16F cannot hardware-resolve MSAA on Bifrost v6. */
   CHECK(mmt_pass_attachment_translate(MMT_MTL_LOAD_ACTION_CLEAR,
                                       MMT_MTL_STORE_ACTION_MULTISAMPLE_RESOLVE,
                                       MMT_MTL_PIXEL_FORMAT_RGBA16_FLOAT, 4, red, &pa) &&
            !pa.supported && pa.reason != NULL,
         "RGBA16F MSAA resolve must be unsupported on v6");

   /* 1-byte and 2-byte raw clear replication (e.g., R8Uint / R16Float). */
   const float one[4] = { 1.0f, 0.0f, 0.0f, 1.0f };
   CHECK(mmt_pass_attachment_translate(MMT_MTL_LOAD_ACTION_CLEAR, MMT_MTL_STORE_ACTION_STORE,
                                       MMT_MTL_PIXEL_FORMAT_R16_FLOAT, 1, one, &pa) &&
            pa.supported && pa.clear_value[0] == 0x3c003c00u && pa.clear_value[1] == 0x3c003c00u,
         "R16Float clear value 1.0f must replicate 0x3c00 -> 0x3c003c00");

   /* Z/S pass translation + depth/stencil format role validation. */
   struct mmt_pass_zs zs;
   CHECK(mmt_pass_zs_translate(MMT_MTL_LOAD_ACTION_CLEAR, MMT_MTL_STORE_ACTION_DONT_CARE,
                               MMT_MTL_LOAD_ACTION_LOAD, MMT_MTL_STORE_ACTION_STORE,
                               MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8,
                               MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT_STENCIL8,
                               1, 1.0f, 0xff, &zs) &&
            zs.supported && zs.z_clear && !zs.z_write_enable && zs.s_preload && zs.s_write_enable,
         "ZS combined pass");
   CHECK(mmt_pass_zs_translate(0, 1, 0, 1, MMT_MTL_PIXEL_FORMAT_STENCIL8, 0, 1, 1.0f, 0, &zs) &&
            !zs.supported,
         "Stencil8 must be rejected as depth format");
   CHECK(mmt_pass_zs_translate(0, 1, 0, 1, 0, MMT_MTL_PIXEL_FORMAT_DEPTH32_FLOAT, 1, 1.0f, 0, &zs) &&
            !zs.supported,
         "Depth32Float must be rejected as stencil format");
}
