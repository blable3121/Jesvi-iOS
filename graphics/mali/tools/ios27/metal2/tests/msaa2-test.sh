#!/bin/sh
# SPDX-License-Identifier: MIT
# tools/ios27/metal2/tests/msaa2-test.sh: SampleCountTwo.h (2 samples a pixel made with 4 when the device has 4 and not 2; on
# by default, SWEET_MTL2_MSAA2=0 turns it off) under the address and undefined-behaviour sanitizers, the frontend's four sites,
# then each broken variant of the header, which must fail.
set -e
D=$(cd "$(dirname "$0")" && pwd)
M2=$(cd "$D/.." && pwd)
F=$M2/NativeBridgeMetalFrontend.mm
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
# the frontend uses it where a texture, a pass and a pipeline get their sample count, and answers the device query with it
for site in 'd.sampleCount,gMsaa2)' 'pass.samples=msaa2_samples(d.defaultRasterSampleCount,gMsaa2)' \
    'p->samples=msaa2_samples(d.rasterSampleCount,gMsaa2)' 'msaa2_promote(getenv("SWEET_MTL2_MSAA2")' \
    'class_replaceMethod(cls,@selector(supportsTextureSampleCount:)'; do
	grep -qF "$site" "$F" || { echo "msaa2: the frontend lost: $site"; exit 1; }
done
build() {   # $1 = directory holding SampleCountTwo.h, $2 = binary
	${CC:-cc} -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I"$1" "$D/msaa2_test.c" -o "$2"
}
build "$M2" "$tmp/t"
"$tmp/t"
n=0; caught=0
while IFS='|' read -r from to; do
	[ -n "$from" ] || continue
	n=$((n + 1)); mkdir -p "$tmp/m$n"
	sed "s/$from/$to/" "$M2/SampleCountTwo.h" > "$tmp/m$n/SampleCountTwo.h"
	if cmp -s "$M2/SampleCountTwo.h" "$tmp/m$n/SampleCountTwo.h"; then echo "variant $n: '$from' not found"; exit 1; fi
	build "$tmp/m$n" "$tmp/m$n/t"
	if "$tmp/m$n/t" > "$tmp/m$n/out" 2>&1; then echo "variant $n ($from -> $to): NOT caught"; else caught=$((caught + 1)); fi
done <<'VARIANTS'
value\[0\] == '0' \&\& value\[1\] == 0|value[0] == '0'
return !(value|return (value
\&\& !has2 \&\& has4|\&\& has2 + 1 \&\& has4
\&\& !has2 \&\& has4|\&\& !has2 \&\& has4 + 1
promote \&\& n == 2 ? 4 : n|promote + 1 \&\& n == 2 ? 4 : n
promote \&\& n == 2 ? 1 : native|promote \&\& n >= 2 ? 1 : native
promote \&\& n == 2 ? 1 : native|promote \&\& n == 3 ? 1 : native
VARIANTS
echo "msaa2: $caught of $n broken variants caught"
[ "$caught" = "$n" ]
