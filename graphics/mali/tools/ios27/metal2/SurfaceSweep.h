// SPDX-License-Identifier: MIT
// tools/ios27/metal2/SurfaceSweep.h: when the native frontend's IOSurface import cache may let go of an import
// (NativeBridgeMetalFrontend.mm, surfaceBuffer; on by default, SWEET_MTL2_SURFACE_SWEEP=0 turns it off). Plain C, no allocation; host test
// tests/surface-sweep-test.sh.
//
// The cache keeps the last imports of IOSurfaces (their pages wired and mapped for the GPU) so that a surface drawn
// again is not imported again. Each entry holds its IOSurface. Without a sweep an entry goes only when newer imports
// push it out (48 entries or 96 MiB): a surface its owner and every other holder in the process have let go of stays
// alive for as long as nothing new is imported. In backboardd that is every frame of a film that reached the screen,
// up to 96 MiB of them, kept after the film is gone (phone 2, 13 Dec 2026: under mfc=5 they were the video codec
// block's frames, and its 16-piece pool ran dry in 40 s of Safari).
//
// The rule: an entry whose surface has no holder in the process but the entry (retain count 1) for `after`
// nanoseconds in a row is let go. A holder seen again restarts the wait (a surface looked up again each frame keeps its
// import). A retain count below 1 (not a real count) keeps the entry.
#ifndef SWEET_SURFACE_SWEEP_H
#define SWEET_SURFACE_SWEEP_H

#include <stdint.h>

enum {
	SURFACE_SWEEP_KEEP = 0, // somebody else holds the surface: kept, its wait cleared
	SURFACE_SWEEP_WAIT = 1, // held by the entry alone, not long enough yet: look again later
	SURFACE_SWEEP_DROP = 2, // held by the entry alone for `after`: let go
};

#define SURFACE_SWEEP_AFTER_NS  1000000000ull   // one second alone
#define SURFACE_SWEEP_EVERY_NS  100000000ull    // the cache looks at most this often from a lookup

// One entry: `retain` is its surface's retain count, `*alone` when it was first seen held by the entry alone (0: not
// alone), `now` the time. Returns SURFACE_SWEEP_*.
static inline int
surface_sweep_step(long retain, uint64_t *alone, uint64_t now, uint64_t after)
{
	if (retain != 1) {
		*alone = 0;
		return SURFACE_SWEEP_KEEP;
	}
	if (*alone == 0) {
		*alone = now ? now : 1;
		return after == 0 ? SURFACE_SWEEP_DROP : SURFACE_SWEEP_WAIT;
	}
	return now >= *alone && now - *alone >= after ? SURFACE_SWEEP_DROP : SURFACE_SWEEP_WAIT;
}

// SWEET_MTL2_SURFACE_SWEEP's value: 0 off, 2 the sweep with its diagnostics (SurfaceStats.h, SurfaceHolders.h), anything
// else (unset included) 1, the sweep alone: on by default (phone 2, 13 Dec 2026)
static inline int
surface_sweep_mode(const char *value)
{
	if (value && value[0] == '0' && value[1] == 0) {
		return 0;
	}
	return value && value[0] == '2' && value[1] == 0 ? 2 : 1;
}

// whether a lookup at `now` should sweep, given the last sweep at `*last` (updated when it says yes)
static inline int
surface_sweep_due(uint64_t *last, uint64_t now, uint64_t every)
{
	if (*last != 0 && now >= *last && now - *last < every) {
		return 0;
	}
	*last = now ? now : 1;
	return 1;
}

#endif
