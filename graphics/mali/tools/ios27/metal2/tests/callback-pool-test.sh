#!/bin/sh
# SPDX-License-Identifier: MIT
# tools/ios27/metal2/tests/callback-pool-test.sh: CallbackPool.h (an autorelease pool around the frontend's callbacks from
# the runtime's threads; on by default, SWEET_MTL2_CALLBACK_POOL=0 turns it off).
#   1. anywhere: the three callbacks (completed, scheduled, notified) run through callbackPoolRun under the switch, the
#      switch is read at one site, and nothing in the root's steps, the boot lines or the S9 build turns it off.
#   2. on macOS: the pool itself (callback_pool_test.mm), then broken variants of the header, each of which must fail.
#      Elsewhere step 2 says so and passes.
set -e
D=$(cd "$(dirname "$0")" && pwd); M=$D/..; R=$M/../../..; F=$M/NativeBridgeMetalFrontend.mm
for f in 'static void completed(void \*context) {' 'static void scheduled(void \*context) {' 'static void notified(void \*context,uint64_t value) {'; do
	grep -q "^${f}callbackPoolRun(callbackPoolOn(),^{" "$F" ||
		{ echo "FAIL: '$f' does not run through callbackPoolRun under the switch"; exit 1; }
done
[ "$(grep -c 'getenv("SWEET_MTL2_CALLBACK_POOL")' "$M/CallbackPool.h" "$F" | awk -F: '{s+=$2} END {print s}')" = 1 ] ||
	{ echo "FAIL: the switch must be read at one site"; exit 1; }
set=$(grep -rl 'SWEET_MTL2_CALLBACK_POOL=0' "$R/tools/ios27/fullroot" "$R/tools/ios27/cmdline" "$R/tools/ios27/s9" 2>/dev/null || true)
[ -z "$set" ] || { echo "FAIL: the switch is turned off by default in: $set"; exit 1; }
echo "callback-pool-test: the three runtime callbacks behind SWEET_MTL2_CALLBACK_POOL; on by default, no root step, boot line or S9 build turns it off"
if [ "$(uname)" != Darwin ]; then echo "callback-pool-test: the Objective-C part needs macOS (clang with ARC and Foundation): skipped"; exit 0; fi
W=${TMPDIR:-/tmp}/sb-callback-pool-test.$$; mkdir -p "$W/v"; trap 'rm -rf "$W"' EXIT
build() { clang++ -std=c++17 -x objective-c++ -fobjc-arc -O1 -Wall -Wextra -framework Foundation -I"$1" -o "$2" "$3" 2>"$W/err" || { cat "$W/err"; return 1; }; }
build "$M" "$W/t" "$D/callback_pool_test.mm"; "$W/t"
caught=0; total=0
for v in 's/  @autoreleasepool {body();}/  body();/' \
         's/ if(pooled) {/ if(!pooled) {/' \
         's/ if(pooled) {/ if(0) {/' \
         's/return !(value \&\& !strcmp(value,"0"));/return value \&\& !strcmp(value,"1");/' \
         's/return !(value \&\& !strcmp(value,"0"));/return !(value \&\& value[0]=='"'"'0'"'"');/' \
         's/!strcmp(value,"0")/!strcmp(value,"1")/' \
         's/  body();$/  body();body();/'; do
	total=$((total+1)); sed "$v" "$M/CallbackPool.h" > "$W/v/CallbackPool.h"
	cmp -s "$W/v/CallbackPool.h" "$M/CallbackPool.h" && { echo "FAIL: variant did not apply: $v"; exit 1; }
	if build "$W/v" "$W/v/t" "$D/callback_pool_test.mm" >/dev/null 2>&1 && "$W/v/t" >/dev/null 2>&1; then echo "NOT CAUGHT: $v"; else caught=$((caught+1)); fi
done
echo "callback-pool-test: $caught of $total broken variants caught"
[ "$caught" = "$total" ]
