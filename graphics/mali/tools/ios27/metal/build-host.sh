#!/bin/bash
# Host tools for Mesa 26's precompiled kernels (mesa_clc needs them): SPIRV-Headers, SPIRV-Tools and SPIRV-LLVM-Translator v23.1.3 built
# against Homebrew llvm 23 -> $W/host (mk-panvk27.sh puts $W/host/lib/pkgconfig on PKG_CONFIG_PATH).
#   [W=<work dir, default build/metal27>] tools/ios27/metal/build-host.sh
# Every source is pinned to a commit and checked after the clone (a tag can move). Two SPIRV-Headers trees, each what its user names:
#   SPIRV-Headers     vulkan-sdk-1.4.363.0 = 4965431, SPIRV-Tools v2026.4's DEPS (spirv_headers_revision); installed into $W/host
#   SPIRV-Headers-tr  cb42dec3 (24 September, "support for SPV_INTEL_subgroup_bitcast_shuffle"), the translator's own
#                     spirv-headers-tag.conf at v23.1.3: v23.1.3 uses SubgroupBitcastShuffleINTEL, which vulkan-sdk-1.4.363.0 lacks,
#                     so the translator does not build against the first tree (the shipped host tools of 8 November were built so).
# The translator needs LLVM 23 (Homebrew's llvm, checked below).
set -euo pipefail
W=${W:-$PWD/build/metal27}; P=$W/host; mkdir -p $W/src $P; cd $W/src
export PATH=/opt/homebrew/bin:$PATH
# These are macOS programs for this Mac: build them with the Mac's own compiler and SDK (as mk-panvk27.sh does for its native
# part), not with DEVELOPER_DIR's Xcode 16.4: its linker cannot read a newer macOS SDK's .tbd files (macOS 27's Command Line
# Tools: "unknown architecture arm64e.x1-macos"), and xcrun's default SDK is the Command Line Tools' even with DEVELOPER_DIR set.
unset DEVELOPER_DIR SDKROOT
# pin <dir> <url> <commit> [<tag>]: a shallow clone of exactly that commit; an existing tree at another commit is an error
pin() {
	if [ ! -d "$1" ]; then
		git init -q "$1" && git -C "$1" fetch -q --depth 1 "$2" "$3" && git -C "$1" -c advice.detachedHead=false checkout -q FETCH_HEAD
	fi
	local h; h=$(git -C "$1" rev-parse HEAD)
	[ "$h" = "$3" ] || { echo "build-host.sh: $W/src/$1 is at $h, not ${4:+$4 = }$3: remove it (or the whole $W/src) and run again" >&2; exit 1; }
}
pin SPIRV-Headers         https://github.com/KhronosGroup/SPIRV-Headers         496543121ce6419f23d6fa5d7194ba66c36212d2 vulkan-sdk-1.4.363.0
pin SPIRV-Headers-tr      https://github.com/KhronosGroup/SPIRV-Headers         cb42dec3830d3ac67fa449ecdc0c0f73d5e74498
pin SPIRV-Tools           https://github.com/KhronosGroup/SPIRV-Tools           ef96ed763b43b59b33b31b362f09a02b729fa1c9 vulkan-sdk-1.4.363.0
pin SPIRV-LLVM-Translator https://github.com/KhronosGroup/SPIRV-LLVM-Translator db5855d76a0ff33228bcf48032b350b25dcdbcf2 v23.1.3
[ "$(cat SPIRV-LLVM-Translator/spirv-headers-tag.conf)" = "$(git -C SPIRV-Headers-tr rev-parse HEAD)" ] || {
	echo "build-host.sh: SPIRV-Headers-tr is not the commit SPIRV-LLVM-Translator/spirv-headers-tag.conf names" >&2; exit 1; }
LLVM_DIR=/opt/homebrew/opt/llvm/lib/cmake/llvm
v=$(/opt/homebrew/opt/llvm/bin/llvm-config --version 2>/dev/null || true)
[ "${v%%.*}" = 23 ] || { echo "build-host.sh: SPIRV-LLVM-Translator v23.1.3 needs LLVM 23, Homebrew's llvm is '${v:-missing}'" >&2; exit 1; }
cmake -S SPIRV-Headers -B b-hdr -G Ninja -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_BUILD_TYPE=Release >/dev/null && ninja -C b-hdr install >/dev/null
cmake -S SPIRV-Tools -B b-tools -G Ninja -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_BUILD_TYPE=Release -DSPIRV-Headers_SOURCE_DIR=$W/src/SPIRV-Headers \
  -DSPIRV_SKIP_TESTS=ON -DSPIRV_WERROR=OFF -DBUILD_SHARED_LIBS=OFF >/dev/null
nice -n 10 ninja -j4 -C b-tools install >/dev/null
cmake -S SPIRV-LLVM-Translator -B b-tr -G Ninja -DCMAKE_INSTALL_PREFIX=$P -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_DIR=$LLVM_DIR -DLLVM_EXTERNAL_SPIRV_HEADERS_SOURCE_DIR=$W/src/SPIRV-Headers-tr \
  -DLLVM_SPIRV_INCLUDE_TESTS=OFF -DBUILD_SHARED_LIBS=OFF >/dev/null
nice -n 10 ninja -j4 -C b-tr install >/dev/null
ls $P/lib/pkgconfig
echo HOST-DONE
