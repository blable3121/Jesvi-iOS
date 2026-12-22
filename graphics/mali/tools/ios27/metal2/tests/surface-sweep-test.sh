#!/bin/sh
# SPDX-License-Identifier: MIT
# tools/ios27/metal2/tests/surface-sweep-test.sh: SurfaceSweep.h (when the native frontend's IOSurface import cache lets
# go of an import nothing else holds; on by default, SWEET_MTL2_SURFACE_SWEEP=0 turns it off) under the address and undefined-behaviour sanitizers,
# then each broken variant of the header, which must fail.
set -e
D=$(cd "$(dirname "$0")" && pwd)
M2=$(cd "$D/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
build() {   # $1 = directory holding SurfaceSweep.h, $2 = binary
	${CC:-cc} -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I"$1" "$D/surface_sweep_test.c" -o "$2"
}
build "$M2" "$tmp/t"
"$tmp/t"
n=0; caught=0
while IFS='|' read -r from to; do
	[ -n "$from" ] || continue
	n=$((n + 1)); mkdir -p "$tmp/m$n"
	sed "s/$from/$to/" "$M2/SurfaceSweep.h" > "$tmp/m$n/SurfaceSweep.h"
	if cmp -s "$M2/SurfaceSweep.h" "$tmp/m$n/SurfaceSweep.h"; then echo "variant $n: '$from' not found"; exit 1; fi
	build "$tmp/m$n" "$tmp/m$n/t"
	if "$tmp/m$n/t" > "$tmp/m$n/out" 2>&1; then echo "variant $n ($from -> $to): NOT caught"; else caught=$((caught + 1)); fi
done <<'VARIANTS'
retain != 1|retain > 1
retain != 1|retain < 1
		\*alone = 0;|		;
now >= \*alone \&\& ||
now - \*alone >= after|now - *alone > after
\*alone = now ? now : 1;|*alone = now;
after == 0 ? SURFACE_SWEEP_DROP : SURFACE_SWEEP_WAIT|SURFACE_SWEEP_WAIT
\*last != 0 \&\& ||
now - \*last < every|now - *last <= every
\*last = now ? now : 1;|;
value\[0\] == '0' \&\& value\[1\] == 0|value[0] == '0'
return 0;|return 1;
? 2 : 1;|? 2 : 0;
VARIANTS
echo "surface-sweep: $caught of $n broken variants caught"
[ "$caught" = "$n" ]
