#!/bin/bash
# MaliMetal, the Metal driver of a phone with a Mali-G77, for iOS 26/27, on Linux: mali-metal (ARCH=9), Mesa's compiler
# (mk-mesa-ios.sh) and Scion's front end, linked into one arm64e bundle executable, as ld64 leaves it (the pointer
# authentication still in: darwin/userland/mali.sh takes it out and signs it).
#
#   graphics/mali/mk-ios.sh MESA_OUT OUT        makes OUT/MaliMetal (and its objects in OUT/obj)
#
#   XNUDEPS, THEOS  as kernel/env.sh sets them; DARWIN_SDK, DARWIN_LD: another SDK, another ld64 than theos'
set -euo pipefail
: "${XNUDEPS:?set XNUDEPS (source kernel/env.sh)}" "${THEOS:?set THEOS (source kernel/env.sh)}"
[ $# = 2 ] || { echo "usage: mk-ios.sh MESA_OUT OUT" >&2; exit 1; }
MESA=$(cd "$1" && pwd); mkdir -p "$2/obj/gen"; OUT=$(cd "$2" && pwd)
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
MM=$HERE/mali-metal M2=$HERE/tools/ios27/metal2 DRM=$HERE/tools/ios27/mesa-ios/starbite-drm GEN=$OUT/obj/gen
SDK=${DARWIN_SDK:-$THEOS/sdks/iPhoneOS16.5.sdk} LD=${DARWIN_LD:-$THEOS/toolchain/linux/iphone/bin/ld}
CC="$XNUDEPS/host/bin/xnu-clang"
TARGET=(-arch arm64e -isysroot "$SDK" -mios-version-min=16.5 -O2 -g)
export XNU_WARNINGS=1
[ -f "$MESA/mali-metal-arm64e.cflags" ] || { echo "mk-ios.sh: run mk-mesa-ios.sh $MESA first" >&2; exit 1; }
eval "MESA_CFLAGS=($(cat "$MESA/mali-metal-arm64e.cflags"))"

python3 "$MM/tools/gen-stubs.py" "$M2/bridge/NativeMetalObjects.h" "$MM/src/objects.c" "$GEN" > /dev/null
python3 "$MM/tools/gen-direct.py" "$M2/bridge/NativeMetalObjects.h" "$GEN" > /dev/null
# the front end's few shaders of its own, compiled by Xcode's metal (shaders/README.md there), as bytes
for s in TurnShaders:sweet_turn YCbCrProbe:sweet_ycc_probe FetchProbe:sweet_fetch_probe; do
	python3 -c 'import sys
b = open(sys.argv[1], "rb").read()
print("static const unsigned char %s_metallib[] = {%s};" % (sys.argv[2], ",".join(map(str, b))))' \
		"$HERE/plugin/shaders/${s%%:*}.metallib" "${s##*:}" > "$GEN/${s%%:*}.inc"
done

C=(encoder zs valhall frame shaders convert air objects fake_gpu order gpu hakios_gpu)
T=(raster blend format sampler depth pass)
jobs=()
one() { # NAME COMMAND...: a compile beside the others, its words shown if it fails
	local name=$1; shift
	{ "$@" -o "$OUT/obj/$name.o" > "$OUT/obj/$name.log" 2>&1 || { echo "== $name"; grep -A6 -E 'error' "$OUT/obj/$name.log" | head -${ERRORS:-60}; exit 1; } >&2; } &
	jobs+=($!)
}
cflags=(-std=c11 -Wall -Wno-unused-function -fvisibility=hidden -DMM_NO_DRM -I"$MM/include" -I"$MM/src" -I"$MM/tables/include" -I"$DRM" -I"$M2/bridge" -I"$GEN" "${MESA_CFLAGS[@]}")
arch() { case $1 in zs|mmt_depth|mmt_raster) echo 6 ;; *) echo 9 ;; esac; }     # (as mali-metal/Makefile: those words are v6's on either)
for f in "${C[@]}"; do one "$f" "$CC" "${TARGET[@]}" "${cflags[@]}" -DPAN_ARCH="$(arch "$f")" -c "$MM/src/$f.c"; done
for f in "${T[@]}"; do one "mmt_$f" "$CC" "${TARGET[@]}" "${cflags[@]}" -DPAN_ARCH="$(arch "mmt_$f")" -c "$MM/tables/src/mmt_$f.c"; done
one stubs "$CC" "${TARGET[@]}" "${cflags[@]}" -DPAN_ARCH=9 -c "$GEN/stubs.c"
xflags=(-include "$HERE/plugin/sdk-compat.h" -std=c++17 -fobjc-arc -fuse-cxa-atexit -Wall -Wno-deprecated-declarations -Wno-unused-function -Wno-unguarded-availability-new -fvisibility=hidden -I"$M2" -I"$M2/bridge" -I"$GEN")
for f in "$M2/NativeBridgeMetalFrontend.mm" "$HERE/plugin/MaliMetal.mm"; do
	one "$(basename "$f" .mm)" "$CC++" "${TARGET[@]}" "${xflags[@]}" -c "$f"
done
bad=0
for j in "${jobs[@]}"; do wait "$j" || bad=1; done
[ $bad = 0 ] || exit 1
# shellcheck disable=SC2046  # (a list of archives)
"$CC++" "${TARGET[@]}" --ld-path="$LD" -bundle -o "$OUT/MaliMetal" "$OUT"/obj/*.o $(cat "$MESA/mali-metal-arm64e.libs") \
	-Wl,-dead_strip -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -lobjc -lz
echo "mk-ios.sh: $OUT/MaliMetal, $(stat -c %s "$OUT/MaliMetal" 2>/dev/null || stat -f %z "$OUT/MaliMetal") bytes"
