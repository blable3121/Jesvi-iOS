#!/bin/bash
# MaliMetal, Metal for a phone with a Mali-G77 (graphics/mali), for iOS 26/27, arm64e, into $OBJ (darwin/userland/env.sh):
# $OBJ/MaliMetal, which root26-darwin.sh puts into /hakios/lib/MaliMetal.bundle in place of Arcturus' for an Adreno.
#
#   MESA_OUT   where Mesa's Mali compiler is built and kept; default: $XNUDEPS/build/mali-mesa. Made here when it is not
#              there (about two minutes, 300 MB; what it needs: graphics/mali/mali-metal/tools/mesa-host.sh)
set -e
RN=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
# shellcheck source=env.sh
source "$RN/userland/env.sh"
M=$IOS_REPO/graphics/mali
MESA_OUT=${MESA_OUT:-$XNUDEPS/build/mali-mesa}
export XNUDEPS THEOS DARWIN_LD DARWIN_SDK=$SDK
[ "$DARWIN_LLD" = 0 ] || { echo "mali.sh: needs ld64 (DARWIN_LD): the plug-in is arm64e" >&2; exit 1; }
mkdir -p "$OBJ" "$MESA_OUT"
[ -f "$MESA_OUT/mali-metal.libs" ] || sh "$M/mali-metal/tools/mesa-host.sh" "$MESA_OUT"
"$M/mk-mesa-ios.sh" "$MESA_OUT"
"$M/mk-ios.sh" "$MESA_OUT" "$OBJ/mali"
# (the copy with every symbol stays in $OBJ/mali, to read a crash report with)
"$XNUDEPS/host/bin/strip" -x -o "$OBJ/MaliMetal" "$OBJ/mali/MaliMetal"
pac_strip "$OBJ/MaliMetal"
"$LDID" -S "$OBJ/MaliMetal"
echo "  MaliMetal: $(file -b "$OBJ/MaliMetal" | cut -c1-60), $(wc -c < "$OBJ/MaliMetal") bytes"
