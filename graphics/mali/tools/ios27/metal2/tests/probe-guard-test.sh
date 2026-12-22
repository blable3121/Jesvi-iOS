#!/bin/sh
# SPDX-License-Identifier: MIT
# tools/ios27/metal2/tests/probe-guard-test.sh: DrawNote.h, FetchProbe.h and YCbCrProbe.h do not install
# ObjC method-swizzle wrappers unconditionally at library load; they install at device open only when their
# matching SWEET_MTL2_* env switch is set (after mtl2-env is loaded). Catches broken variants.
set -e
D=$(cd "$(dirname "$0")" && pwd)
M2=$(cd "$D/.." && pwd)
F=$M2/NativeBridgeMetalFrontend.mm
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

check_tree() {
	dir=$1
	fe=$2
	for h in DrawNote.h FetchProbe.h YCbCrProbe.h; do
		if grep -qE '__attribute__\(\(constructor\)\)' "$dir/$h"; then
			echo "$h: unexpected __attribute__((constructor))"
			return 1
		fi
	done
	grep -q 'if(!sweetDrawNoteOn())return;' "$dir/DrawNote.h" || { echo "DrawNote.h: missing guard"; return 1; }
	grep -q 'if(!sweetFetchShadowOn())return;' "$dir/FetchProbe.h" || { echo "FetchProbe.h: missing shadow guard"; return 1; }
	grep -q 'if(!sweetFetchProbeOn() && !sweetFetchShadowOn() && !sweetFetchDrawProbeOn())return;' "$dir/FetchProbe.h" || { echo "FetchProbe.h: missing encoder guard"; return 1; }
	grep -q 'if(!sweetYCbCrFlatOn())return;' "$dir/YCbCrProbe.h" || { echo "YCbCrProbe.h: missing guard"; return 1; }
	open_line=$(grep -n 'nmd_device_open(' "$fe" | head -n1 | cut -d: -f1)
	[ -n "$open_line" ] || { echo "frontend: missing nmd_device_open"; return 1; }
	for fn in sweetYCbCrFlatInstall sweetFetchShadowEncoderInstall sweetFetchShadowInstall sweetDrawNoteInstall; do
		call_line=$(grep -n "${fn}();" "$fe" | head -n1 | cut -d: -f1)
		if [ -z "$call_line" ] || [ "$call_line" -le "$open_line" ]; then
			echo "frontend: $fn must be called after nmd_device_open ($open_line, got ${call_line:-missing})"
			return 1
		fi
	done
}

check_tree "$M2" "$F"
echo "probe-guard: live tree ok"

n=0; caught=0
mutate() {
	n=$((n + 1))
	mkdir -p "$tmp/v$n"
	cp "$M2/DrawNote.h" "$M2/FetchProbe.h" "$M2/YCbCrProbe.h" "$tmp/v$n/"
	cp "$F" "$tmp/v$n/Frontend.mm"
	python3 -c '
import sys, pathlib
p = pathlib.Path(sys.argv[1])
p.write_text(p.read_text().replace(sys.argv[2], sys.argv[3]))
' "$tmp/v$n/$1" "$2" "$3"
	if check_tree "$tmp/v$n" "$tmp/v$n/Frontend.mm" >/dev/null 2>&1; then
		echo "probe-guard: variant $n ($4) NOT caught"
		exit 1
	fi
	caught=$((caught + 1))
}

mutate DrawNote.h "static void sweetDrawNoteInstall" "__attribute__((constructor)) static void sweetDrawNoteInstall" "constructor back in DrawNote.h"
mutate FetchProbe.h "if(!sweetFetchShadowOn())return;" "" "unguarded FetchProbe shadow"
mutate YCbCrProbe.h "if(!sweetYCbCrFlatOn())return;" "" "unguarded YCbCrProbe flat"
mutate Frontend.mm "sweetDrawNoteInstall();" "" "removed call in frontend"

echo "probe-guard: $caught of $n broken variants caught"
[ "$caught" = "$n" ]
