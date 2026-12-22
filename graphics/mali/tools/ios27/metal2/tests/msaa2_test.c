// SPDX-License-Identifier: MIT
// tools/ios27/metal2/tests/msaa2_test.c: SampleCountTwo.h, 2 samples a pixel made with 4 (msaa2-test.sh runs it and its
// broken variants).
#include <stdio.h>
#include "SampleCountTwo.h"

static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failed++; } } while (0)

int
main(void)
{
	// the switch: on unless exactly "0"
	CHECK(msaa2_on(NULL) == 1);
	CHECK(msaa2_on("") == 1);
	CHECK(msaa2_on("1") == 1);
	CHECK(msaa2_on("0") == 0);
	CHECK(msaa2_on("00") == 1);
	CHECK(msaa2_on("01") == 1);
	// promotion: on, no 2, has 4
	CHECK(msaa2_promote(NULL, 0, 1) == 1);
	CHECK(msaa2_promote("0", 0, 1) == 0);
	CHECK(msaa2_promote(NULL, 1, 1) == 0);   // the device has 2 itself
	CHECK(msaa2_promote(NULL, 0, 0) == 0);   // no 4 (mali-metal without MM_MSAA): nothing to make it with
	CHECK(msaa2_promote(NULL, 1, 0) == 0);
	// counts
	for (unsigned long n = 0; n <= 16; n++) {
		CHECK(msaa2_samples(n, 0) == n);
		CHECK(msaa2_samples(n, 1) == (n == 2 ? 4 : n));
	}
	// the answer to supportsTextureSampleCount:
	CHECK(msaa2_supports(2, 1, 0) == 1);
	CHECK(msaa2_supports(2, 0, 0) == 0);
	CHECK(msaa2_supports(2, 0, 1) == 1);
	CHECK(msaa2_supports(1, 1, 1) == 1);
	CHECK(msaa2_supports(4, 1, 1) == 1);
	CHECK(msaa2_supports(8, 1, 0) == 0);
	CHECK(msaa2_supports(3, 1, 0) == 0);
	CHECK(msaa2_supports(1, 1, 0) == 0);
	if (failed)
		return 1;
	printf("msaa2: ok\n");
	return 0;
}
