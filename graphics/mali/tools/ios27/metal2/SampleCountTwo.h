// SPDX-License-Identifier: MIT
// tools/ios27/metal2/SampleCountTwo.h: two samples a pixel, made with four (NativeBridgeMetalFrontend.mm; on by default,
// SWEET_MTL2_MSAA2=0 turns it off). Plain C, no allocation; host test tests/msaa2-test.sh.
//
// Every Apple GPU takes 2, 4 (and 1) samples a pixel; the Mali-G72 under PanVK takes 1 and 4. Some programs ask for 2 and
// give up without it: the clownfish wallpaper (MercuryPosterExtension, phone 2, 13 Dec 2026: "MTLDevice does not support
// sampleCount: 2" -> "couldn't set up coordinator", a black poster and black previews in Settings > Wallpaper).
// So when the device has 4 and not 2, the device says yes to 2, and a texture, a render pass or a render pipeline of 2
// samples is made with 4. Everything of one program then has 4, so attachments and pipelines still match; a resolve
// (MultisampleResolve) averages four samples instead of two: the edges are smoother, nothing else changes. A device
// that has 2 itself, or has no 4, is left alone.
#ifndef SWEET_SAMPLE_COUNT_TWO_H
#define SWEET_SAMPLE_COUNT_TWO_H

// the switch: on unless the value is exactly "0"
static inline int
msaa2_on(const char *value)
{
	return !(value && value[0] == '0' && value[1] == 0);
}

// whether 2-sample requests are made with 4: the switch on, the device without 2 and with 4
static inline int
msaa2_promote(const char *value, int has2, int has4)
{
	return msaa2_on(value) && !has2 && has4;
}

// the sample count to make for a request of `n`
static inline unsigned long
msaa2_samples(unsigned long n, int promote)
{
	return promote && n == 2 ? 4 : n;
}

// supportsTextureSampleCount:(n), given the device's own answer `native` for n
static inline int
msaa2_supports(unsigned long n, int promote, int native)
{
	return promote && n == 2 ? 1 : native;
}

#endif
