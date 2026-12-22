// SPDX-License-Identifier: MIT
// tools/ios27/metal2/tests/surface_sweep_test.c: SurfaceSweep.h, the rule by which the native frontend's IOSurface
// import cache lets go of an import nothing else holds (surface-sweep-test.sh runs it, and its broken variants).
#include <stdio.h>
#include <stdlib.h>
#include "SurfaceSweep.h"

static int failed;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failed++; } } while (0)

int
main(void)
{
	const uint64_t A = SURFACE_SWEEP_AFTER_NS, S = 1000000000ull * 100;
	// the switch: on (1) unless "0"; "2" adds the diagnostics
	CHECK(surface_sweep_mode(NULL) == 1);
	CHECK(surface_sweep_mode("") == 1);
	CHECK(surface_sweep_mode("1") == 1);
	CHECK(surface_sweep_mode("0") == 0);
	CHECK(surface_sweep_mode("2") == 2);
	CHECK(surface_sweep_mode("00") == 1);
	CHECK(surface_sweep_mode("20") == 1);
	CHECK(surface_sweep_mode("x") == 1);
	uint64_t alone = 0;

	// somebody else holds it: kept, no wait started
	CHECK(surface_sweep_step(2, &alone, S, A) == SURFACE_SWEEP_KEEP && alone == 0);
	CHECK(surface_sweep_step(7, &alone, S, A) == SURFACE_SWEEP_KEEP && alone == 0);
	// a count that is not one (0, negative: not a real count) keeps it
	CHECK(surface_sweep_step(0, &alone, S, A) == SURFACE_SWEEP_KEEP && alone == 0);
	CHECK(surface_sweep_step(-1, &alone, S, A) == SURFACE_SWEEP_KEEP && alone == 0);
	// alone: the wait starts, then runs out exactly at `after`
	CHECK(surface_sweep_step(1, &alone, S, A) == SURFACE_SWEEP_WAIT && alone == S);
	CHECK(surface_sweep_step(1, &alone, S + A / 2, A) == SURFACE_SWEEP_WAIT && alone == S);
	CHECK(surface_sweep_step(1, &alone, S + A - 1, A) == SURFACE_SWEEP_WAIT);
	CHECK(surface_sweep_step(1, &alone, S + A, A) == SURFACE_SWEEP_DROP);
	CHECK(surface_sweep_step(1, &alone, S + 5 * A, A) == SURFACE_SWEEP_DROP);
	// held again in between: the wait starts over
	alone = 0;
	CHECK(surface_sweep_step(1, &alone, S, A) == SURFACE_SWEEP_WAIT);
	CHECK(surface_sweep_step(2, &alone, S + A / 2, A) == SURFACE_SWEEP_KEEP && alone == 0);
	CHECK(surface_sweep_step(1, &alone, S + A, A) == SURFACE_SWEEP_WAIT && alone == S + A);
	CHECK(surface_sweep_step(1, &alone, S + A + A / 2, A) == SURFACE_SWEEP_WAIT);
	CHECK(surface_sweep_step(1, &alone, S + 2 * A, A) == SURFACE_SWEEP_DROP);
	// a clock that went back never lets go early
	alone = 0;
	CHECK(surface_sweep_step(1, &alone, S, A) == SURFACE_SWEEP_WAIT);
	CHECK(surface_sweep_step(1, &alone, S - 3 * A, A) == SURFACE_SWEEP_WAIT);
	// time 0 still starts a wait (0 means "not alone")
	alone = 0;
	CHECK(surface_sweep_step(1, &alone, 0, A) == SURFACE_SWEEP_WAIT && alone == 1);
	CHECK(surface_sweep_step(1, &alone, A, A) == SURFACE_SWEEP_WAIT);
	CHECK(surface_sweep_step(1, &alone, A + 1, A) == SURFACE_SWEEP_DROP);
	// after 0: let go at once
	alone = 0;
	CHECK(surface_sweep_step(1, &alone, S, 0) == SURFACE_SWEEP_DROP);

	// lookups sweep at most every `every`
	const uint64_t E = SURFACE_SWEEP_EVERY_NS;
	uint64_t last = 0;
	CHECK(surface_sweep_due(&last, S, E) == 1 && last == S);
	CHECK(surface_sweep_due(&last, S + 1, E) == 0 && last == S);
	CHECK(surface_sweep_due(&last, S + E - 1, E) == 0);
	CHECK(surface_sweep_due(&last, S + E, E) == 1 && last == S + E);
	CHECK(surface_sweep_due(&last, S + E + 1, E) == 0);
	// a clock that went back sweeps (and starts over from there)
	CHECK(surface_sweep_due(&last, S - E, E) == 1 && last == S - E);
	last = 0;
	CHECK(surface_sweep_due(&last, 0, E) == 1 && last == 1);

	// a cache of 48 film frames, each let go by its owner in turn 1/30 s apart, swept every 0.1 s from 0 to 5 s:
	// every one is let go, none before it has been alone for a second
	{
		uint64_t al[48] = { 0 }, gone[48] = { 0 };
		const uint64_t step = E;
		for (uint64_t t = S; t <= S + 5 * A; t += step) {
			for (int i = 0; i < 48; i++) {
				if (gone[i]) {
					continue;
				}
				const uint64_t released = S + (uint64_t)i * (A / 30);
				const long rc = t < released ? 2 : 1;
				if (surface_sweep_step(rc, &al[i], t, A) == SURFACE_SWEEP_DROP) {
					gone[i] = t;
					CHECK(t >= released + A);
				}
			}
		}
		for (int i = 0; i < 48; i++) {
			CHECK(gone[i] != 0 && gone[i] <= S + (uint64_t)i * (A / 30) + A + step);
		}
	}
	if (failed) {
		printf("surface-sweep: %d FAILED\n", failed);
		return 1;
	}
	printf("surface-sweep: all checks passed\n");
	return 0;
}
