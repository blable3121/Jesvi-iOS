#!/bin/sh
# panvk-build-id.sh MESA_SHA256 OPTIONS PATCH... : the ID of a PanVK build, from what it is compiled from (mesa26-panvk-cache-id.patch).
#   Prints the hex SHA-256 of a tag, Mesa's tarball digest, the meson options the build directory was set up with, and each patch
#   applied (its name and its bytes, in the order given: the order they were applied in). PATCH is a name in tools/ios27/mesa-ios
#   (without .patch) or a path. tools/ios27/mesa-ios/starbite-drm (the DRM shim) is deliberately not an input: what it reports that a
#   compile reads (the GPU ID, variant and core mask) is in the cache UUID at run time; anything else of it never reaches a binary.
#   Same ID <=> same sources and options; the test is tools/ios27/metal/panvk-build-id-test.sh.
set -eu
[ $# -ge 2 ] || { echo "usage: $0 MESA_SHA256 OPTIONS PATCH..." >&2; exit 2; }
D=$(cd "$(dirname "$0")/../mesa-ios" && pwd)
sha() { if command -v sha256sum >/dev/null 2>&1; then sha256sum | cut -d' ' -f1; else shasum -a 256 | cut -d' ' -f1; fi; }
mesa=$1 options=$2; shift 2
for p in "$@"; do
	case $p in */*) f=$p;; *) f=$D/$p.patch;; esac
	[ -f "$f" ] || { echo "panvk-build-id: no patch $f" >&2; exit 1; }
done
{
	printf 'scion panvk build id v1\n'
	printf 'mesa %s\n' "$mesa"
	# options: whitespace-normalised, so a reflowed line in the script is the same build
	printf 'options %s\n' "$(printf '%s' "$options" | tr -s ' \t\n' '   ' | sed 's/^ //; s/ $//')"
	for p in "$@"; do
		case $p in */*) f=$p;; *) f=$D/$p.patch;; esac
		printf 'patch %s %s\n' "$(basename "$f" .patch)" "$(sha < "$f")"
	done
} | sha
