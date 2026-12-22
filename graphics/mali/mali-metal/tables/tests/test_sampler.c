/* SPDX-License-Identifier: MIT */
#include "mmt_test.h"

void
mmt_test_sampler(void)
{
   struct mmt_sampler_desc s;

   /* Out-of-range checks. */
   CHECK(!mmt_sampler_translate(2, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, true, &s), "bad min filter");
   CHECK(!mmt_sampler_translate(0, 2, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, true, &s), "bad mag filter");
   CHECK(!mmt_sampler_translate(0, 0, 3, 0, 0, 0, 0, 0, 0, 0, 1, 0, true, &s), "bad mip filter");
   CHECK(!mmt_sampler_translate(0, 0, 0, 6, 0, 0, 0, 0, 0, 0, 1, 0, true, &s), "bad s addr");
   CHECK(!mmt_sampler_translate(0, 0, 0, 0, 6, 0, 0, 0, 0, 0, 1, 0, true, &s), "bad t addr");
   CHECK(!mmt_sampler_translate(0, 0, 0, 0, 0, 6, 0, 0, 0, 0, 1, 0, true, &s), "bad r addr");
   CHECK(!mmt_sampler_translate(0, 0, 0, 0, 0, 0, 8, 0, 0, 0, 1, 0, true, &s), "bad compare");
   CHECK(!mmt_sampler_translate(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, true, &s), "aniso 0 invalid");
   CHECK(!mmt_sampler_translate(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 17, 0, true, &s), "aniso 17 invalid");
   CHECK(!mmt_sampler_translate(0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 3, true, &s), "bad border color");

   /* Sweep all filters, address modes, compare functions, border colors. */
   for (uint32_t minf = 0; minf <= MMT_MTL_SAMPLER_FILTER_LINEAR; minf++) {
      for (uint32_t magf = 0; magf <= MMT_MTL_SAMPLER_FILTER_LINEAR; magf++) {
         for (uint32_t mipf = 0; mipf <= MMT_MTL_SAMPLER_MIP_FILTER_LINEAR; mipf++) {
            for (uint32_t addr = 0; addr <= MMT_MTL_SAMPLER_ADDRESS_CLAMP_TO_BORDER_COLOR; addr++) {
               for (uint32_t cmp = 0; cmp <= MMT_MTL_COMPARE_FUNCTION_ALWAYS; cmp++) {
                  for (uint32_t bc = 0; bc <= MMT_MTL_SAMPLER_BORDER_COLOR_OPAQUE_WHITE; bc++) {
                     CHECK(mmt_sampler_translate(minf, magf, mipf, addr, addr, addr,
                                                 cmp, 0.0f, 8.0f, 0.5f, 1, bc, true, &s),
                           "sampler sweep failed");
                     CHECK(!s.anisotropy_unsupported && s.note == NULL, "aniso=1 is supported");
                  }
               }
            }
         }
      }
   }

   /* Anisotropy > 1 packs the descriptor and flags r0p1 advisory note. */
   CHECK(mmt_sampler_translate(1, 1, 2, 2, 2, 2, 0, 0.0f, 10.0f, 0.0f, 8, 0, true, &s),
         "aniso=8 translate");
   CHECK(s.anisotropy_unsupported && s.note != NULL, "aniso > 1 must flag r0p1 note");
}
