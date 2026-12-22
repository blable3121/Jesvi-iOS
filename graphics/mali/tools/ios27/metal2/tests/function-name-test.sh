#!/bin/sh
# SPDX-License-Identifier: MIT
# tools/ios27/metal2/tests/function-name-test.sh: FunctionName.h (-[MTLLibrary functionNames] gives names of any length)
# under the address and undefined-behaviour sanitizers, then each broken variant of the header, which must fail; and the
# frontend reads a function's name nowhere else.
set -e
D=$(cd "$(dirname "$0")" && pwd)
M2=$(cd "$D/.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
build() {   # $1 = directory holding FunctionName.h, $2 = binary
	${CC:-cc} -std=c11 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all \
	    -I"$1" "$D/function_name_test.c" -o "$2"
}
grep -q 'sweetFunctionName(nmb_library_function_name,' "$M2/NativeBridgeMetalFrontend.mm" ||
	{ echo "function-name-test: the frontend does not use sweetFunctionName"; exit 1; }
if grep -n 'nmb_library_function_name(' "$M2"/*.mm "$M2"/*.h; then
	echo "function-name-test: a name read into a buffer of its own (above)"; exit 1
fi
build "$M2" "$tmp/t"
"$tmp/t"
n=0; caught=0
while IFS='|' read -r from to; do
	[ -n "$from" ] || continue
	n=$((n + 1)); mkdir -p "$tmp/m$n"
	sed "s/$from/$to/" "$M2/FunctionName.h" > "$tmp/m$n/FunctionName.h"
	if cmp -s "$M2/FunctionName.h" "$tmp/m$n/FunctionName.h"; then echo "variant $n: '$from' not found"; exit 1; fi
	build "$tmp/m$n" "$tmp/m$n/t"
	if "$tmp/m$n/t" > "$tmp/m$n/out" 2>&1; then echo "variant $n ($from -> $to): NOT caught"; else caught=$((caught + 1)); fi
done <<'VARIANTS'
length = read(library, index, NULL, 0)|length = 255
malloc(length + 1)|malloc(length)
name, length + 1)|name, length)
name\[0\] = 0;|;
read(library, index, name|read(library, 0, name
VARIANTS
[ "$caught" -eq "$n" ] || { echo "function-name-test: $caught of $n broken variants caught"; exit 1; }
echo "function-name-test: names of 0 to 65535 bytes whole; $caught broken variants caught"
