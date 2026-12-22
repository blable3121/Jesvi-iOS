#!/bin/sh
# tools/ios27/metal2/tests/air-reflect-test.sh: the host check of AirReflect.h (what a Metal library says about its visible
# functions, read from the AIR). Plain C++17; macOS or Linux; again under the address and undefined-behaviour sanitizers when the
# compiler has them (the test feeds the reader every prefix and thousands of damaged copies of a module).
# With a Metal toolchain at hand (macOS, `xcrun -sdk iphoneos metal`; METAL_DEVELOPER_DIR picks the Xcode), it also compiles air-reflect/sample.metal and checks that
# the real compiler's output reads the same as the hand-written module; without one that part is skipped and says so.
set -e
D=$(cd "$(dirname "$0")" && pwd)
T=${TMPDIR:-/tmp}/sb-air-reflect-test.$$
CXX=${CXX:-c++}
trap 'rm -rf "$T" "$T.san" "$T.out" "$T.d"' EXIT
$CXX -std=c++17 -O1 -g -Wall -Wextra -o "$T" "$D/air-reflect-test.cpp"
"$T"
if $CXX -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=undefined -o "$T.san" "$D/air-reflect-test.cpp" 2>/dev/null; then
	echo "-- again under the address and undefined-behaviour sanitizers"
	"$T.san" | tail -1
else
	echo "-- (no sanitizers in $CXX: skipped)"
fi
# METAL_DEVELOPER_DIR: an Xcode whose Metal toolchain to use for this part only (the host compiler above keeps its own)
metal() { if [ -n "$METAL_DEVELOPER_DIR" ]; then DEVELOPER_DIR="$METAL_DEVELOPER_DIR" xcrun -sdk iphoneos "$@"; else xcrun -sdk iphoneos "$@"; fi; }
if command -v xcrun >/dev/null 2>&1 && metal metal -v >/dev/null 2>&1; then
	mkdir -p "$T.d"
	metal metal -mios-version-min=16.0 -c -o "$T.d/sample.air" "$D/air-reflect/sample.metal"
	metal metallib -o "$T.d/sample.metallib" "$T.d/sample.air"
	"$T" "$T.d/sample.metallib" > "$T.out"
	if ! diff -u "$D/air-reflect/sample.expected" "$T.out"; then echo "the Metal compiler's output for sample.metal reads differently"; exit 1; fi
	echo "-- the Metal compiler's output for sample.metal ($(wc -l < "$T.out" | tr -d ' ') functions) reads as expected"
else
	echo "-- (no Metal toolchain here: the compile of sample.metal is skipped)"
fi
