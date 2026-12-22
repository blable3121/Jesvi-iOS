#!/usr/bin/env bash
# tools/ios27/mesa-ios/mk-panvk26-ios.sh with its paths taken from the environment, for the iOS 27 Metal stack.
# Mesa 26.2.6 + mesa26-panvk-ios / shader-size-cap / bifrost-ra-multispill patches + starbite-drm -> PanVK for iOS arm64.
set -euo pipefail
# The source is made here when $B/mesa-26.2.6 is missing: Mesa 26.2.6's release tarball (MESA_TARBALL=<path>, else downloaded;
# its sha256 checked) with the patches of PATCHES below applied in that order; tools/ios27/mesa-ios/starbite-drm is copied in
# at every run, so the shim is always the repository's. Needs build-host.sh's $W/host and a python venv with mako, pyyaml and
# meson in $W/venv. HOST_TOOLS=<a build-clc-host directory with the three host tools built> uses those instead of building them.
#   DEVELOPER_DIR=<Xcode 16.4> [W=...] [IOS_SDK=<iPhoneOS18.5.sdk>] [MESA_TARBALL=...] [HOST_TOOLS=...] tools/ios27/metal/mk-panvk27.sh
W=${W:-$PWD/build/metal27}; B=$W/build/mesa; M=$B/mesa-26.2.6
SB=${SB:-$(cd "$(dirname "$0")/../../.." && pwd)}
# The libvulkan_panfrost.dylib of phone 1's c2 bundle (cc241e55..., 14 November) was built from exactly these patches, with the
# shim of that day, except for the two braces mesa26-panvk-batch-stats.patch restores in panvk_vX_cmd_query.c.
PATCHES="mesa26-panvk-ios mesa26-panvk-null-vs mesa26-panvk-shader-size-cap mesa26-bifrost-ra-multispill mesa26-bifrost-v6-clper-read-invocation mesa26-panvk-host-images mesa26-panvk-spare-slabs
	mesa26-panvk-tiler-heap-halves mesa26-panvk-batch-stats mesa26-panvk-cpu-desc-copy mesa26-panvk-cpu-minmax mesa26-panvk-cpu-direct
	mesa26-panvk-compile-budget mesa26-panvk-fp16-knob mesa26-panvk-cache-id mesa26-panvk-alloc-fail mesa26-bifrost-loop-blocks mesa26-bifrost-ra-livelist mesa26-bifrost-swizzle-split"
# mesa26-bifrost-ra-livelist (17 December, on: a compile-time fix, the same binaries): the register allocator's interference
# pass walked every node of the shader for every value an instruction writes, to find the live ones. QuartzCore's Liquid Glass
# fragment shaders (Control Centre, the switcher) are ~40k nodes and ~40k writes: 1.6e9 steps, about 1.2 s of a 1.8 s compile on
# the Mac mini and the bulk of the first-open Control Centre freeze on the phone. It now keeps the live nodes as a list. Glass
# pipelines compile in 1.10 s instead of 1.78 s on the mini, and every cache entry of the union journal (QuartzCore's pipelines
# from a full UI walk) comes out byte for byte the same. No cache key moves.
# mesa26-bifrost-loop-blocks (14 December, on: a compile-time fix, the same binaries): bi_find_loop_blocks, which the register
# allocator calls for every loop header on every spilling round, was a fixed point swept over every block num_blocks - 1 times;
# Core Animation's uber-shaders spent about 90 % of a compile there (phone 2's lock/unlock stalls of 10-15 s, 14 December:
# 20-27 new pipelines on backboardd's render thread at 0.5-0.8 s each). A walk back over predecessors from the header gives the
# same blocks: 57 pipelines of phone 2's journal compile 9.2x faster on the host (491 s -> 53 s) and all 54 cache entries come
# out byte for byte the same (mali-metal/tests/test_loop_blocks.c checks it against Mesa's own fixed point). No cache key moves.
# mesa26-panvk-alloc-fail (10 December, on: a crash fix): when the kernel refuses a buffer (StarbiteMali's per-client cap) PanVK
# marks the command buffer in error but some recording paths then wrote through the NULL CPU pointer of the failed allocation;
# backboardd died so at libvulkan_panfrost+0x3225c (vkCmdDrawIndexed's indirect record) on phone 1, 9-10 December. The draws
# stop recording into a command buffer in error and every written allocation is checked; metal2vulkan sees vkEndCommandBuffer
# fail and drops that command buffer (tools/ios27/metal/panvk-alloc-fail-test.sh).
# mesa26-panvk-cache-id (9 December): PANVK_CACHE_ID=content (the default; PANVK_CACHE_ID=version for the old UUID) names the build by what it is
# made of (panvk-build-id.sh: the tarball, PATCHES, the meson options), so PanVK's pipeline cache UUID, and with it metal2vulkan's
# records of PanVK's pipeline data, change when and only when a compile can come out otherwise. PANVK_CACHE_ID=version: the UUID of every 26.2.6 build
# is the same, as before (a PanVK with another compiler patch then loads the binaries an older one compiled). The first boot of a
# bundle whose UUID moved compiles PanVK's half of every pipeline again: ship it with a warm cache harvested from that bundle.
# mesa26-panvk-cpu-desc-copy (18 November): the descriptor copies on the CPU at submission with STARBITE_PANVK_CPU_DESC=1 (off
# without it), and the draw and copy counters of the shim's statistics line (docs/ios27/PERFORMANCE.md section 7).
# mesa26-panvk-cpu-direct (18 November): with STARBITE_PANVK_CPU_DIRECT=1 an indexed draw whose range the CPU found is recorded
# as a direct draw, without the helper compute job before it (docs/ios27/PERFORMANCE.md section 9; off without the variable).
# mesa26-panvk-spare-slabs (10 December, OFF unless STARBITE_PANVK_SPARE_KB=<KiB> is set; not run on a phone yet): PanVK keeps a
# reset command buffer's 64 KiB descriptor/TLS/varying slabs on its command pool's free lists until the pool is destroyed, and
# metal2vulkan never destroys its pools, so a process's slabs only grow to its worst frame: backboardd went from 105 to 2670 of
# them (about 167 MiB) through a Camera/Photos loop and hit StarbiteMali's 514 MiB per-client cap. With the variable, the free
# slabs above that many KiB (all pools of the process together) go back to the kernel when a command buffer is reset; a line
# "PanVK[pid] spare slabs: ..." goes to the kernel log at the first release and every 1024th. Counting is always on, release not.
MESA_SHA256=b9436b3e1a8be76fbd4823dc884f90596ab7c6ac5e1867a305e66ffccfb31a92
: "${DEVELOPER_DIR:?set DEVELOPER_DIR to an Xcode}"
IOS_SDK=${IOS_SDK:-$DEVELOPER_DIR/Platforms/iPhoneOS.platform/Developer/SDKs/iPhoneOS18.5.sdk}
TC=$DEVELOPER_DIR/Toolchains/XcodeDefault.xctoolchain/usr/bin
mkdir -p $B
cat > $W/cross.ini <<INI
[binaries]
c = ['$TC/clang', '-arch', 'arm64', '-isysroot', '$IOS_SDK', '-miphoneos-version-min=16.0']
cpp = ['$TC/clang++', '-arch', 'arm64', '-isysroot', '$IOS_SDK', '-miphoneos-version-min=16.0']
objc = ['$TC/clang', '-arch', 'arm64', '-isysroot', '$IOS_SDK', '-miphoneos-version-min=16.0']
ar = '$TC/ar'
ranlib = '$TC/ranlib'
strip = '$TC/strip'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = 'arm64'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI
COMMON="-Dplatforms= -Dgallium-drivers= -Dglx=disabled -Degl=disabled -Dgbm=disabled -Dopengl=false -Dgles1=disabled
	-Dgles2=disabled -Dzstd=disabled -Dxmlconfig=disabled -Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled
	-Dglvnd=disabled -Dvideo-codecs= -Dtools= -Dbuild-tests=false"
cd $B
# The source tree is made once and records the patches it was made with. A tree made from other patches (PATCHES changed, or a
# patch edited since) is removed here and made again; MESA_STALE=refuse stops with an error instead.
want=$($SB/tools/ios27/metal/panvk-build-id.sh "$MESA_SHA256" "" $PATCHES)
tree=$($SB/tools/ios27/metal/mesa-tree.sh $M "$want") || { echo "mk-panvk27: $M was patched with another PATCHES set (or a patch changed since);"
	echo "  MESA_STALE=refuse: remove it (rm -rf $M) and run again"; exit 1; }
[ "$tree" = stale ] && echo "mk-panvk27: $M was patched with another PATCHES set (or a patch changed since): made again"
[ "$tree" = unrecorded ] && echo "mk-panvk27: WARNING: $M has no record of its patches (made before 9 December); if PATCHES changed since, rm -rf $M"
if [ ! -d $M ]; then
	T=${MESA_TARBALL:-$B/mesa-26.2.6.tar.xz}
	[ -f "$T" ] || curl -sL --fail -o "$T" https://archive.mesa3d.org/mesa-26.2.6.tar.xz
	echo "$MESA_SHA256  $T" | shasum -a 256 -c - >/dev/null || { echo "$T: not Mesa 26.2.6's tarball (sha256)"; exit 1; }
	tar xJf "$T" -C $B
	for p in $PATCHES; do patch -s -p1 -d $M < $SB/tools/ios27/mesa-ios/$p.patch || { echo "patch $p failed"; exit 1; }; done
	find $M -name '*.orig' -delete
	# what the tree was patched with: a later run with other PATCHES (or a changed patch) must not build this tree as if it had them
	echo "$want" > $M/.scion-patches
fi
rm -rf $M/src/starbite-drm && cp -R $SB/tools/ios27/mesa-ios/starbite-drm $M/src/starbite-drm && rm -rf $M/src/starbite-drm/test
HT=${HOST_TOOLS:-$B/build-clc-host}
if [ -z "${HOST_TOOLS:-}" ]; then
(
	export PATH=/opt/homebrew/opt/llvm/bin:/opt/homebrew/opt/bison/bin:$W/venv/bin:/opt/homebrew/bin:$PATH
	export PKG_CONFIG_PATH=$W/host/lib/pkgconfig:/opt/homebrew/lib/pkgconfig:/opt/homebrew/opt/llvm/lib/pkgconfig:/opt/homebrew/share/pkgconfig
	unset DEVELOPER_DIR; export CC="/usr/bin/clang" CXX="/usr/bin/clang++" OBJC="/usr/bin/clang"
	[ -f build-clc-host/build.ninja ] || meson setup build-clc-host $M --buildtype=release $COMMON \
		-Dvulkan-drivers=panfrost -Dmesa-clc=enabled -Dinstall-mesa-clc=true -Dprecomp-compiler=enabled \
		-Dllvm=enabled -Dshared-llvm=enabled > meson-clc-host.log 2>&1 || { tail -30 meson-clc-host.log; exit 1; }
	nice -n 10 ninja -j8 -C build-clc-host src/compiler/clc/mesa_clc src/compiler/spirv/vtn_bindgen2 \
		src/panfrost/clc/panfrost_compile > ninja-clc-host.log 2>&1 || { grep -B2 -A12 FAILED ninja-clc-host.log | head -60; exit 1; }
)
fi
echo HOST-TOOLS-OK
export PATH=$HT/src/compiler/clc:$HT/src/compiler/spirv:$HT/src/panfrost/clc:/opt/homebrew/opt/bison/bin:$W/venv/bin:/opt/homebrew/bin:$PATH
VKOPTS="--prefix=/usr/local/starbite --libdir=lib --buildtype=release -Db_ndebug=true $COMMON -Dvulkan-drivers=panfrost
	-Dllvm=disabled -Dmesa-clc=system -Dprecomp-compiler=system -Dshader-cache=disabled -Dlmsensors=disabled"
[ -f build-vk26/build.ninja ] || { meson setup build-vk26 $M --cross-file $W/cross.ini --wrap-mode=nofallback $VKOPTS > meson-vk26.log 2>&1 &&
	printf '%s\n' "$VKOPTS" > build-vk26/.scion-options; } || { tail -30 meson-vk26.log; exit 1; }
# starbite_build_id.h (mesa26-panvk-cache-id.patch), rewritten only when it changes so ninja rebuilds only then. The options are the
# ones the build directory was set up with (meson setup runs once), recorded beside it.
H=$M/src/panfrost/vulkan/starbite_build_id.h
if [ "${PANVK_CACHE_ID:-content}" = content ]; then
	grep -q STARBITE_PANVK_BUILD_ID $M/src/panfrost/vulkan/panvk_instance.c || { echo "mk-panvk27: PANVK_CACHE_ID=content, but $M"
		echo "  was made without mesa26-panvk-cache-id.patch: rm -rf $M and run again"; exit 1; }
	opts=$(cat build-vk26/.scion-options 2>/dev/null || printf '%s' "$VKOPTS")
	id=$($SB/tools/ios27/metal/panvk-build-id.sh "$MESA_SHA256" "$opts" $PATCHES)
	printf '/* mk-panvk27.sh, PANVK_CACHE_ID=content: tools/ios27/metal/panvk-build-id.sh */\n#define STARBITE_PANVK_BUILD_ID "%s"\n' "$id" > $H.new
	echo "mk-panvk27: PanVK build ID $id (the pipeline cache UUID follows it)"
else
	printf '/* mk-panvk27.sh: PANVK_CACHE_ID=version, the cache UUID comes from the version alone, as before */\n' > $H.new
fi
cmp -s $H.new $H 2>/dev/null && rm -f $H.new || mv $H.new $H
nice -n 10 ninja -j8 -C build-vk26 > ninja-vk26.log 2>&1 || { grep -B2 -A12 FAILED ninja-vk26.log | head -60; exit 1; }
ls -la build-vk26/src/panfrost/vulkan/libvulkan_panfrost.dylib
echo PANVK-OK
