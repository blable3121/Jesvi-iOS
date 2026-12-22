/* SPDX-License-Identifier: MIT */
#include "mmt_test.h"

unsigned mmt_test_failures, mmt_test_checks;

int
main(void)
{
   mmt_test_format();
   mmt_test_blend();
   mmt_test_depth();
   mmt_test_sampler();
   mmt_test_raster();
   mmt_test_pass();
   mmt_test_mesa_cross();

   printf("mmt: %u checks, %u failures\n", mmt_test_checks, mmt_test_failures);
   return mmt_test_failures ? 1 : 0;
}
