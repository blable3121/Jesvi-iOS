#!/bin/bash
# Mesa's half of the Mali driver for iOS 26/27, on Linux: the AIR front end, the Bifrost/Valhall compiler and the
# descriptor libraries (Mali-G72 and Mali-G77), cross-built as arm64e with the kernel's compiler, from the same patched
# Mesa 26.2.6 that mali-metal/tools/mesa-host.sh makes for the tests (run it first). Only archives come out: no driver of
# Mesa's, no Vulkan, no OpenGL.
#
#   graphics/mali/mk-mesa-ios.sh MESA_OUT       MESA_OUT: mesa-host.sh's OUT; makes MESA_OUT/ios-$IOS_ARCH/ and
#                                               MESA_OUT/mali-metal-$IOS_ARCH.cflags and .libs beside the host's
#
#   XNUDEPS, THEOS  as kernel/env.sh sets them: $XNUDEPS/host/bin/xnu-clang, $THEOS/sdks/iPhoneOS16.5.sdk
#   IOS_ARCH        arm64e (the default: iOS 26 and 27 load nothing else into their processes) or arm64
# Needs what mesa-host.sh needs, and llvm-ar.
set -euo pipefail
: "${XNUDEPS:?set XNUDEPS (source kernel/env.sh)}" "${THEOS:?set THEOS (source kernel/env.sh)}"
OUT=$(cd "${1:?usage: mk-mesa-ios.sh MESA_OUT}" && pwd)
IOS_ARCH=${IOS_ARCH:-arm64e}
CC=$XNUDEPS/host/bin/xnu-clang
SDK=${DARWIN_SDK:-$THEOS/sdks/iPhoneOS16.5.sdk}
M=$OUT/mesa-26.2.6 B=$OUT/ios-$IOS_ARCH
[ -f "$M/src/starbite-drm/starbite_drm.c" ] || { echo "mk-mesa-ios.sh: no patched Mesa at $M: run mali-metal/tools/mesa-host.sh $OUT" >&2; exit 1; }
LLVM=$(for t in llvm-ar llvm-ar-{25..15}; do command -v "$t" && break; done)
[ -n "$LLVM" ] || { echo "mk-mesa-ios.sh: no llvm-ar" >&2; exit 1; }
FLAGS="'-arch', '$IOS_ARCH', '-isysroot', '$SDK', '-D_DARWIN_C_SOURCE', '-I$M/src/starbite-drm'"
cat > "$OUT/cross-$IOS_ARCH.ini" <<INI
[binaries]
c = ['$CC', $FLAGS]
cpp = ['$CC++', $FLAGS, '-fuse-cxa-atexit']
objc = ['$CC', $FLAGS]
ar = '$LLVM'
ranlib = '${LLVM/llvm-ar/llvm-ranlib}'
strip = '${LLVM/llvm-ar/llvm-strip}'
pkg-config = 'false'

[host_machine]
system = 'darwin'
subsystem = 'ios'
cpu_family = 'aarch64'
cpu = '$IOS_ARCH'
endian = 'little'

[properties]
needs_exe_wrapper = true
INI
# (meson wants the compiler of Panfrost's own OpenCL kernels for the build machine; none of them is built)
mkdir -p "$OUT/no-clc"
printf '#!/bin/sh\necho "panfrost_compile: not part of this build" >&2\nexit 1\n' > "$OUT/no-clc/panfrost_compile"
chmod +x "$OUT/no-clc/panfrost_compile"
export PATH=$PATH:$OUT/no-clc
# (softpipe and OpenGL are set up and never built, as in mesa-host.sh: without a driver NIR is a stub)
[ -f "$B/build.ninja" ] || meson setup "$B" "$M" --cross-file "$OUT/cross-$IOS_ARCH.ini" --wrap-mode=nofallback \
	--buildtype=release -Db_ndebug=true -Dplatforms= -Dgallium-drivers=softpipe -Dvulkan-drivers= -Dglx=disabled \
	-Degl=disabled -Dgbm=disabled -Dopengl=true -Dgles1=disabled -Dgles2=disabled -Dzstd=disabled -Dxmlconfig=disabled \
	-Dexpat=disabled -Dvalgrind=disabled -Dlibunwind=disabled -Dglvnd=disabled -Dvideo-codecs= -Dtools=panfrost \
	-Dprecomp-compiler=system -Dbuild-tests=false -Dllvm=disabled -Dshader-cache=disabled -Dlmsensors=disabled > "$OUT/meson-$IOS_ARCH.log" 2>&1 ||
	{ tail -20 "$OUT/meson-$IOS_ARCH.log" >&2; rm -rf "$B"; exit 1; }
# the archives of the host's link, in its order, once each
LIBS=$(tr ' ' '\n' < "$OUT/mali-metal.libs" | sed -n "s#^$OUT/build/##p" | awk '!seen[$0]++')
# shellcheck disable=SC2086  # (a list of files)
ninja -C "$B" $LIBS > "$OUT/ninja-$IOS_ARCH.log" 2>&1 || { grep -A12 -m3 FAILED "$OUT/ninja-$IOS_ARCH.log" | cut -c1-400 >&2; exit 1; }
all=$(for l in $LIBS; do echo "$B/$l"; done | tr '\n' ' ')
echo "$all" > "$OUT/mali-metal-$IOS_ARCH.libs"
python3 - "$B" "$OUT/mali-metal-$IOS_ARCH.cflags" "$M/src/compiler/air" <<'PY'
import json, os, shlex, sys
build, out, air = sys.argv[1:]
for e in json.load(open(os.path.join(build, "compile_commands.json"))):
    if e["file"].endswith("src/panfrost/lib/pan_desc.c") and "libpan-arch-v6" in e["command"]:
        break
else:
    sys.exit("mk-mesa-ios.sh: no compile command for the v6 descriptor library")
keep = []
for a in shlex.split(e["command"]):
    if a.startswith("-I"):
        keep.append("-I" + os.path.normpath(os.path.join(e["directory"], a[2:])))
    elif a.startswith("-D") and not a.startswith("-DPAN_ARCH"):
        keep.append(a)
keep += ["-I" + os.path.join(build, "src/panfrost/lib"), "-I" + air]
open(out, "w").write(" ".join(shlex.quote(k) for k in keep) + "\n")
PY
echo "mk-mesa-ios.sh: Mesa 26.2.6's Mali compiler for $IOS_ARCH iOS: $(echo "$LIBS" | wc -l) archives in $B"
