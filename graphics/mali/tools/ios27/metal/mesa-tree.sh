#!/bin/sh
# mesa-tree.sh DIR WANT: is DIR (mk-panvk27.sh's patched Mesa tree) usable for a build whose patch set has the ID WANT?
#   No DIR: prints "make" (extract and patch it). DIR without .scion-patches: prints "unrecorded" (made before 9 December).
#   DIR recorded with WANT: prints "keep". DIR recorded with another ID: prints "stale" and, unless MESA_STALE=refuse,
#   removes DIR so the caller extracts it again; with MESA_STALE=refuse it leaves DIR alone and exits 1.
set -eu
dir=$1 want=$2
if [ ! -d "$dir" ]; then echo make; exit 0; fi
if [ ! -f "$dir/.scion-patches" ]; then echo unrecorded; exit 0; fi
if [ "$(cat "$dir/.scion-patches")" = "$want" ]; then echo keep; exit 0; fi
echo stale
[ "${MESA_STALE:-}" = refuse ] && exit 1
rm -rf "$dir"
